#include "game_data_path.h"
#include "native_log.h"

#include <coreinit/debug.h>
#include <coreinit/mutex.h>
#include <coreinit/thread.h>
extern "C" void WiiUEndsAtExit(OSThread* thread);  // native_game_main.cpp
extern "C" volatile uint32_t g_wiiuQuitting;
#include <coreinit/time.h>
#include <whb/sdcard.h>

#include <algorithm>
#include <array>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <string>

extern "C" volatile uint32_t g_wiiuPhase[8], g_wiiuPhaseCount[8];  // live state report, native_entry.cpp
bool WiiULiveTakeLog(const std::string& block);  // native_entry.cpp
bool WiiUTakeRawCrash(char* out, size_t size);  // native_fatal_services.cpp

namespace {
bool g_initialized = false;
bool g_testing = false;
uint32_t g_kept = 0;
OSMutex g_logMutex;  // game and render threads both log
std::string g_path;
std::array<std::array<char, 256>, 8> g_recent{};

// Lines go to a buffer that a background thread appends to log.txt in one open/write/close
// about four times a second. Writing each line from the caller (open, append, close on the SD
// card) stalled the GX thread for 100+ ms whenever the profiler logged its ~30 lines: a visible
// hitch every 4 seconds. log_sync.flag next to log.txt restores the old per-line writes (for
// chasing a hard crash that would lose the buffered lines).
constexpr size_t kPendingCapacity = 64 * 1024;
OSMutex g_pendingMutex;
std::string g_pending;
std::string g_writing;
uint32_t g_dropped = 0;
bool g_async = false;
OSThread g_writerThread;
// fopen/fwrite/fclose on the SD card need more than 16 KB of stack: the old 16 KB stack overflowed
// into the log buffers next to it and fclose then freed a pointer made of text (console crash).
alignas(16) uint8_t g_writerStack[64 * 1024];

void WriteBlock(const std::string& block)
{
    if (block.empty()) return;
    if (WiiULiveTakeLog(block)) return;  // a PC is recording: keep off the SD card
    g_wiiuPhase[7] = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(__builtin_frame_address(0)));
    ++g_wiiuPhaseCount[1];
    g_wiiuPhase[1] = 1;
    if (std::FILE* file = std::fopen(g_path.c_str(), "ab")) {
        g_wiiuPhase[1] = 2;
        std::fwrite(block.data(), 1, block.size(), file);
        std::fflush(file);
        g_wiiuPhase[1] = 3;
        std::fclose(file);
    }
    g_wiiuPhase[1] = 0;
}

// Takes what is buffered and writes it. g_logMutex orders writers (this thread, a fatal flush).
void FlushPending()
{
    OSLockMutex(&g_logMutex);
    OSLockMutex(&g_pendingMutex);
    g_writing.swap(g_pending);
    const uint32_t dropped = g_dropped;
    g_dropped = 0;
    OSUnlockMutex(&g_pendingMutex);
    if (dropped != 0) {
        char note[64];
        std::snprintf(note, sizeof(note), "log: %u line(s) dropped (buffer full)\n", static_cast<unsigned>(dropped));
        g_writing += note;
    }
    char crash[256];
    if (WiiUTakeRawCrash(crash, sizeof(crash))) g_writing += crash;
    WriteBlock(g_writing);
    g_writing.clear();
    OSUnlockMutex(&g_logMutex);
}

int WriterMain(int, void*)
{
    while (!g_wiiuQuitting) {  // the last lines are written by WiiUNativeLogShutdown
        OSSleepTicks(OSMillisecondsToTicks(250));
        FlushPending();
    }
    return 0;
}
uint32_t g_recentNext = 0;
uint32_t g_recentCount = 0;

void Remember(const char* line)
{
    if (line == nullptr) return;
    auto& slot = g_recent[g_recentNext];
    std::snprintf(slot.data(), slot.size(), "%s", line);
    g_recentNext = (g_recentNext + 1u) % g_recent.size();
    if (g_recentCount < g_recent.size()) ++g_recentCount;
}

// What a normal run writes to the SD card: the start, and what went wrong. The rest is only remembered for the
// crash screen. Never more than 200 lines.
bool WorthWriting(const char* line)
{
    if (g_testing) return true;
    const auto starts = [&](const char* s) { return std::strncmp(line, s, std::strlen(s)) == 0; };
    const auto has = [&](const char* s) { return std::strstr(line, s) != nullptr; };
    if (starts("FATAL")) return true;
    if (!starts("boot:") && !starts("log:") && !starts("aroma:") && !has("FAILED") && !has("no memory") && !has("damaged") &&
        (!has("failed") || starts("hd:") || starts("ft:"))) return false;
    return ++g_kept <= 200u;
}

void AppendRecent(char* out, size_t capacity)
{
    if (out == nullptr || capacity == 0) return;
    size_t used = std::strlen(out);
    const uint32_t first = (g_recentNext + static_cast<uint32_t>(g_recent.size()) -
                            g_recentCount) % static_cast<uint32_t>(g_recent.size());
    for (uint32_t i = 0; i < g_recentCount && used + 2 < capacity; ++i) {
        const char* line = g_recent[(first + i) % g_recent.size()].data();
        const int written = std::snprintf(out + used, capacity - used, "\n%s", line);
        if (written <= 0) break;
        used += std::min(static_cast<size_t>(written), capacity - used - 1u);
    }
}
}

void WiiUFsaReport();
bool OpenLogFile();
// Installed without the game's folder on the SD card: no log file, the last lines are kept for the error screen.
bool WiiUNativeLogInitialize()
{
    if (g_initialized) return true;
    if (OpenLogFile()) return true;
    if (!WiiUInstalled()) return false;
    g_path.clear();
    g_async = false;
    OSInitMutex(&g_pendingMutex);
    g_initialized = true;
    return true;
}

bool OpenLogFile()
{
    OSInitMutex(&g_logMutex);
    if (!WHBMountSdCard()) {
        OSReport("[Scooby native] SD mount failed; file log unavailable\n");
        return false;
    }
    const char* mount = WHBGetSdCardMountPath();
    if (mount == nullptr || mount[0] == '\0') {
        OSReport("[Scooby native] SD mount path unavailable\n");
        return false;
    }
    g_path = std::string(mount) +
        "/wiiu/apps/scooby_refrightened_wiiu/log.txt";
    std::FILE* file = std::fopen(g_path.c_str(), "wb");
    if (file == nullptr) {
        OSReport("[Scooby native] Could not open %s\n", g_path.c_str());
        return false;
    }
    std::setvbuf(file, nullptr, _IONBF, 0);
    // Keep the first marker below the C++ formatting/OSReport layer. If an
    // early runtime fault occurs inside WiiUNativeLog itself, hardware still
    // leaves a useful byte-level checkpoint on SD.
    static constexpr char kOpenedMarker[] = "stage: native log file opened\n";
    std::fwrite(kOpenedMarker, 1, sizeof(kOpenedMarker) - 1u, file);
    std::fflush(file);
    std::fclose(file);
    OSInitMutex(&g_pendingMutex);
    {
        const std::string flag = std::string(mount) + "/wiiu/apps/scooby_refrightened_wiiu/log_sync.flag";
        std::FILE* f = std::fopen(flag.c_str(), "rb");
        g_async = f == nullptr;
        if (f) std::fclose(f);
        const std::string testing = std::string(mount) + "/wiiu/apps/scooby_refrightened_wiiu/testing.flag";
        f = std::fopen(testing.c_str(), "rb");
        g_testing = f != nullptr;
        if (f) std::fclose(f);
    }
    if (g_async) {
        g_pending.reserve(kPendingCapacity);
        g_writing.reserve(kPendingCapacity);
        if (OSCreateThread(&g_writerThread, WriterMain, 0, nullptr, g_writerStack + sizeof(g_writerStack),
                           sizeof(g_writerStack), 20, OS_THREAD_ATTRIB_AFFINITY_ANY)) {
            OSSetThreadName(&g_writerThread, "scooby-log-writer");
            WiiUEndsAtExit(&g_writerThread);
            OSResumeThread(&g_writerThread);
        } else {
            g_async = false;
        }
    }
    g_initialized = true;
    WiiUNativeLog("log: opened %s (%s)", g_path.c_str(), g_async ? "buffered, background writer" : "one write per line");
    WiiUFsaReport();
    return true;
}

void WiiUNativeLogShutdown()
{
    if (g_initialized) {
        WiiUNativeLog("log: closing");
        if (g_async) FlushPending();
        g_initialized = false;
    }
}

void WiiUNativeLog(const char* format, ...)
{
    if (format == nullptr) return;
    char line[512]{};
    va_list args;
    va_start(args, format);
    std::vsnprintf(line, sizeof(line), format, args);
    va_end(args);
    if (!g_initialized) {
        Remember(line);
        OSReport("[Scooby native] %s\n", line);
        return;
    }
    if (!WorthWriting(line)) {
        OSLockMutex(&g_pendingMutex);
        Remember(line);
        OSUnlockMutex(&g_pendingMutex);
        return;
    }
    if (g_async) {
        ++g_wiiuPhaseCount[4]; g_wiiuPhase[4] = 1;
        OSReport("[Scooby native] %s\n", line);
        g_wiiuPhase[4] = 0;
        OSLockMutex(&g_pendingMutex);
        Remember(line);
        const bool full = g_pending.size() + std::strlen(line) + 1u > kPendingCapacity;
        if (!full) {
            g_pending += line;
            g_pending += '\n';
        }
        OSUnlockMutex(&g_pendingMutex);
        if (full) {
            // A burst (boot logs thousands of lines) outran the writer: write the buffer here,
            // then keep the line. Nothing is dropped.
            FlushPending();
            OSLockMutex(&g_pendingMutex);
            if (g_pending.size() + std::strlen(line) + 1u <= kPendingCapacity) {
                g_pending += line;
                g_pending += '\n';
            } else {
                ++g_dropped;
            }
            OSUnlockMutex(&g_pendingMutex);
        }
        return;
    }
    OSLockMutex(&g_logMutex);
    Remember(line);
    OSReport("[Scooby native] %s\n", line);
    if (!g_path.empty()) {
        // Close every record so a hard Cafe OS exception/reboot cannot discard
        // the entire open-file journal from the SD filesystem cache.
        if (std::FILE* file = std::fopen(g_path.c_str(), "ab")) {
            std::fprintf(file, "%s\n", line);
            std::fflush(file);
            std::fclose(file);
        }
    }
    OSUnlockMutex(&g_logMutex);
}

void WiiUNativeLogFatal(const char* heading, const char* details,
                        uint32_t guestPc, uint32_t guestLr) noexcept
{
    char message[2048]{};
    std::snprintf(message, sizeof(message), "%s: %s\nPC=%08X LR=%08X\nLast log:",
                  heading != nullptr ? heading : "Fatal",
                  details != nullptr ? details : "",
                  static_cast<unsigned>(guestPc), static_cast<unsigned>(guestLr));
    AppendRecent(message, sizeof(message));
    WiiUNativeLog("FATAL %s: %s PC=%08X LR=%08X",
                  heading != nullptr ? heading : "Fatal",
                  details != nullptr ? details : "",
                  static_cast<unsigned>(guestPc), static_cast<unsigned>(guestLr));
    if (g_async && g_initialized) FlushPending();
    OSFatal(message);
}

bool WiiUTesting() { return g_testing; }

const char* WiiUNativeLogPath()
{
    return g_path.c_str();
}

