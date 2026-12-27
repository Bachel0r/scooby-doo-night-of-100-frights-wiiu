// Native runtime handoff. The product caller must configure the local game-data root.
#include "abi_bridge.h"
#include "fiber_manager.h"
#include "game_data_path.h"
#include "gx2_presentation.h"
#include "gx2_renderer.h"
#include "hle/gx/gx_queue.h"
#include "guest_call_trace.h"
#include "system_bridge.h"
#include "native_log.h"

#include <cstdio>
#include <coreinit/core.h>
#include <coreinit/dynload.h>
#include <malloc.h>
#include <mutex>
#include <string>
#include <coreinit/thread.h>
extern "C" void WiiUEndsAtExit(OSThread* thread);  // native_game_main.cpp
unsigned WiiUAromaLocks(uint32_t* holder);
unsigned WiiUFreeLostAromaLocks();
extern volatile uint32_t g_wiiuGuardFreed;
volatile uint32_t g_wiiuGuardFreed = 0;  // by the lock guard, while the HOME menu was open
extern "C" volatile uint32_t g_wiiuQuitting;
#include <coreinit/time.h>
#include <gx2/event.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <unistd.h>
#include "recomp_mod_loader.h"
#include "memory_access.h"

namespace {
constexpr uint32_t kNo100FEntryAddress = 0x80016A00u; // GIHE78, selected by tools/build-no100f.ps1

void ShutdownGraphics()
{
    if (WiiU::GX2Renderer::Threaded()) return;  // GX2 belongs to the render thread
    WiiU::GX2Renderer::Shutdown();
    WiiU::GX2Presentation::Shutdown();
}

bool CemuCpuTraceShaderBypassRequested()
{
    constexpr const char* kFlag =
        "/vol/external01/wiiu/apps/scooby_refrightened_wiiu/cemu_trace_no_shaders.flag";
    if (std::FILE* file = std::fopen(kFlag, "rb")) {
        std::fclose(file);
        return true;
    }
    return false;
}
}

// Uncapped diagnostic counters: [0] DVD reads, [1] DVD callbacks queued, [2] drained, [3] interrupt enables, [4] GXCopyDisp, [5] PADRead, [6] OSGetTime.
extern "C" volatile uint32_t g_wiiuDiag[8] = {};

bool WiiUDebugFlag(const char* name) __attribute__((weak));
extern "C" bool WiiUStartTranslatedGame();
extern "C" void WiiUFpSelfTest();  // fpu_helpers.cpp, fp_check.flag
extern "C" void WiiUGxQueueDiag() __attribute__((weak));
extern "C" void WiiURenderDiag(uint32_t* out);
extern "C" uint32_t g_gxDiagState;
extern "C" volatile uint32_t g_gxPhase;
// [0] disc read (1 seek, 2 read), [1] log file (1 open, 2 write, 3 close), [2] render command + 1
// (20 present, 21 GPU wait, 22 free, 23 flip wait), [3] controllers, [4] OSReport, [5] audio push.
extern "C" volatile uint32_t g_wiiuPhase[8], g_wiiuPhaseCount[8];
volatile uint32_t g_wiiuPhase[8] = {}, g_wiiuPhaseCount[8] = {};

namespace {
// Hang diagnostics: a native thread that samples where the guest is every 3 s.
OSThread g_watchdogThread;
alignas(16) uint8_t g_watchdogStack[64 * 1024];  // logs, and a full log buffer writes to SD from this thread

int WatchdogMain(int, void*)
{
    for (uint32_t sample = 0; sample < 400; ++sample) {
        for (int i = 0; i < 60 && !g_wiiuQuitting; ++i) OSSleepTicks(OSMillisecondsToTicks(50));
        if (g_wiiuQuitting) break;
        const CpuContext* cpu = TryGetCpuContext();
        if (WiiUGxQueueDiag) WiiUGxQueueDiag();
        uint32_t guestThread = 0;
        if (const uint8_t* p = MemoryInline::GetPointerFast(0x800000E4u, 4)) {
            guestThread = (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | p[3];
        }
        WiiUNativeLog("watchdog: t=%us exec=%08X lr=%08X sp=%08X guestThread=%08X dvdReads=%u cbQueued=%u cbDrained=%u "
                      "irqEnables=%u copyDisp=%u padRead=%u getTime=%u", (sample + 1u) * 3u,
                      RecompMod::CurrentTranslatedExecutionAddress(), cpu ? cpu->lr : 0u,
                      cpu ? cpu->gpr[1] : 0u, guestThread, g_wiiuDiag[0], g_wiiuDiag[1], g_wiiuDiag[2], g_wiiuDiag[3],
                      g_wiiuDiag[4], g_wiiuDiag[5], g_wiiuDiag[6]);
    }
    return 0;
}

// Sampling profiler (sampler.flag): a thread on another core records the guest link register
// every millisecond and logs the most frequent return addresses every ~3000 samples. LR names the
// function that made the latest call, which is enough to find where the frame time goes.
OSThread g_samplerThread;
alignas(16) uint8_t g_samplerStack[64 * 1024];
struct SampleSlot { uint32_t key; uint32_t count; };
SampleSlot g_samples[8192];
extern "C" uint32_t g_wiiuInDlDraw;
extern "C" volatile uint32_t g_gxPhase;
uint32_t g_phaseCounts[16];

int SamplerMain(int, void*)
{
    uint32_t total = 0, dl = 0;
    for (;;) {
        OSSleepTicks(OSMillisecondsToTicks(1));
        ++g_phaseCounts[g_gxPhase & 15u];
        const CpuContext* cpu = TryGetCpuContext();
        if (!cpu) continue;
        // The game thread's link register, always (the GX thread's DL decoding is counted apart in
        // "dl", it no longer hides the game sample). Two more keys walk the guest stack back chain:
        // the return addresses one and two frames up, low bits 1 and 2 to tell them apart.
        const uint32_t key = cpu->lr;
        if (g_wiiuInDlDraw) ++dl;
        uint32_t caller1 = 0, caller2 = 0;
        const auto inRam = [](uint32_t a) { return a >= 0x80000000u && a < 0x81800000u && (a & 3u) == 0; };
        const uint32_t sp = cpu->gpr[1];
        if (inRam(sp)) {
            const uint32_t back1 = Memory::Read32(sp);
            if (inRam(back1)) {
                caller1 = Memory::Read32(back1 + 4u);
                const uint32_t back2 = Memory::Read32(back1);
                if (inRam(back2)) caller2 = Memory::Read32(back2 + 4u);
            }
        }
        const uint32_t keys[3] = {key, (caller1 & ~3u) | 1u, (caller2 & ~3u) | 2u};
        for (uint32_t k : keys) {
            uint32_t h = (k * 2654435761u) >> 19;
            for (uint32_t probe = 0; probe < 8192u; ++probe, h = (h + 1u) & 8191u) {
                if (g_samples[h].key == k || g_samples[h].count == 0) {
                    g_samples[h].key = k;
                    ++g_samples[h].count;
                    break;
                }
            }
        }
        if (++total < 3000u) continue;
        // Report the top 40 and reset.
        for (uint32_t rank = 0; rank < 120u; ++rank) {
            uint32_t best = 0, bestIndex = 0;
            for (uint32_t i = 0; i < 8192u; ++i)
                if (g_samples[i].count > best) { best = g_samples[i].count; bestIndex = i; }
            if (best == 0) break;
            WiiUNativeLog("sample: %08X %u", g_samples[bestIndex].key, best);
            g_samples[bestIndex].count = 0;
        }
        WiiUNativeLog("sample: total %u dl %u", total, dl);
        WiiUNativeLog("gxphase: idle %u fifo %u burst %u call %u bp %u cp %u xf %u - %u calldl %u draw %u fast %u slow %u",
                      g_phaseCounts[0], g_phaseCounts[1], g_phaseCounts[2], g_phaseCounts[3], g_phaseCounts[4], g_phaseCounts[5],
                      g_phaseCounts[6], g_phaseCounts[7], g_phaseCounts[8], g_phaseCounts[9], g_phaseCounts[10], g_phaseCounts[11]);
        for (auto& c : g_phaseCounts) c = 0;
        for (auto& slot : g_samples) slot = SampleSlot{};
        total = dl = 0;
    }
    return 0;
}

// Native PC sampler (pcsampler.flag): a thread that outranks the game thread on its own core wakes
// every millisecond, so the game thread's saved context holds the exact native PC it was stopped at.
// Unlike the sampler above this sees runtime helpers. Records {native PC, native LR, guest LR} go to
// pcsamples.bin; analyse with the ELF's symbols.
OSThread g_pcSamplerThread;
alignas(16) uint8_t g_pcSamplerStack[32 * 1024];
OSThread* g_gameThread = nullptr;
struct PcSample { uint32_t pc, lr, guestLr; };
PcSample g_pcSamples[4096];

int PcSamplerMain(int, void*)
{
    std::FILE* file = std::fopen("/vol/external01/wiiu/apps/scooby_refrightened_wiiu/pcsamples.bin", "wb");
    if (!file) { WiiUNativeLog("pcsampler: cannot open pcsamples.bin"); return 0; }
    uint32_t count = 0, batches = 0;
    for (;;) {
        OSSleepTicks(OSMillisecondsToTicks(1));
        const CpuContext* cpu = TryGetCpuContext();
        g_pcSamples[count++] = {g_gameThread->context.srr0, g_gameThread->context.lr, cpu ? cpu->lr : 0u};
        if (count < 4096u) continue;
        std::fwrite(g_pcSamples, sizeof(PcSample), count, file);
        std::fflush(file);
        count = 0;
        if (++batches >= 150u) break;  // about ten minutes
    }
    std::fclose(file);
    return 0;
}

void StartPcSampler()
{
    if (!(WiiUDebugFlag && WiiUDebugFlag("pcsampler"))) return;
    g_gameThread = OSGetCurrentThread();
    const int32_t gamePriority = OSGetThreadPriority(g_gameThread);
    const uint32_t core = OSGetCoreId();
    WiiUNativeLog("pcsampler: game thread on core %u, priority %d, marker %08X", core, gamePriority,
                  static_cast<unsigned>(reinterpret_cast<uintptr_t>(&WiiUStartTranslatedGame)));
    if (OSCreateThread(&g_pcSamplerThread, PcSamplerMain, 0, nullptr, g_pcSamplerStack + sizeof(g_pcSamplerStack),
                       sizeof(g_pcSamplerStack), gamePriority > 0 ? gamePriority - 1 : 0,
                       static_cast<OSThreadAttributes>(1u << core))) {
        OSSetThreadName(&g_pcSamplerThread, "scooby-pcsampler");
        OSResumeThread(&g_pcSamplerThread);
    }
}

void StartSampler()
{
    StartPcSampler();
    if (WiiUDebugFlag && WiiUDebugFlag("fp_check")) WiiUFpSelfTest();
    if (!(WiiUDebugFlag && WiiUDebugFlag("sampler"))) return;
    if (OSCreateThread(&g_samplerThread, SamplerMain, 0, nullptr, g_samplerStack + sizeof(g_samplerStack),
                       sizeof(g_samplerStack), 10, OS_THREAD_ATTRIB_AFFINITY_CPU2)) {
        OSSetThreadName(&g_samplerThread, "scooby-sampler");
        OSResumeThread(&g_samplerThread);
    }
}

// Live state report (live_state.flag): a PC that connects to TCP port 4405 gets one line every
// 20 ms, so the last lines before a whole-console freeze show what every part was doing. The SD log
// stops with the game and cannot show it. One small thread per core ticks to show which cores live.
extern "C" volatile uint32_t g_wiiuQuitting;  // HOME was pressed: the diagnostic threads end themselves
extern "C" volatile uint32_t g_wiiuInBackground;
OSThread g_liveThread, g_beatThreads[3], g_guardThread;
alignas(16) uint8_t g_guardStack[8 * 1024];
alignas(16) uint8_t g_liveStack[64 * 1024];
alignas(16) uint8_t g_beatStacks[3][4 * 1024];
volatile uint32_t g_beats[3];

int BeatMain(int core, void*)
{
    while (!g_wiiuQuitting) { ++g_beats[core]; OSSleepTicks(OSMillisecondsToTicks(g_wiiuInBackground ? 20 : 5)); }
    return 0;
}

std::mutex g_liveLogMutex;
std::string g_liveLog;
bool g_liveConnected = false;

bool SendAll(int client, const char* data, size_t size)
{
    while (size != 0) {
        const int n = send(client, data, size > 1024 ? 1024 : static_cast<int>(size), 0);
        if (n <= 0) return false;
        data += n;
        size -= static_cast<size_t>(n);
    }
    return true;
}

bool g_aromaMemory = false;  // set once Aroma's modules are seen: their memory is mapped too
bool Mapped(uint32_t p)
{
    return (p >= 0x10000000u && p < 0x50000000u) ||
           (g_aromaMemory && ((p >= 0x80000000u && p < 0x830BF000u) || (p >= 0x88000000u && p < 0x88E5F000u)));
}
bool Readable(uint32_t p) { return Mapped(p) && (p & 3u) == 0; }
uint32_t Word(uint32_t p) { return *reinterpret_cast<volatile uint32_t*>(p); }

// lis rX,hi / addi rX,rX,lo at two code addresses -> the address they build.
uint32_t LisAddi(uint32_t lis, uint32_t addi)
{
    if ((Word(lis) >> 26) != 15u || (Word(addi) >> 26) != 14u) return 0;
    return (Word(lis) << 16) + static_cast<uint32_t>(static_cast<int32_t>(static_cast<int16_t>(Word(addi) & 0xFFFFu)));
}

// A core has stopped: who holds the system's file and scheduler locks, what is every thread doing,
// and where in the system library are our two file users? Code addresses are printed as they are in
// coreinit.rpl (OS 5.5.x, FSAInit at 0x02044EF4) when "ci" stands before them.
uint32_t FsaInitAddress()
{
    static uint32_t fsaInit = 0;
    if (fsaInit == 0) {
        OSDynLoad_Module module = nullptr;
        void* address = nullptr;
        if (OSDynLoad_Acquire("coreinit.rpl", &module) == OS_DYNLOAD_OK &&
            OSDynLoad_FindExport(module, OS_DYNLOAD_EXPORT_FUNC, "FSAInit", &address) == OS_DYNLOAD_OK)
            fsaInit = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(address));
        if (fsaInit == 0) fsaInit = 1;
    }
    return fsaInit;
}

// Aroma's heaps for its modules and plugins (MemoryMappingModule v0.2.7). Its allocator holds a lock
// with interrupts off: a lock that is never released or a broken list stops the core that asks.
constexpr uint32_t kAromaHeaps[5][2] = {{0x80000000u, 0x816C0000u}, {0x816C0000u, 0x824E0000u}, {0x824E0000u, 0x82C00000u},
                                        {0x82C00000u, 0x830C0000u}, {0x88000000u, 0x88E60000u}};
struct HeapState { uint32_t lock, freeBlocks, freeBytes, usedBlocks, bad, why; };

bool AromaPresent()
{
    static int present = -1;
    if (present < 0) {
        OSDynLoad_Module module = nullptr;
        void* address = nullptr;
        present = 0;
        // Redirected file functions are the sign that the modules (and so their memory) are there.
        if (OSDynLoad_Acquire("coreinit.rpl", &module) == OS_DYNLOAD_OK &&
            OSDynLoad_FindExport(module, OS_DYNLOAD_EXPORT_FUNC, "FSASetPosFile", &address) == OS_DYNLOAD_OK) {
            const auto a = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(address));
            present = Word(a) != 0x7C0802A6u && Word(a + 4) == 0x9421FFE0u ? 1 : 0;
        }
        g_aromaMemory = present == 1;
    }
    return present == 1;
}

// Walks both block lists without the lock, so one bad result may be a list in the middle of a change.
HeapState CheckHeap(int index)
{
    const uint32_t base = kAromaHeaps[index][0], end = kAromaHeaps[index][1];
    HeapState h{Word(base + 0x20), 0, 0, 0, 0, 0};
    if (Word(base) != 0x45585048u) { h.bad = base; h.why = 1; return h; }  // "EXPH"
    for (int list = 0; list < 2; ++list) {
        const uint32_t tag = list == 0 ? 0x4652u : 0x5544u;  // "FR", "UD"
        uint32_t previous = 0, count = 0;
        for (uint32_t b = Word(base + 0x40u + list * 8u); b != 0; b = Word(b + 12)) {
            if (b < base || b + 0x14u > end || (b & 3u) != 0) { h.bad = previous ? previous : base; h.why = 2; return h; }
            if ((Word(b + 16) >> 16) != tag) { h.bad = b; h.why = 3; return h; }
            if (Word(b + 8) != previous) { h.bad = b; h.why = 4; return h; }
            if (Word(b + 4) > end - b) { h.bad = b; h.why = 5; return h; }
            if (++count > 20000u) { h.bad = b; h.why = 6; return h; }
            if (list == 0) h.freeBytes += Word(b + 4);
            previous = b;
        }
        (list == 0 ? h.freeBlocks : h.usedBlocks) = count;
    }
    return h;
}

bool SendHeap(int client, int index, const HeapState& h, bool detail)
{
    char line[200];
    const uint32_t base = kAromaHeaps[index][0];
    int n = std::snprintf(line, sizeof(line), "H heap %08X lock=%08X free=%u/%u bytes used=%u bad=%08X why=%u\n", base, h.lock,
                          h.freeBlocks, h.freeBytes, h.usedBlocks, h.bad, h.why);
    if (!SendAll(client, line, n)) return false;
    // Who has the lock. The holder may be gone, so its memory is only read when mapped.
    if (Readable(h.lock) && Readable(h.lock + 0x5C0u)) {
        auto* thread = reinterpret_cast<OSThread*>(static_cast<uintptr_t>(h.lock));
        const uint32_t name = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(OSGetThreadName(thread)));
        n = std::snprintf(line, sizeof(line), "H holder %08X tag=%08X entry=%08X state=%u core=%u name=%.60s\n", h.lock, Word(h.lock),
                          static_cast<unsigned>(reinterpret_cast<uintptr_t>(thread->entryPoint)), static_cast<unsigned>(thread->state),
                          static_cast<unsigned>(thread->context.upir), Mapped(name) ? reinterpret_cast<const char*>(uintptr_t(name)) : "-");
        if (!SendAll(client, line, n)) return false;
    }
    if (!detail) return true;
    const auto rows = [&](uint32_t from, uint32_t bytes) {
        for (uint32_t p = from & ~31u; p < from + bytes; p += 32) {
            n = std::snprintf(line, sizeof(line), "H %08X: %08X %08X %08X %08X %08X %08X %08X %08X\n", p, Word(p), Word(p + 4), Word(p + 8),
                              Word(p + 12), Word(p + 16), Word(p + 20), Word(p + 24), Word(p + 28));
            if (!SendAll(client, line, n)) return false;
        }
        return true;
    };
    if (!rows(base, 0x60)) return false;
    return h.bad == 0 || h.bad == base || rows(h.bad >= base + 0x100u ? h.bad - 0x100u : base, 0x280);
}

// The system code as it was when the PC connected, to see whether anything overwrote it.
constexpr uint32_t kSystemCodeBytes = 0x6C6C0;
uint32_t* g_systemCode = nullptr;

void KeepSystemCode()
{
    const uint32_t fsaInit = FsaInitAddress();
    if (g_systemCode != nullptr || fsaInit <= 1u || Word(fsaInit) != 0x7C0802A6u) return;
    g_systemCode = static_cast<uint32_t*>(std::malloc(kSystemCodeBytes));
    if (g_systemCode == nullptr) return;
    const uint32_t start = 0x02000000u + (fsaInit - 0x02044EF4u);
    for (uint32_t i = 0; i < kSystemCodeBytes; i += 4) g_systemCode[i / 4] = Word(start + i);
}

// Says which block it reads BEFORE reading it: if a memory line hangs the core that reads it, the
// last line on the PC names the block. First the line around __FSAShimCheckClientHandle.
bool CheckSystemCode(int client)
{
    if (g_systemCode == nullptr) return SendAll(client, "X no copy of the system code\n", 29);
    const uint32_t start = 0x02000000u + (FsaInitAddress() - 0x02044EF4u);
    char line[160];
    uint32_t differences = 0;
    const auto block = [&](uint32_t from, uint32_t bytes) {
        int n = std::snprintf(line, sizeof(line), "X reading ci%08X\n", 0x02000000u + from);
        if (!SendAll(client, line, n)) return false;
        for (uint32_t i = from; i < from + bytes && i < kSystemCodeBytes; i += 4) {
            const uint32_t now = Word(start + i);
            if (now == g_systemCode[i / 4]) continue;
            if (++differences > 60u) continue;
            n = std::snprintf(line, sizeof(line), "X CHANGED ci%08X: was %08X is %08X\n", 0x02000000u + i, g_systemCode[i / 4], now);
            if (!SendAll(client, line, n)) return false;
        }
        return true;
    };
    for (uint32_t from = 0; from < kSystemCodeBytes; from += 0x4000)
        if (from != 0x44000u && !block(from, 0x4000)) return false;
    for (uint32_t from = 0x44000; from < 0x48000; from += 0x100)
        if (!block(from, 0x100)) return false;
    const int n = std::snprintf(line, sizeof(line), "X done, %u words changed\n", differences);
    return SendAll(client, line, n);
}

// The alarm lock and the per-core alarm queues (they drive every timed sleep).
bool SendAlarms(int client)
{
    const uint32_t fsaInit = FsaInitAddress();
    if (fsaInit <= 1u || Word(fsaInit) != 0x7C0802A6u) return true;
    const uint32_t delta = fsaInit - 0x02044EF4u;
    const uint32_t lock = LisAddi(0x020046E0u + delta, 0x020046E4u + delta);
    if (!Readable(lock)) return true;
    char line[256];
    const OSTime now = OSGetTime();
    int n = std::snprintf(line, sizeof(line), "A now %08X%08X system-now %08X%08X lock %08X %08X %08X %08X\n", uint32_t(uint64_t(now) >> 32),
                          uint32_t(now), uint32_t(uint64_t(OSGetSystemTime()) >> 32), uint32_t(OSGetSystemTime()), Word(lock),
                          Word(lock + 4), Word(lock + 8), Word(lock + 12));
    if (!SendAll(client, line, n)) return false;
    for (uint32_t p = lock - 0x30; p < lock + 0x90; p += 32) {
        n = std::snprintf(line, sizeof(line), "A %08X: %08X %08X %08X %08X %08X %08X %08X %08X\n", p, Word(p), Word(p + 4), Word(p + 8),
                          Word(p + 12), Word(p + 16), Word(p + 20), Word(p + 24), Word(p + 28));
        if (!SendAll(client, line, n)) return false;
    }
    for (int core = 0; core < 3; ++core) {
        // The slot points to a queue; its first and last alarm carry the tag "aLrM".
        const uint32_t q = Word(lock + 0x10 + core * 8);
        if (!Readable(q)) continue;
        n = std::snprintf(line, sizeof(line), "A core%d queue %08X: %08X %08X %08X %08X %08X %08X %08X %08X %08X %08X\n", core, q, Word(q),
                          Word(q + 4), Word(q + 8), Word(q + 12), Word(q + 16), Word(q + 20), Word(q + 24), Word(q + 28), Word(q + 32),
                          Word(q + 36));
        if (!SendAll(client, line, n)) return false;
        uint32_t a = Word(q) == 0x614C724Du ? q : 0;
        for (int k = 0; k < 10 && a == 0; ++k)
            if (Readable(Word(q + k * 4)) && Word(Word(q + k * 4)) == 0x614C724Du) a = Word(q + k * 4);
        for (int i = 0; i < 16 && Readable(a); ++i, a = Word(a + 0x24)) {
            n = std::snprintf(line, sizeof(line), "A core%d #%d %08X: %08X cb=%08X fire=%08X%08X prev=%08X next=%08X period=%08X%08X state=%08X\n",
                              core, i, a, Word(a), Word(a + 0xC), Word(a + 0x18), Word(a + 0x1C), Word(a + 0x20), Word(a + 0x24),
                              Word(a + 0x28), Word(a + 0x2C), Word(a + 0x3C));
            if (!SendAll(client, line, n)) return false;
        }
    }
    return true;
}

bool SendThreads(int client)
{
    const uint32_t fsaInit = FsaInitAddress();
    const uint32_t delta = fsaInit - 0x02044EF4u;
    char line[256];
    int n;
    if (fsaInit > 1u && Word(fsaInit) == 0x7C0802A6u) {
        const uint32_t locks[3] = {LisAddi(fsaInit + 0x28, fsaInit + 0x30), LisAddi(fsaInit + 0x3C, fsaInit + 0x40),
                                   LisAddi(0x02020144u + delta, 0x02020148u + delta)};
        static const char* const names[3] = {"fsa-buffers", "fsa-clients", "scheduler"};
        for (int i = 0; i < 3; ++i) {
            if (!Readable(locks[i])) continue;
            n = std::snprintf(line, sizeof(line), "K %s at %08X: %08X %08X %08X %08X\n", names[i], locks[i], Word(locks[i]),
                              Word(locks[i] + 4), Word(locks[i] + 8), Word(locks[i] + 12));
            if (!SendAll(client, line, n)) return false;
        }
    }
    const auto code = [&](uint32_t a) { return a - delta >= 0x02000000u && a - delta < 0x0206C6E8u; };
    uint32_t t = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(OSGetCurrentThread()));
    for (int i = 0; i < 64 && Readable(Word(t + 0x38C)); ++i) t = Word(t + 0x38C);
    for (int i = 0; i < 64 && Readable(t); ++i, t = Word(t + 0x390)) {
        const uint32_t name = Word(t + 0x5C0), pc = Word(t + 0x98), lr = Word(t + 0x8C);
        n = std::snprintf(line, sizeof(line),
            "T %08X state=%u attr=%02X core=%u prio=%d/%d spin=%u flag=%08X susp=%d pc=%s%08X lr=%s%08X sp=%08X queue=%08X mutex=%08X %.40s\n",
            t, unsigned(Word(t + 0x324) >> 24), unsigned((Word(t + 0x324) >> 16) & 0xFFu), Word(t + 0x1DC),
            int(Word(t + 0x32C)), int(Word(t + 0x330)), unsigned(Word(t + 0x1B8) >> 16), Word(t + 0x5D4), int(Word(t + 0x328)),
            code(pc) ? "ci" : "", code(pc) ? pc - delta : pc, code(lr) ? "ci" : "", code(lr) ? lr - delta : lr, Word(t + 0xC),
            Word(t + 0x35C), Word(t + 0x378), name >= 0x02000000u && (name < 0x10000000u || Mapped(name)) ? reinterpret_cast<const char*>(name) : "-");
        if (!SendAll(client, line, n)) return false;
    }
    // Once: the raw stack under the file callers and coreinit's message driver of each core.
    static bool rawSent = false;
    if (!rawSent) {
        rawSent = true;
        const auto rows = [&](char tag, uint32_t from, uint32_t bytes) {
            for (uint32_t p = from; p < from + bytes; p += 32) {
                uint32_t w[8], any = 0;
                for (int k = 0; k < 8; ++k) any |= w[k] = Word(p + k * 4);
                if (any == 0) continue;
                n = std::snprintf(line, sizeof(line), "%c %08X+%04X: %08X %08X %08X %08X %08X %08X %08X %08X\n", tag, from, p - from,
                                  w[0], w[1], w[2], w[3], w[4], w[5], w[6], w[7]);
                if (!SendAll(client, line, n)) return false;
            }
            return true;
        };
        for (int i = 6; i < 8; ++i)
            if (Readable(g_wiiuPhase[i]) && !rows(i == 6 ? 'R' : 'L', g_wiiuPhase[i] - 0x400, 0x440)) return false;
        if (fsaInit > 1u && Word(fsaInit) == 0x7C0802A6u) {
            const uint32_t driver = LisAddi(0x02034578u + delta, 0x02034580u + delta);
            if (Readable(driver) && (!rows('0', driver, 5952) || !rows('1', driver + 5952, 5952) || !rows('2', driver + 11904, 5952)))
                return false;
        }
    }
    for (int i = 6; i < 8; ++i) {
        const uint32_t sp = g_wiiuPhase[i];
        if (!Readable(sp)) continue;
        std::string out = i == 6 ? "S disc:" : "S log:";
        for (uint32_t p = sp - 0x380; p < sp; p += 4) {
            const uint32_t v = Word(p);
            if ((v & 3u) != 0 || !code(v)) continue;
            std::snprintf(line, sizeof(line), " -%X:ci%08X", sp - p, v - delta);
            out += line;
        }
        out += '\n';
        if (!SendAll(client, out.data(), out.size())) return false;
    }
    return true;
}

// Every thread of Aroma's modules and plugins with its call chain. This thread runs on core 2, so a
// core 2 thread is parked while it is read and its saved state is exact.
// Who used the cores in the last second: sent when the game fell under 28 pictures a second, and
// every 20 s for comparison. In ms for each second.
bool SendCoreUse(int client)
{
    struct Seen { uint32_t thread; uint64_t ns; };
    static Seen before[64], now[64];
    static uint32_t count = 0, lastShown = 0, quiet = 0;
    static OSTime last = 0;
    const OSTime time = OSGetTime();
    if (last != 0 && time - last < OSMillisecondsToTicks(1000)) return true;
    const double sec = last != 0 ? OSTicksToMicroseconds(time - last) / 1e6 : 1.0;
    const uint32_t shown = g_wiiuDiag[4];
    const double fps = (shown - lastShown) / sec;
    const bool report = last != 0 && ((fps < 28.0 && fps > 5.0) || ++quiet % 20u == 0u);
    char line[700];
    int n = std::snprintf(line, sizeof(line), "U fps %.1f", fps);
    uint32_t found = 0;
    uint32_t t = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(OSGetCurrentThread()));
    for (int i = 0; i < 64 && Readable(Word(t + 0x38C)); ++i) t = Word(t + 0x38C);
    for (int i = 0; i < 64 && Readable(t); ++i, t = Word(t + 0x390)) {
        const uint64_t ns = (static_cast<uint64_t>(Word(t + 0x600)) << 32) | Word(t + 0x604);
        now[found++] = {t, ns};
        if (!report) continue;
        for (uint32_t k = 0; k < count; ++k) {
            if (before[k].thread != t) continue;
            const double ms = static_cast<double>(ns - before[k].ns) / 1e6 / sec;
            const uint32_t name = Word(t + 0x5C0);
            if (ms >= 2.0 && n < 640)
                n += std::snprintf(line + n, sizeof(line) - n, " | %08X c%u p%d %.0f %.16s", t, Word(t + 0x1DC), int(Word(t + 0x32C)), ms,
                                   name >= 0x02000000u && (name < 0x10000000u || Mapped(name)) ? reinterpret_cast<const char*>(name) : "-");
        }
    }
    std::memcpy(before, now, sizeof(now));
    count = found;
    last = time;
    lastShown = shown;
    if (!report) return true;
    if (n > 698) n = 698;
    line[n++] = '\n';
    return SendAll(client, line, n);
}
bool SendAromaThreads(int client)
{
    char line[400];
    uint32_t t = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(OSGetCurrentThread()));
    for (int i = 0; i < 96 && Readable(Word(t + 0x38C)); ++i) t = Word(t + 0x38C);
    for (int i = 0; i < 96 && Readable(t); ++i, t = Word(t + 0x390)) {
        const uint32_t name = Word(t + 0x5C0), entry = Word(t + 0x39C);
        if (t < 0x80000000u && entry < 0x80000000u) continue;
        int n = std::snprintf(line, sizeof(line), "M %08X entry=%08X state=%u core=%u prio=%d susp=%d queue=%08X mutex=%08X irqoff=%u %.40s: pc %08X lr %08X", t,
                              entry, unsigned(Word(t + 0x324) >> 24), Word(t + 0x1DC), int(Word(t + 0x32C)), int(Word(t + 0x328)),
                              Word(t + 0x35C), Word(t + 0x378), unsigned(Word(t + 0x1B8) >> 16),
                              Mapped(name) ? reinterpret_cast<const char*>(uintptr_t(name)) : "-", Word(t + 0x98), Word(t + 0x8C));
        uint32_t sp = Word(t + 0xC);
        for (int k = 0; k < 12 && Readable(sp) && n < int(sizeof(line)) - 12; ++k) {
            const uint32_t next = Word(sp);
            if (!Readable(next) || next <= sp || next - sp > 0x10000u) break;
            n += std::snprintf(line + n, sizeof(line) - n, " %08X", Word(next + 4));
            sp = next;
        }
        line[n++] = '\n';
        if (!SendAll(client, line, n)) return false;
    }
    return SendAll(client, "M end\n", 6);
}

int LiveMain(int, void*)
{
    const int server = socket(AF_INET, SOCK_STREAM, 0);
    int one = 1;
    setsockopt(server, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = 4405;
    address.sin_addr.s_addr = INADDR_ANY;
    if (server < 0 || bind(server, reinterpret_cast<sockaddr*>(&address), sizeof(address)) < 0 || listen(server, 1) < 0) {
        WiiUNativeLog("live: no socket");
        return 0;
    }
    // Polled: Cemu 2.6 has no blocking accept().
    setsockopt(server, SOL_SOCKET, SO_NONBLOCK, &one, sizeof(one));
    WiiUNativeLog("live: listening on port 4405");
    while (!g_wiiuQuitting) {
        sockaddr_in peer{};  // Cemu 2.6 needs the address buffer
        socklen_t peerSize = sizeof(peer);
        const int client = accept(server, reinterpret_cast<sockaddr*>(&peer), &peerSize);
        if (client < 0) { OSSleepTicks(OSMillisecondsToTicks(500)); continue; }
        int zero = 0;
        setsockopt(client, SOL_SOCKET, SO_NONBLOCK, &zero, sizeof(zero));
        setsockopt(client, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
        WiiUNativeLog("live: PC connected");
        const OSTime start = OSGetTime();
        { std::lock_guard<std::mutex> lock(g_liveLogMutex); g_liveConnected = true; }
        const bool testDump = WiiUDebugFlag && WiiUDebugFlag("live_dump_test");
        uint32_t lastBeat[2] = {}, still[2] = {}, dumps = 0, lines = 0;
        OSTime lastDump = 0, lastLoop = 0;
        uint32_t slow = 0, slowReports = 0;
        KeepSystemCode();
        const bool aroma = AromaPresent();
        uint32_t badFor[5] = {}, lockedFor[5] = {}, heapReports = 0, heapTurn = 0, threadReports = 0;
        if (!SendAll(client, aroma ? "H Aroma heaps watched\n" : "H no Aroma heaps\n", aroma ? 22 : 17)) { close(client); continue; }
        while (!g_wiiuQuitting) {
            if (g_wiiuInBackground) {
                // The HOME menu is open: cores 0 and 1 are the system's, that is no freeze. Only one short
                // line now and then (the big report used to go out just while the menu was starting).
                uint32_t holder = 0;
                const unsigned locked = WiiUAromaLocks(&holder);
                char quiet[96];
                const int size = std::snprintf(quiet, sizeof(quiet), "menu ms=%u locked=%u holder=%08X freed=%u\n",
                    unsigned(OSTicksToMilliseconds(OSGetTime() - start)), locked, unsigned(holder), unsigned(g_wiiuGuardFreed));
                if (send(client, quiet, size, 0) != size) break;
                still[0] = still[1] = slow = 0;
                lastLoop = 0;
                OSSleepTicks(OSMillisecondsToTicks(100));
                continue;
            }
            if (aroma) {
                // One heap each pass (each is seen every 0.1 s), all of them every 5 s.
                const int i = static_cast<int>(heapTurn++ % 5u);
                const HeapState h = CheckHeap(i);
                badFor[i] = h.why != 0 ? badFor[i] + 1u : 0u;
                lockedFor[i] = h.lock != 0 ? lockedFor[i] + 1u : 0u;
                const bool report = (badFor[i] == 2u || lockedFor[i] == 3u) && heapReports < 12u;
                if (report) ++heapReports;
                if ((report || heapTurn % 250u < 5u) && !SendHeap(client, i, h, report)) break;
                // Aroma's threads: once as they normally are, then several times from the moment a lock is lost.
                if ((heapTurn == 100u || (lockedFor[i] >= 2u && lockedFor[i] % 5u == 2u && threadReports < 25u))) {
                    ++threadReports;
                    if (!SendAromaThreads(client)) break;
                }
            }
            // A core whose tick stands still for about 0.1 s has stopped.
            bool stopped = testDump && ++lines % 250u == 0;
            for (int i = 0; i < 2; ++i) {
                still[i] = g_beats[i] == lastBeat[i] ? still[i] + 1u : 0u;
                lastBeat[i] = g_beats[i];
                if (still[i] >= 4u) stopped = true;
            }
            // Core 2's 20 ms sleep takes over 30 ms: its timer has stopped working.
            const OSTime loopNow = OSGetTime();
            slow = lastLoop != 0 && loopNow - lastLoop > OSMillisecondsToTicks(28) ? slow + 1u : 0u;
            lastLoop = loopNow;
            if ((slow == 3u || slow == 12u || (testDump && lines == 200u)) && slowReports < 6u) {
                ++slowReports;
                if (!SendAll(client, "Z core 2 sleeps too long\n", 25) || !SendAlarms(client)) break;
            }
            if (stopped && dumps < 30u && OSGetTime() - lastDump > OSMillisecondsToTicks(400)) {
                ++dumps;
                lastDump = OSGetTime();
                if (aroma && dumps <= 3u) {
                    bool sent = true;
                    for (int i = 0; i < 5 && sent; ++i) sent = SendHeap(client, i, CheckHeap(i), true);
                    if (!sent) break;
                }
                if (!SendThreads(client) || !SendAlarms(client)) break;
                if ((dumps == 1u || dumps == 20u) && !CheckSystemCode(client)) break;
            }
            {
                std::string log;
                if (g_liveLogMutex.try_lock()) { log.swap(g_liveLog); g_liveLogMutex.unlock(); }
                if (!log.empty() && !SendAll(client, log.data(), log.size())) break;
            }
            if (!SendCoreUse(client)) break;
            const CpuContext* cpu = TryGetCpuContext();
            uint32_t rd[4] = {};
            WiiURenderDiag(rd);
            char line[400];
            const int n = std::snprintf(line, sizeof(line),
                "ms=%u beat=%u,%u,%u exec=%08X lr=%08X disp=%u irq=%u dvd=%u/%u log=%u/%u rend=%u/%u pad=%u/%u rep=%u/%u aud=%u/%u gx=%u,%u list=%u/%u,%u/%u gpu=%u behind\n",
                unsigned(OSTicksToMilliseconds(OSGetTime() - start)), g_beats[0], g_beats[1], g_beats[2],
                RecompMod::CurrentTranslatedExecutionAddress(), cpu ? cpu->lr : 0u, g_wiiuDiag[4], g_wiiuDiag[3],
                g_wiiuPhase[0], g_wiiuPhaseCount[0], g_wiiuPhase[1], g_wiiuPhaseCount[1], g_wiiuPhase[2], g_wiiuPhaseCount[2],
                g_wiiuPhase[3], g_wiiuPhaseCount[3], g_wiiuPhase[4], g_wiiuPhaseCount[4], g_wiiuPhase[5], g_wiiuPhaseCount[5],
                g_gxDiagState, unsigned(g_gxPhase), rd[0], rd[1], rd[2], rd[3],
                g_wiiuPhaseCount[2] != 0u ? unsigned(GX2GetLastSubmittedTimeStamp() - GX2GetRetiredTimeStamp()) : 0u);
            if (send(client, line, n, 0) != n) break;
            OSSleepTicks(OSMillisecondsToTicks(20));
        }
        { std::lock_guard<std::mutex> lock(g_liveLogMutex); g_liveConnected = false; g_liveLog.clear(); }
        close(client);
    }
    close(server);
    return 0;
}

void StartLiveState()
{
    if (!(WiiUDebugFlag && WiiUDebugFlag("live_state"))) return;
    static const OSThreadAttributes cores[3] = {OS_THREAD_ATTRIB_AFFINITY_CPU0, OS_THREAD_ATTRIB_AFFINITY_CPU1, OS_THREAD_ATTRIB_AFFINITY_CPU2};
    for (int i = 0; i < 3; ++i)
        if (OSCreateThread(&g_beatThreads[i], reinterpret_cast<OSThreadEntryPointFn>(BeatMain), i, nullptr, g_beatStacks[i] + sizeof(g_beatStacks[i]),
                           sizeof(g_beatStacks[i]), 8, cores[i])) {
            WiiUEndsAtExit(&g_beatThreads[i]);
            OSResumeThread(&g_beatThreads[i]);
        }
    if (OSCreateThread(&g_liveThread, reinterpret_cast<OSThreadEntryPointFn>(LiveMain), 0, nullptr, g_liveStack + sizeof(g_liveStack), sizeof(g_liveStack), 7,
                       OS_THREAD_ATTRIB_AFFINITY_CPU2)) {
        OSSetThreadName(&g_liveThread, "scooby-live");
        WiiUEndsAtExit(&g_liveThread);
        OSResumeThread(&g_liveThread);
    }
}

// Frees a lock that Aroma has lost, before another core asks for it and stops for good (live55: 1.6 s
// later). It runs on core 2, the only core the game keeps while the HOME menu is open.
int GuardMain(int, void*)
{
    while (!g_wiiuQuitting) {
        uint32_t holder = 0;
        if (WiiUAromaLocks(&holder) != 0) g_wiiuGuardFreed += WiiUFreeLostAromaLocks();
        OSSleepTicks(OSMillisecondsToTicks(g_wiiuInBackground ? 5 : 20));
    }
    return 0;
}

void StartGuard()
{
    if (!AromaPresent()) return;
    if (OSCreateThread(&g_guardThread, GuardMain, 0, nullptr, g_guardStack + sizeof(g_guardStack), sizeof(g_guardStack), 6,
                       OS_THREAD_ATTRIB_AFFINITY_CPU2)) {
        OSSetThreadName(&g_guardThread, "scooby-guard");
        WiiUEndsAtExit(&g_guardThread);
        OSResumeThread(&g_guardThread);
    }
}

void StartWatchdog()
{
    StartGuard();
    if (!WiiUTesting()) return;
    StartSampler();
    StartLiveState();
    if (OSCreateThread(&g_watchdogThread, WatchdogMain, 0, nullptr, g_watchdogStack + sizeof(g_watchdogStack),
                       sizeof(g_watchdogStack), 10, OS_THREAD_ATTRIB_AFFINITY_CPU0)) {
        OSSetThreadName(&g_watchdogThread, "scooby-watchdog");
        WiiUEndsAtExit(&g_watchdogThread);
        OSResumeThread(&g_watchdogThread);
    }
}
}

// Log lines go to the PC instead of the SD card while one is recording.
// How many of Aroma's heaps are locked (0 is normal), and by which thread. For the exit log.
unsigned WiiUAromaLocks(uint32_t* holder)
{
    if (!AromaPresent()) return 0;
    unsigned locked = 0;
    for (const auto& heap : kAromaHeaps)
        if (const uint32_t lock = Word(heap[0] + 0x20); lock != 0) { ++locked; *holder = lock; }
    return locked;
}

// Frees heap locks that Aroma has lost, or the Wii U Menu hangs on them. A lock is normally held for
// microseconds. Lost means: the same thread at every look for 20 ms, not inside a nested use (count
// 0), and the block lists in order. The word is only cleared while it still names that thread.
// With all plugins on there are more than 20000 blocks: why 6 only says that the rest was not looked
// at. Time is measured, not looks: core 2's timer runs at 60 Hz once a lock is lost.
unsigned WiiUFreeLostAromaLocks()
{
    if (!AromaPresent()) return 0;
    static std::mutex one;  // two callers at once could free a lock that was taken again in between
    std::lock_guard<std::mutex> guard(one);
    unsigned freed = 0;
    for (int i = 0; i < 5; ++i) {
        auto* lock = reinterpret_cast<uint32_t*>(static_cast<uintptr_t>(kAromaHeaps[i][0] + 0x20u));
        const uint32_t base = kAromaHeaps[i][0];
        uint32_t holder = Word(base + 0x20);
        bool lost = holder != 0;
        const OSTime since = OSGetTime();
        for (int k = 0; lost && (k < 3 || OSGetTime() - since < static_cast<OSTime>(OSMillisecondsToTicks(20))); ++k) {
            OSSleepTicks(OSMicrosecondsToTicks(500));
            lost = Word(base + 0x20) == holder;
        }
        if (!lost || Word(base + 0x28) != 0) continue;
        if (const uint32_t why = CheckHeap(i).why; why != 0 && why != 6) continue;
        if (__atomic_compare_exchange_n(lock, &holder, 0u, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) ++freed;
    }
    return freed;
}

bool WiiULiveTakeLog(const std::string& block)
{
    std::lock_guard<std::mutex> lock(g_liveLogMutex);
    if (!g_liveConnected || g_liveLog.size() + block.size() > 512u * 1024u) return false;
    g_liveLog += block;
    return true;
}

extern "C" bool WiiUStartTranslatedGame()
{
    StartWatchdog();
    constexpr const char* kTracePath =
        "/vol/external01/wiiu/apps/scooby_refrightened_wiiu/guest_call_trace.bin";
    if (!(WiiUDebugFlag && WiiUDebugFlag("calltrace"))) {
        // Off by default: it wrote every early guest call to SD.
    } else if (!GuestCallTraceEnable(kTracePath)) {
        WiiUNativeLog("trace: guest call trace open FAILED");
    }
    // Mount and validate the player's local matching game data before the
    // runtime DOL loader resolves sys/main.dol. The diagnostics bootstrap
    // does not call this entry point.
    WiiUNativeLog("boot: configuring local GIHE78 data root");
    if (!ConfigureWiiUGameDataRoot()) {
        WiiUNativeLog("boot: data root configuration FAILED");
        return false;
    }
    WiiUNativeLog("boot: local GIHE78 data root ready");
    const bool shaderBypass = CemuCpuTraceShaderBypassRequested();
    if (shaderBypass) WiiUNativeLog("boot: CEMU TRACE MODE - shader compilation bypassed; rendering disabled");
    WiiUNativeLog("boot: starting GX2, renderer and CafeGLSL");
    if (!WiiU::GX2Renderer::Start(!shaderBypass)) {
        WiiUNativeLog("boot: GX2/renderer initialization FAILED");
        return false;
    }
    WiiUNativeLog("boot: renderer ready (render thread %s)", WiiU::GX2Renderer::Threaded() ? "on core 2" : "off");
    GxQueue::Start();
    WiiUNativeLog("boot: initial TV frame ready");

    // Creates GuestFlat-backed memory, seeds GIHE low memory and loads the
    // player's matching local DOL before registry dispatch is frozen.
    WiiUNativeLog("boot: initializing GuestFlat memory and DOL loader");
    SystemBridge::Initialize();
    WiiUNativeLog("boot: registering deferred translated function tables");
    RegisterQueuedBulkTranslatedFunctions();
    WiiUNativeLog("boot: system bridge initialized; finalizing translated registry");
    TranslatedFunctionRegistry::Finalize();

    const TranslatedFunctionInfo* entry =
        TranslatedFunctionRegistry::FindByAddressPtr(kNo100FEntryAddress);
    if (entry == nullptr) {
        WiiUNativeLog("boot: translated entry 0x%08X not found", kNo100FEntryAddress);
        ShutdownGraphics();
        return false;
    }

    WiiUNativeLog("boot: translated entry found at 0x%08X", entry->address);
    InitializePersistentCpuContext();
    CpuContext& cpu = GetPersistentCpuContext();
    cpu.gpr[1] = 0x81700000u; // Same guest stack seed as the existing desktop product.

    WiiUNativeLog("boot: initializing guest fibers");
    Fiber::GuestFiberManager::Initialize();
    {
        CpuContextScope cpuScope(&cpu);
        WiiUNativeLog("boot: entering guest PC=%08X SP=%08X", entry->address, cpu.gpr[1]);
        InvokeIndirectCpu(entry->address, &cpu);
        GuestCallTraceFlush();
        WiiUNativeLog("boot: guest returned PC=%08X LR=%08X", cpu.pc, cpu.lr);
    }
    Fiber::GuestFiberManager::Shutdown();

    // The guest's VI frame boundary still needs to call PresentTVFrame and
    // BeginTVFrame for each frame. Reaching here is only the game's exit path.
    WiiU::GX2Presentation::AdvanceTVFrame();
    ShutdownGraphics();
    GuestCallTraceDisable();
    return true;
}

