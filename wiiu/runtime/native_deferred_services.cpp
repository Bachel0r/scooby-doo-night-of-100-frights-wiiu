#include "native_log.h"
#include <cstring>
#include "abi_bridge.h"
#include "ppc_runtime.h"
#include "guest_interrupt_context.h"
#include "memory.h"

#include <coreinit/thread.h>
#include <coreinit/time.h>
#include <sndcore2/core.h>
#include <sndcore2/device.h>

#include <cstdint>
#include <cstdio>

// Network and NAND callback queues are desktop host services. The Wii U
// runtime has no asynchronous work to dispatch until native backends enqueue
// it, but these scheduler hooks must remain present for the real alarm loop.
bool Network_HLE_ProcessCompletions(CpuContext*)
{
    return false;
}

bool NandProcessPendingCallbacks(CpuContext*, int)
{
    return false;
}

// VI retrace clock: NTSC 59.94 Hz from the Cafe system timer. The guest's
// retrace queue and pre/post callbacks run from the scheduler idle loop, the
// interrupt-enable pump and VIWaitForRetrace, as the VI interrupt would.
extern "C" void WiiUVIDeliverRetrace(CpuContext* ctx);
extern "C" void OS_HLE_BeginDeferredGuestCallbacks();
extern "C" void OS_HLE_EndDeferredGuestCallbacks();
extern "C" void OS_HLE_ServiceAsyncInterrupts();
bool OS_HLE_InterruptsEnabled() noexcept;

namespace {
OSTime g_nextRetrace = 0;

OSTime RetraceInterval() { return OSNanosecondsToTicks(16683333); }

// Deliver every retrace that is due (at most maxCount), keeping the cadence
// but dropping a backlog after long stalls such as SD loads.
int DeliverDueRetraces(CpuContext* cpu, int maxCount) {
    const OSTime now = OSGetSystemTime();
    if (g_nextRetrace == 0) {
        g_nextRetrace = now + RetraceInterval();
        return 0;
    }
    int delivered = 0;
    while (delivered < maxCount && now >= g_nextRetrace) {
        g_nextRetrace += RetraceInterval();
        WiiUVIDeliverRetrace(cpu);
        ++delivered;
    }
    if (now >= g_nextRetrace) {
        g_nextRetrace = now + RetraceInterval();
    }
    return delivered;
}
} // namespace

void VI_HLE_ForceRetrace(CpuContext* cpu)
{
    g_nextRetrace = OSGetSystemTime() + RetraceInterval();
    WiiUVIDeliverRetrace(cpu);
}

void VI_HLE_PollRetrace(CpuContext* cpu) { DeliverDueRetraces(cpu, 2); }

void VI_HLE_ProcessRetracesDeferred(int maxToProcess)
{
    if (maxToProcess <= 0 || !OS_HLE_InterruptsEnabled()) {
        return;
    }
    GuestInterruptCallbackContext interrupt;
    OS_HLE_BeginDeferredGuestCallbacks();
    DeliverDueRetraces(interrupt.get(), maxToProcess);
    OS_HLE_EndDeferredGuestCallbacks();
}

void VI_HLE_WaitForNextRetracePoll()
{
    const OSTime now = OSGetSystemTime();
    const OSTime limit = OSMillisecondsToTicks(1);
    OSTime wait = g_nextRetrace > now ? g_nextRetrace - now : 0;
    if (wait > limit) wait = limit;
    if (wait > 0) OSSleepTicks(wait);
}

uint64_t VI_HLE_DetNextRetraceTicks() { return UINT64_MAX; }

extern "C" void WiiUVIWaitAndDeliverRetrace(CpuContext* ctx)
{
    const OSTime now = OSGetSystemTime();
    if (g_nextRetrace == 0) {
        g_nextRetrace = now + RetraceInterval();
    }
    if (g_nextRetrace > now) {
        OSSleepTicks(g_nextRetrace - now);
    }
    if (DeliverDueRetraces(ctx, 1) == 0) {
        VI_HLE_ForceRetrace(ctx);
    }
}

// AX frame clock. There is no DSP on this path, so the game's AX user frame
// callback (AXRegisterCallback stores it at r13-28816; NO100F's is 0x800D9EF8)
// is called every 5 ms, as __AXOutNewFrame would after each DSP frame. NO100F's
// sound fades (0x800D85EC, 0x800D875C) wait on a counter only that callback
// advances. Voices stay silent until a native AX output backend exists.
namespace {
OSTime g_nextAxFrame = 0;
OSTime AxFrameInterval() { return OSMicrosecondsToTicks(5000); }
constexpr int32_t kAxUserCallbackSdaOffset = -28816;
bool g_axPumpBusy = false;
} // namespace

extern "C" void WiiUAxPumpFrames(int maxFrames)
{
    if (g_axPumpBusy || maxFrames <= 0 || !OS_HLE_InterruptsEnabled()) return;
    const OSTime now = OSGetSystemTime();
    if (g_nextAxFrame == 0) {
        g_nextAxFrame = now + AxFrameInterval();
        return;
    }
    if (now < g_nextAxFrame) return;
    GuestInterruptCallbackContext interrupt;
    CpuContext* cpu = interrupt.get();
    const uint32_t callback = Memory::Read32(cpu->gpr[13] + static_cast<uint32_t>(kAxUserCallbackSdaOffset));
    if (callback < 0x80000000u || callback >= 0x81800000u) {
        g_nextAxFrame = now + AxFrameInterval();
        return;
    }
    static bool logged = false;
    if (!logged) {
        logged = true;
        WiiUNativeLog("audio: AX frame pump driving user callback %08X every 5 ms", callback);
    }
    g_axPumpBusy = true;
    OS_HLE_BeginDeferredGuestCallbacks();
    int delivered = 0;
    while (delivered < maxFrames && now >= g_nextAxFrame) {
        g_nextAxFrame += AxFrameInterval();
        InvokeIndirectCpu(callback, cpu);
        ++delivered;
    }
    OS_HLE_EndDeferredGuestCallbacks();
    g_axPumpBusy = false;
    if (now >= g_nextAxFrame) g_nextAxFrame = now + AxFrameInterval();
}

// Called by translated NO100F wait loops patched by tools/patch_no100f_shards.py:
// the loop would otherwise spin forever with nothing to deliver its interrupts.
extern "C" void WiiUGuestSpinWait(CpuContext* ctx)
{
    (void)ctx;
    // Same pump as an interrupt-enable edge: VI retraces, alarms, DVD/ARQ callbacks and AX frames.
    OS_HLE_ServiceAsyncInterrupts();
    OSSleepTicks(OSMicrosecondsToTicks(250));
}

// Test switch: an (empty) file skip_movies.flag next to the WUHB makes the
// patched movie player (fn_800DA8F8, see tools/patch_no100f_shards.sh) return
// at once, so the logos and the attract movie are skipped. Read once per run.
// Test switches: an empty file <name>.flag next to the WUHB. Read once per name.
// Only looked for in a test run (testing.flag), but for the two that are a matter of taste.
bool WiiUDebugFlag(const char* name)
{
    if (!WiiUTesting() && std::strcmp(name, "aspect_4x3") != 0 && std::strcmp(name, "no_live_scenes") != 0) return false;
    char path[160];
    std::snprintf(path, sizeof(path), "/vol/external01/wiiu/apps/scooby_refrightened_wiiu/%s.flag", name);
    bool present = false;
    if (std::FILE* file = std::fopen(path, "rb")) {
        std::fclose(file);
        present = true;
    }
    WiiUNativeLog("debug flag %s: %s", name, present ? "ON" : "off");
    return present;
}

extern "C" bool WiiUSkipMovies()
{
    static int state = -1;
    if (state < 0) {
        state = 0;
        if (std::FILE* file = std::fopen("/vol/external01/wiiu/apps/scooby_refrightened_wiiu/skip_movies.flag", "rb")) {
            std::fclose(file);
            state = 1;
        }
        WiiUNativeLog("movies: skip_movies.flag %s", state ? "present - Bink movies skipped" : "absent");
    }
    return state == 1;
}

// Audio_HLE_Poll / Audio_HLE_PollDeferred / Audio_HLE_DetNextEventTicks come from the AX/DSP HLE
// (wiicompiled/runtime/src/hle/audio/audio.cpp): AI DMA blocks run the game's __AXOutAiCallback, which
// runs __AXOutNewFrame and the AX user callback. WiiUAxPumpFrames (user callback only) is kept for reference.

// __OSInitAudioSystem (0x801049A8) is overridden by hle/audio/audio.cpp (ARAM, DSP HLE, output).

// Guest OSReport is diagnostic-only and must never block game startup on a
// missing desktop formatter. Native runtime checkpoints remain available in
// log.txt; a Cafe guest-report formatter can be added independently later.
extern "C" void WiiUGuestOSReport(CpuContext*)
{
}
REGISTER_NATIVE_FUNCTION_AS(0x8001601Cu, WiiUGuestOSReport,
                            "WiiUGuestOSReport");

// OSGetSoundMode (801077E8) reads bit 2 of the flags byte in the console's SRAM copy (8026D100+0x13):
// set = stereo. There is no SRAM here, so it was always 0 = mono. Fill it from the Wii U's own TV
// sound setting (mono, stereo or surround) the first time the game asks; the game's sound option can
// still change it afterwards.
extern "C" void WiiUSoundModeFromConsole()
{
    static bool done = false;
    if (done) return;
    done = true;
    if (!AXIsInit()) {  // same settings as AudioBackend, which then finds AX already open
        AXInitParams params{};
        params.renderer = AX_INIT_RENDERER_48KHZ;
        params.pipeline = AX_INIT_PIPELINE_SINGLE;
        AXInitWithParams(&params);
    }
    constexpr AXDeviceMode kModeMono = 5;  // AX: 0 stereo, 1 surround, 3 six channels, 5 mono
    AXDeviceMode mode = 0;
    const int32_t result = static_cast<int32_t>(AXGetDeviceMode(AX_DEVICE_TYPE_TV, &mode));
    const bool mono = result == 0 && mode == kModeMono;
    const uint8_t flags = Memory::Read8(0x8026D113u);
    Memory::Write8(0x8026D113u, static_cast<uint8_t>(mono ? (flags & ~4u) : (flags | 4u)));
    WiiUNativeLog("sound: console TV mode %u (result %d): game starts in %s", static_cast<unsigned>(mode),
                  static_cast<int>(result), mono ? "mono" : "stereo");
}
