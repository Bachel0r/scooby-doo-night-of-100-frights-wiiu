#include "ppc_runtime.h"
#include "native_log.h"
#include "guest_call_trace.h"

#include <coreinit/debug.h>
#include <coreinit/core.h>
#include <coreinit/exception.h>
#include <coreinit/dynload.h>
#include <coreinit/thread.h>
#include <coreinit/time.h>

#include <cstdio>
#include <cstdlib>
#include <atomic>
#include <exception>
#include <string_view>

namespace {

std::atomic<int> s_runtimeExitCode{0};
std::atomic_bool s_fatalErrorReported{false};

} // namespace

// WUT's default abort screen only says "Abort called". Keep every abort in the
// full translated product actionable by persisting the active guest context
// before stopping. The final sleep loop also prevents a returning OSFatal from
// falling back into libc abort recursively.
extern "C" [[noreturn]] void __wrap_abort()
{
    GuestCallTraceFlush();
    CpuContext* cpu = TryGetCpuContext();
    const uint32_t pc = cpu != nullptr ? cpu->pc : 0u;
    const uint32_t lr = cpu != nullptr ? cpu->lr : 0u;
    const uint32_t ctr = cpu != nullptr ? cpu->ctr : 0u;
    const uint32_t sp = cpu != nullptr ? cpu->gpr[1] : 0u;
    const uint32_t r3 = cpu != nullptr ? cpu->gpr[3] : 0u;
    WiiUNativeLog("ABORT trapped: PC=%08X LR=%08X CTR=%08X SP=%08X R3=%08X",
                  pc, lr, ctr, sp, r3);
    char details[256]{};
    std::snprintf(details, sizeof(details),
                  "abort() called; CTR=%08X SP=%08X R3=%08X",
                  static_cast<unsigned>(ctr), static_cast<unsigned>(sp),
                  static_cast<unsigned>(r3));
    WiiUNativeLogFatal("Runtime abort", details, pc, lr);
    for (;;) {
        OSSleepTicks(OSMillisecondsToTicks(100));
    }
}

namespace {
[[noreturn]] void HandleUnhandledCppException() noexcept
{
    GuestCallTraceFlush();
    CpuContext* cpu = TryGetCpuContext();
    const uint32_t pc = cpu != nullptr ? cpu->pc : 0u;
    const uint32_t lr = cpu != nullptr ? cpu->lr : 0u;
    const uint32_t ctr = cpu != nullptr ? cpu->ctr : 0u;
    const uint32_t sp = cpu != nullptr ? cpu->gpr[1] : 0u;
    const uint32_t r3 = cpu != nullptr ? cpu->gpr[3] : 0u;
    WiiUNativeLog("TERMINATE trapped: PC=%08X LR=%08X CTR=%08X SP=%08X R3=%08X",
                  pc, lr, ctr, sp, r3);
    char exceptionText[160] = "non-standard exception";
    try {
        const std::exception_ptr current = std::current_exception();
        if (current) {
            std::rethrow_exception(current);
        }
        std::snprintf(exceptionText, sizeof(exceptionText), "%s",
                      "std::terminate without an active exception");
    } catch (const std::exception& error) {
        std::snprintf(exceptionText, sizeof(exceptionText), "%s", error.what());
    } catch (...) {
        std::snprintf(exceptionText, sizeof(exceptionText), "%s",
                      "non-standard exception");
    }
    WiiUNativeLog("TERMINATE exception: %s", exceptionText);
    char details[256]{};
    std::snprintf(details, sizeof(details),
                  "Unhandled C++ exception: %s; CTR=%08X SP=%08X R3=%08X",
                  exceptionText,
                  static_cast<unsigned>(ctr), static_cast<unsigned>(sp),
                  static_cast<unsigned>(r3));
    WiiUNativeLogFatal("Runtime terminate", details, pc, lr);
    for (;;) {
        OSSleepTicks(OSMillisecondsToTicks(100));
    }
}
}

// CPU exceptions (bad data/code address, illegal instruction, alignment): show where it happened on
// screen with OSFatal instead of the system's plain "An error has occurred" screen, like the Hit and Run
// port. The text names the host function (translated game functions are named func_<guest address>),
// the caller, the thread and a short stack walk. The log is written by its own thread every 250 ms, so
// the callback waits a moment first to let the last lines reach the SD card.
namespace {
std::atomic<unsigned> s_crashState{0};
// Raw facts of the first exception, stored before anything that could itself hang (symbol lookup,
// printf). The log writer thread, on any core, picks them up: see WiiUTakeRawCrash.
volatile uint32_t s_rawCrash[10];
volatile uint32_t s_rawCrashReady = 0;
char s_crashText[1024];

void CrashSymbol(uint32_t address, char* out, unsigned size)
{
    out[0] = 0;
    if (address < 0x01000000u || address >= 0x10000000u) return;
    OSGetSymbolName(address, out, size);
    out[size - 1] = 0;
}

bool CrashReadable(uint32_t address)
{
    return address >= 0x10000000u && address < 0x50000000u && (address & 3u) == 0;
}

BOOL CrashRecord(const char* kind, OSContext* context)
{
    unsigned expected = 0;
    if (!s_crashState.compare_exchange_strong(expected, 1u)) {
        for (;;) OSSleepTicks(OSMillisecondsToTicks(100));
    }
    s_rawCrash[0] = context->srr0; s_rawCrash[1] = context->lr; s_rawCrash[2] = context->dar;
    s_rawCrash[3] = context->dsisr; s_rawCrash[4] = context->gpr[1]; s_rawCrash[5] = OSGetCoreId();
    s_rawCrash[6] = static_cast<uint32_t>(kind[0]); s_rawCrash[7] = context->gpr[3];
    s_rawCrash[8] = context->ctr; s_rawCrash[9] = context->srr1;
    __sync_synchronize();
    s_rawCrashReady = 1;
    const OSTime rawStart = OSGetTime();
    while (OSTicksToMilliseconds(OSGetTime() - rawStart) < 700) {}
    char where[96], caller[96];
    CrashSymbol(context->srr0, where, sizeof(where));
    CrashSymbol(context->lr, caller, sizeof(caller));
    OSThread* thread = OSGetCurrentThread();
    const char* name = thread ? OSGetThreadName(thread) : nullptr;
    CpuContext* cpu = TryGetCpuContext();
    int used = std::snprintf(s_crashText, sizeof(s_crashText),
        "Scooby-Doo crashed: %s\nthread %s on core %u\n"
        "pc %08X %s\nlr %08X %s\n"
        "dar %08X dsisr %08X sp %08X\nguest pc %08X lr %08X\nstack:",
        kind, name ? name : "?", OSGetCoreId(),
        unsigned(context->srr0), where, unsigned(context->lr), caller,
        unsigned(context->dar), unsigned(context->dsisr), unsigned(context->gpr[1]),
        cpu ? unsigned(cpu->pc) : 0u, cpu ? unsigned(cpu->lr) : 0u);
    uint32_t sp = context->gpr[1];
    for (unsigned depth = 0; depth < 12 && used > 0 && used < int(sizeof(s_crashText)) - 16; ++depth) {
        if (!CrashReadable(sp)) break;
        const uint32_t next = *reinterpret_cast<const uint32_t*>(sp);
        if (!CrashReadable(next) || next <= sp) break;
        const uint32_t ret = *reinterpret_cast<const uint32_t*>(next + 4);
        used += std::snprintf(s_crashText + used, sizeof(s_crashText) - used, " %08X", unsigned(ret));
        sp = next;
    }
    OSFatal(s_crashText);
    return FALSE;
}
BOOL CrashDsi(OSContext* c) { return CrashRecord("DSI (bad data address)", c); }
BOOL CrashIsi(OSContext* c) { return CrashRecord("ISI (bad code address)", c); }
BOOL CrashProgram(OSContext* c) { return CrashRecord("program exception", c); }
BOOL CrashAlignment(OSContext* c) { return CrashRecord("alignment exception", c); }
} // namespace

// Log writer: the raw crash line, once.
bool WiiUTakeRawCrash(char* out, size_t size)
{
    if (!s_rawCrashReady) return false;
    s_rawCrashReady = 0;
    std::snprintf(out, size, "CRASH raw: kind=%c pc=%08X lr=%08X dar=%08X dsisr=%08X sp=%08X core=%u r3=%08X ctr=%08X srr1=%08X\n",
                  char(s_rawCrash[6]), unsigned(s_rawCrash[0]), unsigned(s_rawCrash[1]), unsigned(s_rawCrash[2]),
                  unsigned(s_rawCrash[3]), unsigned(s_rawCrash[4]), unsigned(s_rawCrash[5]), unsigned(s_rawCrash[7]),
                  unsigned(s_rawCrash[8]), unsigned(s_rawCrash[9]));
    return true;
}

// Room for wiiu/tools/patch_stwcx.pl: three instructions for each stwcx. in the program.
__asm__(R"(
    .section .text.WiiUStwcxPads,"ax",@progbits
    .align 5
    .globl WiiUStwcxPads
    .globl WiiUStwcxPadsEnd
WiiUStwcxPads:
    .space 12288
WiiUStwcxPadsEnd:
    .previous
)");
extern "C" const uint32_t WiiUStwcxPads[];

// How the system's own library does an atomic update on this CPU (does it use dcbst?).
static void LogSystemAtomics()
{
    OSDynLoad_Module module = nullptr;
    if (OSDynLoad_Acquire("coreinit.rpl", &module) != OS_DYNLOAD_OK) return;
    for (const char* name : {"OSCompareAndSwapAtomic", "OSAddAtomic"}) {
        void* address = nullptr;
        if (OSDynLoad_FindExport(module, OS_DYNLOAD_EXPORT_FUNC, name, &address) != OS_DYNLOAD_OK || address == nullptr) continue;
        const uint32_t* w = static_cast<const uint32_t*>(address);
        WiiUNativeLog("atomics: %s %08X %08X %08X %08X %08X %08X %08X %08X %08X %08X %08X %08X", name,
                      unsigned(w[0]), unsigned(w[1]), unsigned(w[2]), unsigned(w[3]), unsigned(w[4]), unsigned(w[5]),
                      unsigned(w[6]), unsigned(w[7]), unsigned(w[8]), unsigned(w[9]), unsigned(w[10]), unsigned(w[11]));
    }
    WiiUNativeLog("atomics: ours, first pad %08X %08X %08X", unsigned(WiiUStwcxPads[0]), unsigned(WiiUStwcxPads[1]),
                  unsigned(WiiUStwcxPads[2]));
}

extern "C" void WiiUInstallRuntimeFailureHandlers()
{
    LogSystemAtomics();
    std::set_terminate(HandleUnhandledCppException);
    OSSetExceptionCallbackEx(OS_EXCEPTION_MODE_GLOBAL_ALL_CORES, OS_EXCEPTION_TYPE_DSI, CrashDsi);
    OSSetExceptionCallbackEx(OS_EXCEPTION_MODE_GLOBAL_ALL_CORES, OS_EXCEPTION_TYPE_ISI, CrashIsi);
    OSSetExceptionCallbackEx(OS_EXCEPTION_MODE_GLOBAL_ALL_CORES, OS_EXCEPTION_TYPE_PROGRAM, CrashProgram);
    OSSetExceptionCallbackEx(OS_EXCEPTION_MODE_GLOBAL_ALL_CORES, OS_EXCEPTION_TYPE_ALIGNMENT, CrashAlignment);
    WiiUNativeLog("boot: C++ terminate handler and CPU exception report installed");
}

extern "C" void WiiUGuestBootCheckpoint(uint32_t stage, CpuContext* cpu) noexcept
{
    WiiUNativeLog("guest-checkpoint=%08X PC=%08X LR=%08X CTR=%08X SP=%08X R3=%08X",
                  stage,
                  cpu != nullptr ? cpu->pc : 0u,
                  cpu != nullptr ? cpu->lr : 0u,
                  cpu != nullptr ? cpu->ctr : 0u,
                  cpu != nullptr ? cpu->gpr[1] : 0u,
                  cpu != nullptr ? cpu->gpr[3] : 0u);
}

extern "C" void DumpHostStackTraceForRuntimeHelper()
{
    CpuContext* cpu = TryGetCpuContext();
    WiiUNativeLog("Host stack trace unavailable on Wii U; guest PC=%08X LR=%08X\n",
                  cpu != nullptr ? static_cast<unsigned>(cpu->pc) : 0u,
                  cpu != nullptr ? static_cast<unsigned>(cpu->lr) : 0u);
}

void SetRuntimeExitCode(int code)
{
    s_runtimeExitCode.store(code, std::memory_order_relaxed);
    WiiUNativeLog("Runtime exit code set to %d\n", code);
}

void MarkFatalErrorReported()
{
    s_fatalErrorReported.store(true, std::memory_order_release);
}

void ShowRuntimeFatalPopup(std::string_view category, std::string_view details) noexcept
{
    GuestCallTraceFlush();
    char message[512]{};
    std::snprintf(message, sizeof(message), "%.*s: %.*s",
                  static_cast<int>(category.size()), category.data(),
                  static_cast<int>(details.size()), details.data());
    OSReport("[Scooby runtime fatal] %s\n", message);
    CpuContext* cpu = TryGetCpuContext();
    WiiUNativeLogFatal("Scooby runtime fatal", message,
                       cpu != nullptr ? cpu->pc : 0u,
                       cpu != nullptr ? cpu->lr : 0u);
    std::abort();
}

namespace RuntimeCrash {

void WriteCrashArtifacts(std::string_view reason, std::string_view extraDetails,
                         const uint32_t* missingGuestTarget) noexcept
{
    char heading[128]{};
    char details[768]{};
    std::snprintf(heading, sizeof(heading), "Runtime crash: %.*s",
                  static_cast<int>(reason.size()), reason.data());
    if (missingGuestTarget != nullptr) {
        std::snprintf(details, sizeof(details), "%.*s missing target=0x%08X",
                      static_cast<int>(extraDetails.size()), extraDetails.data(),
                      static_cast<unsigned>(*missingGuestTarget));
    } else {
        std::snprintf(details, sizeof(details), "%.*s",
                      static_cast<int>(extraDetails.size()), extraDetails.data());
    }
    CpuContext* cpu = TryGetCpuContext();
    WiiUNativeLogFatal(heading, details,
                       cpu != nullptr ? cpu->pc : 0u,
                       cpu != nullptr ? cpu->lr : 0u);
}

[[noreturn]] void FatalMissingGuestTarget(uint32_t target, CpuContext* cpu) noexcept
{
    GuestCallTraceFlush();
    char message[192]{};
    std::snprintf(message, sizeof(message),
                  "Translated runtime could not resolve guest target 0x%08X (CPU %p).",
                  static_cast<unsigned>(target), static_cast<void*>(cpu));
    OSReport("[Scooby runtime fatal] %s\n", message);
    WiiUNativeLogFatal("Missing guest target", message,
                       cpu != nullptr ? cpu->pc : target,
                       cpu != nullptr ? cpu->lr : 0u);
    std::abort();
}

} // namespace RuntimeCrash

