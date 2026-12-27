#include <cstdio>
#include <reent.h>
#include <time.h>
#include <proc_ui/procui.h>
#include <coreinit/debug.h>
#include <coreinit/thread.h>
#include <coreinit/time.h>
#include <whb/log.h>
#include <whb/proc.h>
#include <coreinit/systeminfo.h>
#include <unistd.h>
#include <sysapp/launch.h>
#include <sndcore2/core.h>

extern "C" volatile uint32_t g_wiiuHomeRequested;
bool WiiUDebugFlag(const char* name) __attribute__((weak));
extern "C" volatile uint32_t g_wiiuQuitting;
volatile uint32_t g_wiiuQuitting = 0;

// Every thread the port starts. Those that end by themselves at g_wiiuQuitting are waited for: a
// report thread that still ran while the system took the process down crashed on core 2, and the
// console hung on the way back to the Wii U Menu (system log 4075, 2026-12-25).
static OSThread* s_exitThreads[16];
static bool s_exitEnds[16];
static volatile uint32_t s_exitThreadCount = 0;
extern "C" void WiiUStopAtExit(OSThread* thread)
{
    const uint32_t i = __sync_fetch_and_add(&s_exitThreadCount, 1u);
    if (i < 16u) s_exitThreads[i] = thread;
}
extern "C" void WiiUEndsAtExit(OSThread* thread)
{
    const uint32_t i = __sync_fetch_and_add(&s_exitThreadCount, 1u);
    if (i < 16u) { s_exitEnds[i] = true; s_exitThreads[i] = thread; }
}
// How far the exit came, each step written to the SD card at once (exit.txt): the normal log is
// closed by then, and the system keeps nothing when the console hangs without a crash.
static void ExitStage(const char* stage, bool first = false)
{
    OSReport("[Scooby native] exit: %s\n", stage);
    std::FILE* file = std::fopen("/vol/external01/wiiu/apps/scooby_refrightened_wiiu/exit.txt", first ? "wb" : "ab");
    if (file == nullptr) return;
    std::fprintf(file, "%u ms: %s\n", static_cast<unsigned>(OSTicksToMilliseconds(OSGetTime()) % 10000000), stage);
    std::fclose(file);
}
unsigned WiiUAromaLocks(uint32_t* holder);
unsigned WiiUFreeLostAromaLocks();
static void LogAromaLocks()
{
    uint32_t holder = 0;
    char stage[80];
    const unsigned locked = WiiUAromaLocks(&holder);
    std::snprintf(stage, sizeof(stage), "Aroma heaps locked: %u (thread %08X)", locked, static_cast<unsigned>(holder));
    ExitStage(stage);
    if (locked == 0) return;
    const unsigned freed = WiiUFreeLostAromaLocks();
    std::snprintf(stage, sizeof(stage), "Aroma heap locks freed: %u", freed);
    ExitStage(stage);
}
// The report threads end by themselves at g_wiiuQuitting; give them a moment. Threads are NOT
// suspended: OSSuspendThread waits until the other thread reaches a switch point, and the game thread
// is waiting for a screen it never gets back. That hung the console on "Wii U Menu" (exit.txt of
// builds 15 and 17). The game, GX and render threads stand still by then, the system ends them.
static unsigned WaitForThreads(uint32_t timeoutMs)
{
    unsigned running = 0;
    for (uint32_t waited = 0;; waited += 10u) {
        running = 0;
        for (uint32_t i = 0; i < s_exitThreadCount && i < 16u; ++i)
            if (s_exitThreads[i] != nullptr && s_exitEnds[i] && !OSIsThreadTerminated(s_exitThreads[i])) ++running;
        if (running == 0 || waited >= timeoutMs) return running;
        OSSleepTicks(OSMillisecondsToTicks(10));
    }
}
// The C library's own end, after _exit: the last part that could hang unseen.
extern "C" void __real___fini_wut_socket(void);
extern "C" void __wrap___fini_wut_socket(void)
{
    ExitStage("closing the network");
    __real___fini_wut_socket();
    ExitStage("network closed, back to the system");
}
namespace WiiU::GX2Renderer { bool ReleaseScreen(uint32_t timeoutMs); void TakeScreenBack(); }
void WiiUAudioPause(bool pause);
void WiiUNativeLog(const char* format, ...);

// The HOME menu. All the game's time comes from the C library's monotonic clock: it stands still
// while the menu is open, so nothing in the game jumps afterwards.
static volatile bool s_clockStopped = false;
static OSTime s_clockStoppedAt = 0, s_clockLost = 0;  // the game's time when it stopped; ticks left out
extern "C" int __real___wut_clock_gettime(clockid_t clock, struct timespec* out);
extern "C" int __wrap___wut_clock_gettime(clockid_t clock, struct timespec* out)
{
    if (clock != CLOCK_MONOTONIC) return __real___wut_clock_gettime(clock, out);
    const OSTime now = s_clockStopped ? s_clockStoppedAt : OSGetSystemTime() - s_clockLost;
    out->tv_sec = static_cast<time_t>(OSTicksToSeconds(now));
    out->tv_nsec = static_cast<long>(OSTicksToNanoseconds(now - static_cast<OSTime>(OSSecondsToTicks(out->tv_sec))));
    return 0;
}

static uint32_t s_homeVisits = 0;
// 1 while the HOME menu is open: the report threads keep quiet and the lock guard (native_entry.cpp) works.
extern "C" volatile uint32_t g_wiiuInBackground;
volatile uint32_t g_wiiuInBackground = 0;
extern volatile uint32_t g_wiiuGuardFreed;
static void PauseForHomeMenu()
{
    ++s_homeVisits;
    WiiUNativeLog("home: HOME menu opening (%u)", static_cast<unsigned>(s_homeVisits));
    g_wiiuInBackground = 1;
    if (!s_clockStopped) { s_clockStoppedAt = OSGetSystemTime() - s_clockLost; __sync_synchronize(); s_clockStopped = true; }
    WiiUAudioPause(true);
    const bool released = WiiU::GX2Renderer::ReleaseScreen(3000);
    OSReport("[Scooby native] home: screen %s\n", released ? "released" : "NOT released in time");
    // The menu uses the hooked system calls too: it would wait for ever on a lock Aroma has lost.
    uint32_t holder = 0;
    if (WiiUAromaLocks(&holder) != 0) WiiUFreeLostAromaLocks();
}
static void ResumeFromHomeMenu()
{
    WiiU::GX2Renderer::TakeScreenBack();
    if (s_clockStopped) { s_clockLost = OSGetSystemTime() - s_clockStoppedAt; __sync_synchronize(); s_clockStopped = false; }
    WiiUAudioPause(false);
    g_wiiuInBackground = 0;
    WiiUNativeLog("home: back in the game (locks freed by the guard so far: %u)", static_cast<unsigned>(g_wiiuGuardFreed));
}

// The game stands still behind the "connect the Nunchuk" screen (pad.cpp): its clock and sound, not the drawing.
void WiiUHoldGame(bool hold)
{
    if (hold && !s_clockStopped) { s_clockStoppedAt = OSGetSystemTime() - s_clockLost; __sync_synchronize(); s_clockStopped = true; }
    if (!hold && s_clockStopped && !g_wiiuInBackground) { s_clockLost = OSGetSystemTime() - s_clockStoppedAt; __sync_synchronize(); s_clockStopped = false; }
    WiiUAudioPause(hold);
}

// The same while the render thread waits for a level's high-resolution pictures (gx2_renderer.cpp), unless it stands still already.
void WiiUHoldForPictures(bool hold)
{
    static bool mine = false;
    if (hold) { if (!s_clockStopped && !g_wiiuInBackground) { mine = true; WiiUHoldGame(true); } }
    else if (mine) { mine = false; if (!g_wiiuInBackground) WiiUHoldGame(false); }  // else the HOME menu's end does it
}

// WHBProcIsRunning gives the screen away at once, but the render thread must stop first. Other
// threads may stand still while the menu is open: no file and no log from here until it is closed.
extern "C" ProcUIStatus __real_ProcUIProcessMessages(BOOL block);
extern "C" ProcUIStatus __wrap_ProcUIProcessMessages(BOOL block)
{
    ProcUIStatus status = __real_ProcUIProcessMessages(block);
    bool paused = false;
    while (status == PROCUI_STATUS_RELEASE_FOREGROUND || status == PROCUI_STATUS_IN_BACKGROUND) {
        if (status == PROCUI_STATUS_RELEASE_FOREGROUND) {
            if (!paused) PauseForHomeMenu();
            paused = true;
            ProcUIDrawDoneRelease();
        }
        status = __real_ProcUIProcessMessages(TRUE);
    }
    if (paused && status == PROCUI_STATUS_IN_FOREGROUND) ResumeFromHomeMenu();
    return status;
}
#include <whb/sdcard.h>

#include <cstdint>
#include <cstdio>
#include <malloc.h>

#include "native_log.h"

extern "C" bool WiiUStartTranslatedGame();
extern "C" void WiiUInstallRuntimeFailureHandlers();

namespace {
void WriteEarlyBootStage(const char* stage, bool reset)
{
    if (!WHBMountSdCard()) return;
    const char* mount = WHBGetSdCardMountPath();
    if (mount == nullptr || mount[0] == '\0') return;
    char path[512]{};
    std::snprintf(path, sizeof(path),
                  "%s/wiiu/apps/scooby_refrightened_wiiu/early_boot.txt",
                  mount);
    if (std::FILE* file = std::fopen(path, reset ? "wb" : "ab")) {
        std::fprintf(file, "%s\n", stage);
        std::fflush(file);
        std::fclose(file);
    }
}

}

int main(int, char **)
{
    WHBProcInit();
    OSEnableHomeButtonMenu(TRUE);
    WriteEarlyBootStage("PASS: WHBProcInit", true);
    // WUT's CRT has already run the constructor table exactly once here.  Do
    // not replay it: doing so queued every translated registrar twice and made
    // registry startup spend minutes writing duplicate diagnostics to SD.
    WriteEarlyBootStage("PASS: WUT constructors", false);
    WriteEarlyBootStage("BEGIN: native log initialize", false);
    WiiUNativeLogInitialize();
    WriteEarlyBootStage("PASS: native log initialize", false);
    WiiUInstallRuntimeFailureHandlers();
    WriteEarlyBootStage("PASS: failure handlers", false);
    WiiUNativeLog("boot: native main entered");
    WHBLogPrintf("Scooby-Doo Refrightened native runtime");
    WHBLogPrintf("Starting local GIHE78 game runtime...");

    WiiUNativeLog("boot: starting translated game");
    // The translated game nests host calls deeply (every guest bl is a host call), and the default
    // main-thread stack is small: the AX mix ran with ~1.5 KB left and corrupted its own locals.
    // Run the game on core 1 with a 4 MB stack. This thread services ProcUI meanwhile, so the
    // system can close the app (HOME -> Wii U Menu).
    static bool started = false;
    constexpr uint32_t kGameStackBytes = 4u * 1024u * 1024u;
    static OSThread gameThread;
    uint8_t* gameStack = static_cast<uint8_t*>(memalign(16, kGameStackBytes));
    if (gameStack != nullptr &&
        OSCreateThread(&gameThread,
                       [](int, void*) -> int { started = WiiUStartTranslatedGame(); return 0; },
                       0, nullptr, gameStack + kGameStackBytes, kGameStackBytes, 16, OS_THREAD_ATTRIB_AFFINITY_CPU1)) {
        OSSetThreadName(&gameThread, "Scooby game");
        WiiUStopAtExit(&gameThread);
        OSResumeThread(&gameThread);
        const bool homeTest = WiiUDebugFlag && WiiUDebugFlag("home_test");  // leaves by itself after 25 s
        const OSTime started25 = OSGetTime();
        OSSetThreadPriority(OSGetCurrentThread(), 15);  // above the game thread, it only polls
        bool menuLaunched = false;
        while (!OSIsThreadTerminated(&gameThread)) {
            // home_test.flag (Cemu has no HOME menu): the same steps at 14 and 19 s, 3 s each.
            static uint32_t visits = 0;
            if (homeTest && visits < 2u && OSGetTime() - started25 > OSSecondsToTicks(14 + 5 * visits)) {
                ++visits;
                PauseForHomeMenu();
                OSSleepTicks(OSSecondsToTicks(3));
                ResumeFromHomeMenu();
            }
            // The guard thread frees heap locks that Aroma has lost; it does not log itself.
            static uint32_t told = 0;
            if (const uint32_t freed = g_wiiuGuardFreed; freed != told) {
                told = freed;
                WiiUNativeLog("aroma: freed a lost heap lock, %u so far", static_cast<unsigned>(freed));
            }
            if (homeTest && OSGetTime() - started25 > OSSecondsToTicks(25)) g_wiiuHomeRequested = 1;
            if (g_wiiuHomeRequested && !menuLaunched) {
                g_wiiuQuitting = 1;
                const bool released = WiiU::GX2Renderer::ReleaseScreen(1000);
                menuLaunched = true;
                ExitStage(released ? "HOME, graphics stopped" : "HOME, graphics did not stop", true);
                LogAromaLocks();
                SYSLaunchMenu();
            }
            // Cemu has no Wii U Menu to go to: the test takes the exit path 2 s after HOME.
            const bool testExit = homeTest && menuLaunched && OSGetTime() - started25 > OSSecondsToTicks(27);
            if (!WHBProcIsRunning() || testExit) {
                // The system is closing the app (HOME -> Wii U Menu). Leave without running the
                // game's teardown; the game and render threads are still mid-frame.
                if (!g_wiiuQuitting) {
                    g_wiiuQuitting = 1;  // the report threads end by themselves
                    ExitStage("closed from the HOME menu", true);
                    OSSleepTicks(OSMillisecondsToTicks(60));
                }
                WiiUNativeLog("boot: system asked the app to exit");
                WiiUNativeLogShutdown();
                ExitStage("system asked the app to exit");
                LogAromaLocks();
                char left[64];
                std::snprintf(left, sizeof(left), "report threads still running: %u", WaitForThreads(1000));
                ExitStage(left);
                if (AXIsInit()) AXQuit();
                ExitStage("sound closed");
                LogAromaLocks();
                WHBProcShutdown();
                ExitStage("leaving");
                _exit(0);
            }
            OSSleepTicks(OSMillisecondsToTicks(16));
        }
        int result = 0;
        OSJoinThread(&gameThread, &result);
    } else {
        WiiUNativeLog("boot: could not create the 4 MB game thread; running on the main thread");
        started = WiiUStartTranslatedGame();
    }
    if (!started) {
        WHBLogPrintf("Native game startup failed. Check local SD game data and runtime setup.");
        WiiUNativeLogFatal("Native startup failed",
            "Read log.txt for the last completed boot stage.");
    }

    while (WHBProcIsRunning()) {
        OSSleepTicks(OSMillisecondsToTicks(16));
    }

    WiiUNativeLog("boot: translated game returned");
    WiiUNativeLogShutdown();
    WHBProcShutdown();
    return started ? 0 : 1;
}

