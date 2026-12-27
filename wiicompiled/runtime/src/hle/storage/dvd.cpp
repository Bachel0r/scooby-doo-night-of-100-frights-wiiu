#include <cstdint>
#if defined(__WIIU__)
extern "C" volatile uint32_t g_wiiuPhase[8], g_wiiuPhaseCount[8];  // live state report, native_entry.cpp
#endif
#include "hle_stubs.h"
#if defined(__WIIU__)
extern "C" volatile uint32_t g_wiiuDiag[8] __attribute__((weak));
#define WIIU_DIAG_INC(i) do { if (g_wiiuDiag) ++g_wiiuDiag[i]; } while (0)
#else
#define WIIU_DIAG_INC(i) ((void)0)
#endif
#include "isa/big_endian.h"
#include "hle/dvd_contract.h"
#include "hle/runtime_parse_helpers.h"
#include "memory.h"

// Defined in hle/gx/gx_objects.cpp. DVD reads are DMA-class writes to guest
// RAM: the game brackets them with DCInvalidateRange (not a flush), so the GX
// layer's caches must be notified explicitly that these bytes changed.
extern "C" void GxNotifyGuestRamDmaWrite(uint32_t addr, uint32_t size);
void* GuestToHostPtr(uint32_t addr, size_t len);
#include "hle/storage/riivolution.h"
#include "ppc_runtime.h"
#include "recomp_mod_loader.h"
#include "runtime_config.h"
#include "runtime_log.h"
#include "runtime_product.h"

#if defined(__WIIU__)
#include <coreinit/dynload.h>
bool WiiUInstalled();  // wiiu/runtime/fsa_direct.cpp
#include <coreinit/filesystem_fsa.h>
#include <coreinit/memdefaultheap.h>
#include <coreinit/event.h>
#include <coreinit/thread.h>
extern "C" void WiiUStopAtExit(OSThread* thread);  // native_game_main.cpp
#include <coreinit/time.h>
extern "C" void WiiULevelFileRead(const char* path) __attribute__((weak));  // gx2_renderer.cpp
bool WiiUDebugFlagDvd(const char* name) __asm__("_Z13WiiUDebugFlagPKc") __attribute__((weak));
#endif

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif
#include <cstdint>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <algorithm>
#include <vector>
#include <string>
#include <map>
#include <unordered_set>
#include <filesystem>
#include <iostream>
#include <fstream>
#include <mutex>
#include <atomic>
#include <chrono>
#include <memory>
#include <thread>
#include <unordered_map>
#include <sstream>
#include <deque>
#include <utility>

namespace fs = std::filesystem;

#if defined(__WIIU__)
extern void WiiUNativeLog(const char* format, ...) __attribute__((weak));
#define DVD_WIIU_LOG(...) do { if (WiiUNativeLog) WiiUNativeLog(__VA_ARGS__); } while (false)
#else
#define DVD_WIIU_LOG(...) ((void)0)
#endif

// ============================================================================
// Configuration
// ============================================================================

// The extracted ISO "DATA" folder. We map its "files" subfolder to the DVD
// root "/" and its "sys" subfolder to "/sys/". The root is user-owned input:
// it is never embedded into or copied by the public runtime.
static fs::path g_dvdRoot;
static std::once_flag g_dvdRootOnce;

static uint32_t CurrentDiscGameCode() {
    return RuntimeHle::CurrentGameCode(0x52385045u); // SMNE (NSMBW) fallback
}

// ============================================================================
// DVD Constants & Structures
// ============================================================================

#define DVD_STATE_FATAL_ERROR  -1
#define DVD_STATE_END           0
#define DVD_STATE_BUSY          1
#define DVD_STATE_WAITING       2
#define DVD_STATE_COVER_CLOSED  3
#define DVD_STATE_NO_DISK       4
#define DVD_STATE_COVER_OPEN    5

// Offsets in DVD Command Block (OS standard)
#define DVD_CB_OFFSET_STATE       0x0C
#define DVD_CB_OFFSET_TRANSFERRED 0x20
#define DVD_FILEINFO_OFFSET_ADDR  0x30
#define DVD_FILEINFO_OFFSET_LEN   0x34

struct DVDFileEntry {
    fs::path hostPath;
    std::string dvdPath;  // Virtual Wii path (e.g., "/Race/Course.szs")
    uint32_t size;
    uint32_t discOffsetWords = 0;
    bool isDirectory = false;
};

struct FstFileEntry {
    uint32_t start;
    uint32_t end;
    uint32_t size;
    std::string dvdPath;
    fs::path hostPath;
};

// Global State
static std::vector<DVDFileEntry> g_fileEntries;

// ============================================================================
// Host read cache
// ============================================================================

// The game's reads (course and object archives, and the music it streams while playing) run on the
// one host thread every guest thread shares, so a slow read stalls the frame. Each read used to open
// the file again, which on a busy PC (antivirus and sync filters, a hard disk) took long enough to
// drop frames during play. On Windows the whole disc (about 340 MB) is read into memory once, on a
// background thread at the lowest I/O priority, and reads are then served from it. Phones keep
// reading from flash, which is fast and has less memory to spare.
namespace {

#if defined(__WIIU__)
// The file calls below go straight to the system: wiiu/runtime/fsa_direct.cpp.
constexpr const char* kWiiUDvdRoot =
    "/vol/external01/wiiu/apps/scooby_refrightened_wiiu/Disc/DATA";
constexpr const char* kWiiUDvdRootInstalled = "/vol/content/Disc/DATA";
FSAClientHandle g_wiiuFsaClient = static_cast<FSAClientHandle>(-1);
bool g_wiiuFsaStarted = false;

FSAClientHandle WiiUFsaClient() {
    if (!g_wiiuFsaStarted) {
        FSAInit();
        g_wiiuFsaClient = FSAAddClient(nullptr);
        g_wiiuFsaStarted = true;
        DVD_WIIU_LOG("dvd-fsa: client=%d", static_cast<int>(g_wiiuFsaClient));
    }
    return g_wiiuFsaClient;
}

// Open files kept between reads: opening a file on the SD card costs milliseconds, and the game
// streams movies and music in ~45 small reads a second on its own thread.
struct OpenWiiUFile { std::string path; FSAFileHandle file = 0; uint32_t size = 0; uint32_t lastUse = 0; };
OpenWiiUFile g_openFiles[6];
uint32_t g_openFileClock = 0;
std::mutex g_openFilesMutex;
uint64_t g_fsaReadTicks = 0;
uint32_t g_fsaReadCount = 0, g_fsaOpenCount = 0;

bool ReadWiiUFileExactOpen(const fs::path& path, uint64_t offset, uint32_t length,
                           std::vector<uint8_t>& destination, DvdReadContract::HostReadFailure& failure);

bool ReadWiiUFileExactIo(const fs::path& path, uint64_t offset, uint32_t length,
                         std::vector<uint8_t>& destination,
                         DvdReadContract::HostReadFailure& failure);

// Every disc read runs on this thread. The whole console froze when the game thread (core 1, on a
// coroutine stack that Cafe OS does not know about) made a file system call: core 1 stopped for
// good inside FSASetPosFile. dvd_direct.flag reads on the calling thread as before.
struct ReadJob {
    const fs::path* path; uint64_t offset; uint32_t length;
    std::vector<uint8_t>* destination; DvdReadContract::HostReadFailure* failure; bool ok;
    bool plain;  // from the card, whatever is in memory
};
ReadJob g_readJob;
std::atomic<bool> g_readJobPending{false};

// Movies and music are read in 4 KB steps, some 75 a second, and each one held up the game for 2-3 ms.
// When a file is read straight on, the disc thread fetches the next pieces beforehand and the game takes
// them from memory. dvd_noahead.flag switches it off.
constexpr uint32_t kAheadBytes = 32u * 1024u;
struct AheadFile {
    std::string path;
    uint32_t next = 0, runs = 0, size = 0, lastUse = 0, generation = 0;
    struct Piece { uint32_t at = 0; std::vector<uint8_t> bytes; } pieces[2];  // in file order
};
AheadFile g_ahead[4];
std::mutex g_aheadMutex;  // never held during a file call
uint32_t g_aheadClock = 0, g_aheadHits = 0, g_aheadReads = 0;
uint32_t g_lastIoFileSize = 0;  // disc thread only

AheadFile* FindAhead(const std::string& path) {
    for (auto& a : g_ahead) if (a.path == path) return &a;
    return nullptr;
}

// Takes the bytes from the pieces if all of them are there.
bool TakeAhead(const std::string& path, uint64_t offset, uint32_t length, std::vector<uint8_t>& destination) {
    std::lock_guard<std::mutex> lock(g_aheadMutex);
    AheadFile* a = FindAhead(path);
    if (!a || length == 0 || a->pieces[0].bytes.empty() || offset < a->pieces[0].at) return false;
    const uint64_t end = offset + length;
    const auto& last = a->pieces[1].bytes.empty() ? a->pieces[0] : a->pieces[1];
    if (end > uint64_t(last.at) + last.bytes.size()) return false;
    destination.resize(length);
    for (const auto& piece : a->pieces) {
        const uint64_t from = std::max<uint64_t>(offset, piece.at), to = std::min<uint64_t>(end, uint64_t(piece.at) + piece.bytes.size());
        if (from < to) std::memcpy(destination.data() + (from - offset), piece.bytes.data() + (from - piece.at), size_t(to - from));
    }
    a->next = static_cast<uint32_t>(end);
    a->lastUse = ++g_aheadClock;
    while (!a->pieces[0].bytes.empty() && end >= uint64_t(a->pieces[0].at) + a->pieces[0].bytes.size()) {
        a->pieces[0] = std::move(a->pieces[1]);
        a->pieces[1] = {};
    }
    ++g_aheadHits;
    return true;
}

// After a read that went to the card: is this file being read straight on?
void NoteRead(const std::string& path, uint64_t offset, uint32_t length) {
    std::lock_guard<std::mutex> lock(g_aheadMutex);
    AheadFile* a = FindAhead(path);
    if (!a) {
        a = &g_ahead[0];
        for (auto& b : g_ahead) if (b.lastUse < a->lastUse) a = &b;
        const uint32_t generation = a->generation;
        *a = AheadFile{};
        a->generation = generation;
        a->path = path;
        a->next = UINT32_MAX;
    }
    a->runs = offset == a->next && length <= kAheadBytes ? a->runs + 1u : 0u;
    a->next = static_cast<uint32_t>(offset + length);
    a->size = g_lastIoFileSize;
    a->lastUse = ++g_aheadClock;
    ++a->generation;  // a piece on its way belongs to the old place
    a->pieces[0] = {}; a->pieces[1] = {};
}
std::mutex g_readJobMutex;
OSEvent g_readJobReady, g_readJobDone;
OSThread g_readThread;
alignas(16) uint8_t g_readThreadStack[128 * 1024];

// Fetches one piece that is missing. False: nothing to do.
bool FetchAhead() {
    std::string path;
    uint32_t at = 0, length = 0, generation = 0;
    int slot = -1;
    {
        std::lock_guard<std::mutex> lock(g_aheadMutex);
        for (int i = 0; i < 4 && slot < 0; ++i) {
            const AheadFile& a = g_ahead[i];
            if (a.runs < 2u || !a.pieces[1].bytes.empty()) continue;
            at = a.pieces[0].bytes.empty() ? a.next : a.pieces[0].at + static_cast<uint32_t>(a.pieces[0].bytes.size());
            if (at >= a.size) continue;
            length = std::min(kAheadBytes, a.size - at);
            path = a.path; generation = a.generation; slot = i;
        }
    }
    if (slot < 0) return false;
    std::vector<uint8_t> bytes;
    DvdReadContract::HostReadFailure failure;
    const bool ok = ReadWiiUFileExactIo(fs::path(path), at, length, bytes, failure);
    std::lock_guard<std::mutex> lock(g_aheadMutex);
    ++g_aheadReads;
    AheadFile& a = g_ahead[slot];
    if (a.generation != generation) return true;
    if (!ok) { a.runs = 0; return true; }
    auto& piece = a.pieces[a.pieces[0].bytes.empty() ? 0 : 1];
    // The game may have used up the first piece meanwhile; this one still follows directly on it.
    piece.at = at;
    piece.bytes = std::move(bytes);
    return true;
}

int ReadThreadMain(int, void*) {
    static const bool ahead = !(WiiUDebugFlagDvd && WiiUDebugFlagDvd("dvd_noahead"));
    for (;;) {
        OSWaitEvent(&g_readJobReady);
        do {
            if (g_readJobPending.load(std::memory_order_acquire)) {
                const std::string path = g_readJob.path->string();
                // The piece it needs may have come while the game was asking.
                g_readJob.ok = ahead && !g_readJob.plain && TakeAhead(path, g_readJob.offset, g_readJob.length, *g_readJob.destination);
                if (g_readJob.ok) {
                    *g_readJob.failure = DvdReadContract::HostReadFailure::None;
                } else {
                    g_readJob.ok = ReadWiiUFileExactIo(*g_readJob.path, g_readJob.offset, g_readJob.length,
                                                       *g_readJob.destination, *g_readJob.failure);
                    if (ahead && !g_readJob.plain && g_readJob.ok) NoteRead(path, g_readJob.offset, g_readJob.length);
                }
                g_readJobPending.store(false, std::memory_order_release);
                OSSignalEvent(&g_readJobDone);
            }
        } while (g_readJobPending.load(std::memory_order_acquire) || (ahead && FetchAhead()));
    }
    return 0;
}

bool StartReadThread() {
    if (WiiUDebugFlagDvd && WiiUDebugFlagDvd("dvd_direct")) return false;
    OSInitEvent(&g_readJobReady, FALSE, OS_EVENT_MODE_AUTO);
    OSInitEvent(&g_readJobDone, FALSE, OS_EVENT_MODE_AUTO);
    if (!OSCreateThread(&g_readThread, reinterpret_cast<OSThreadEntryPointFn>(ReadThreadMain), 0, nullptr,
                        g_readThreadStack + sizeof(g_readThreadStack), sizeof(g_readThreadStack), 14,
                        OS_THREAD_ATTRIB_AFFINITY_CPU0)) return false;
    OSSetThreadName(&g_readThread, "scooby-disc");
    WiiUStopAtExit(&g_readThread);
    OSResumeThread(&g_readThread);
    DVD_WIIU_LOG("dvd-fsa: reads run on their own thread");
    return true;
}

bool ReadWiiUFileExact(const fs::path& path, uint64_t offset, uint32_t length,
                       std::vector<uint8_t>& destination,
                       DvdReadContract::HostReadFailure& failure) {
    std::lock_guard<std::mutex> lock(g_readJobMutex);
    if (WiiULevelFileRead) WiiULevelFileRead(path.c_str());
    static const bool threaded = StartReadThread();
    if (!threaded) return ReadWiiUFileExactIo(path, offset, length, destination, failure);
    if (TakeAhead(path.string(), offset, length, destination)) {
        failure = DvdReadContract::HostReadFailure::None;
        OSSignalEvent(&g_readJobReady);  // room for the next piece
        // dvd_verify.flag: is it what is on the card?
        static const bool verify = WiiUDebugFlagDvd && WiiUDebugFlagDvd("dvd_verify");
        if (verify) {
            static uint32_t same = 0, different = 0;
            std::vector<uint8_t> again;
            DvdReadContract::HostReadFailure why;
            g_readJob = {&path, offset, length, &again, &why, false, true};
            g_readJobPending.store(true, std::memory_order_release);
            OSSignalEvent(&g_readJobReady);
            OSWaitEvent(&g_readJobDone);
            ++(g_readJob.ok && again == destination ? same : different);
            if ((same + different) % 200u == 0u || again != destination)
                DVD_WIIU_LOG("dvd-verify: %u same, %u different", same, different);
        }
        return true;
    }
    g_readJob = {&path, offset, length, &destination, &failure, false, false};
    g_readJobPending.store(true, std::memory_order_release);
    OSSignalEvent(&g_readJobReady);
    OSWaitEvent(&g_readJobDone);
    return g_readJob.ok;
}

bool ReadWiiUFileExactIo(const fs::path& path, uint64_t offset, uint32_t length,
                         std::vector<uint8_t>& destination,
                         DvdReadContract::HostReadFailure& failure) {
    static const bool off = WiiUDebugFlagDvd && WiiUDebugFlagDvd("dvd_reopen");  // old path: open per read
    if (off) return ReadWiiUFileExactOpen(path, offset, length, destination, failure);
    failure = DvdReadContract::HostReadFailure::None;
    if (offset > UINT32_MAX) { failure = DvdReadContract::HostReadFailure::BadOffset; return false; }
    const FSAClientHandle client = WiiUFsaClient();
    if (static_cast<int32_t>(client) < 0) { failure = DvdReadContract::HostReadFailure::MissingFile; return false; }
    const OSTime t0 = OSGetTime();
    std::lock_guard<std::mutex> lock(g_openFilesMutex);
    const std::string pathText = path.string();
    OpenWiiUFile* slot = nullptr;
    for (auto& f : g_openFiles) if (f.file != 0 && f.path == pathText) { slot = &f; break; }
    if (!slot) {
        slot = &g_openFiles[0];
        for (auto& f : g_openFiles) {
            if (f.file == 0) { slot = &f; break; }
            if (f.lastUse < slot->lastUse) slot = &f;
        }
        if (slot->file != 0) { FSACloseFile(client, slot->file); slot->file = 0; }
        FSAFileHandle file = 0;
        if (FSAOpenFileEx(client, pathText.c_str(), "r", static_cast<FSMode>(0), FS_OPEN_FLAG_NONE, 0, &file) < 0) {
            DVD_WIIU_LOG("dvd-fsa: open FAILED path=%s", pathText.c_str());
            failure = DvdReadContract::HostReadFailure::MissingFile;
            return false;
        }
        FSAStat stat{};
        if (FSAGetStatFile(client, file, &stat) < 0) {
            FSACloseFile(client, file);
            failure = DvdReadContract::HostReadFailure::BadOffset;
            return false;
        }
        slot->path = pathText; slot->file = file; slot->size = static_cast<uint32_t>(stat.size);
        ++g_fsaOpenCount;
    }
    slot->lastUse = ++g_openFileClock;
    g_lastIoFileSize = slot->size;
    if (offset >= slot->size) { failure = DvdReadContract::HostReadFailure::BadOffset; return false; }
    if (static_cast<uint64_t>(length) > static_cast<uint64_t>(slot->size) - offset) {
        failure = DvdReadContract::HostReadFailure::ShortRead; return false;
    }
    if (length == 0) { destination.clear(); return true; }
    void* aligned = MEMAllocFromDefaultHeapEx(length, 0x40);
    if (aligned == nullptr) { failure = DvdReadContract::HostReadFailure::ShortRead; return false; }
    g_wiiuPhase[6] = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(__builtin_frame_address(0)));
    ++g_wiiuPhaseCount[0]; g_wiiuPhase[0] = 1;
    FSError read = FSASetPosFile(client, slot->file, static_cast<uint32_t>(offset));
    g_wiiuPhase[0] = 2;
    if (read >= 0) read = FSAReadFile(client, aligned, 1, length, slot->file, FSA_READ_FLAG_NONE);
    g_wiiuPhase[0] = 0;
    const bool readAll = read == static_cast<FSError>(length);
    if (readAll) {
        const auto* bytes = static_cast<const uint8_t*>(aligned);
        destination.assign(bytes, bytes + length);
    } else {
        DVD_WIIU_LOG("dvd-fsa: read FAILED result=%d expected=%u off=%u path=%s", static_cast<int>(read),
                     static_cast<unsigned>(length), static_cast<unsigned>(offset), pathText.c_str());
        FSACloseFile(client, slot->file);  // a broken handle is reopened by the next read
        slot->file = 0;
        failure = DvdReadContract::HostReadFailure::ShortRead;
    }
    MEMFreeToDefaultHeap(aligned);
    g_fsaReadTicks += static_cast<uint64_t>(OSGetTime() - t0);
    if (++g_fsaReadCount % 256u == 0u) {
        DVD_WIIU_LOG("dvd-fsa: %u reads, %u opens, avg %u us per read, %u ahead, %u served from memory", g_fsaReadCount, g_fsaOpenCount,
                     static_cast<unsigned>(OSTicksToMicroseconds(g_fsaReadTicks) / 256u), g_aheadReads, g_aheadHits);
        g_fsaReadTicks = 0;
    }
    return readAll;
}

bool ReadWiiUFileExactOpen(const fs::path& path, uint64_t offset, uint32_t length,
                       std::vector<uint8_t>& destination,
                       DvdReadContract::HostReadFailure& failure) {
    failure = DvdReadContract::HostReadFailure::None;
    if (offset > UINT32_MAX) {
        failure = DvdReadContract::HostReadFailure::BadOffset;
        return false;
    }

    const FSAClientHandle client = WiiUFsaClient();
    if (static_cast<int32_t>(client) < 0) {
        failure = DvdReadContract::HostReadFailure::MissingFile;
        return false;
    }

    const std::string pathText = path.string();
    static int stepLogs = 0;
    const bool stepLog = stepLogs++ < 6;
    if (stepLog) DVD_WIIU_LOG("dvd-fsa: step open %s", pathText.c_str());
    FSAFileHandle file = 0;
    const FSError opened = FSAOpenFileEx(client, pathText.c_str(), "r", static_cast<FSMode>(0),
                                         FS_OPEN_FLAG_NONE, 0, &file);
    if (stepLog) DVD_WIIU_LOG("dvd-fsa: step opened result=%d", static_cast<int>(opened));
    if (opened < 0) {
        DVD_WIIU_LOG("dvd-fsa: open FAILED result=%d path=%s",
                      static_cast<int>(opened), pathText.c_str());
        failure = DvdReadContract::HostReadFailure::MissingFile;
        return false;
    }

    FSAStat stat{};
    const FSError stated = FSAGetStatFile(client, file, &stat);
    if (stated < 0 || offset >= stat.size) {
        DVD_WIIU_LOG("dvd-fsa: stat/range FAILED result=%d size=%u off=%u path=%s",
                      static_cast<int>(stated), static_cast<unsigned>(stat.size),
                      static_cast<unsigned>(offset), pathText.c_str());
        FSACloseFile(client, file);
        failure = DvdReadContract::HostReadFailure::BadOffset;
        return false;
    }
    if (static_cast<uint64_t>(length) > static_cast<uint64_t>(stat.size) - offset) {
        FSACloseFile(client, file);
        failure = DvdReadContract::HostReadFailure::ShortRead;
        return false;
    }

    if (length == 0) {
        destination.clear();
        FSACloseFile(client, file);
        return true;
    }

    void* aligned = MEMAllocFromDefaultHeapEx(length, 0x40);
    if (aligned == nullptr) {
        FSACloseFile(client, file);
        failure = DvdReadContract::HostReadFailure::ShortRead;
        return false;
    }
    if (stepLog) DVD_WIIU_LOG("dvd-fsa: step setpos size=%u off=%u len=%u", static_cast<unsigned>(stat.size),
                              static_cast<unsigned>(offset), static_cast<unsigned>(length));
    const FSError positioned = FSASetPosFile(client, file, static_cast<uint32_t>(offset));
    if (stepLog) DVD_WIIU_LOG("dvd-fsa: step read (setpos=%d)", static_cast<int>(positioned));
    const FSError read = positioned < 0
        ? positioned
        : FSAReadFile(client, aligned, 1, length, file, FSA_READ_FLAG_NONE);
    if (stepLog) DVD_WIIU_LOG("dvd-fsa: step read result=%d", static_cast<int>(read));
    const bool readAll = read == static_cast<FSError>(length);
    if (readAll) {
        const auto* bytes = static_cast<const uint8_t*>(aligned);
        destination.assign(bytes, bytes + length);
    } else {
        DVD_WIIU_LOG("dvd-fsa: read FAILED result=%d expected=%u off=%u path=%s",
                      static_cast<int>(read), static_cast<unsigned>(length),
                      static_cast<unsigned>(offset), pathText.c_str());
        failure = DvdReadContract::HostReadFailure::ShortRead;
    }
    MEMFreeToDefaultHeap(aligned);
    FSACloseFile(client, file);
    return readAll;
}

bool ReadWholeWiiUFile(const fs::path& path, std::vector<uint8_t>& destination) {
    const FSAClientHandle client = WiiUFsaClient();
    if (static_cast<int32_t>(client) < 0) {
        return false;
    }
    const std::string pathText = path.string();
    FSAFileHandle file = 0;
    if (FSAOpenFileEx(client, pathText.c_str(), "r", static_cast<FSMode>(0),
                      FS_OPEN_FLAG_NONE, 0, &file) < 0) {
        return false;
    }
    FSAStat stat{};
    const FSError stated = FSAGetStatFile(client, file, &stat);
    FSACloseFile(client, file);
    if (stated < 0 || stat.size == 0) {
        return false;
    }
    DvdReadContract::HostReadFailure failure{};
    return ReadWiiUFileExact(path, 0, stat.size, destination, failure);
}
#endif

using FileBytes = std::shared_ptr<const std::vector<uint8_t>>;
std::mutex g_readCacheMutex;
std::unordered_map<fs::path::string_type, FileBytes> g_readCache;
#if defined(__WIIU__)
uint64_t g_dvdReadNanos = 0;
std::mutex g_dvdReadStatsMutex;
#else
std::atomic<uint64_t> g_dvdReadNanos{0};
#endif
std::atomic<uint32_t> g_dvdReads{0};

FileBytes CachedFile(const fs::path& path) {
    std::lock_guard lock(g_readCacheMutex);
    const auto it = g_readCache.find(path.native());
    return it != g_readCache.end() ? it->second : nullptr;
}

bool ReadHostFile(const fs::path& path, uint64_t offset, uint32_t length, std::vector<uint8_t>& destination,
                  DvdReadContract::HostReadFailure& failure) {
    static int stepLogs = 0;
    const bool stepLog = stepLogs++ < 6;
    if (stepLog) DVD_WIIU_LOG("dvd: ReadHostFile begin");
    const auto start = std::chrono::steady_clock::now();
    bool ok = false;
    const FileBytes cached = CachedFile(path);
    if (stepLog) DVD_WIIU_LOG("dvd: ReadHostFile cache checked hit=%d", cached ? 1 : 0);
    if (const FileBytes bytes = cached) {
        failure = DvdReadContract::HostReadFailure::None;
        if (offset >= bytes->size()) {
            failure = DvdReadContract::HostReadFailure::BadOffset;
        } else if (length > bytes->size() - offset) {
            failure = DvdReadContract::HostReadFailure::ShortRead;
        } else {
            destination.assign(bytes->begin() + static_cast<std::ptrdiff_t>(offset),
                               bytes->begin() + static_cast<std::ptrdiff_t>(offset + length));
            ok = true;
        }
    } else {
#if defined(__WIIU__)
        ok = ReadWiiUFileExact(path, offset, length, destination, failure);
#else
        ok = DvdReadContract::ReadExact(path, offset, length, destination, failure);
#endif
    }
    const uint64_t readNanos = static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count());
#if defined(__WIIU__)
    {
        std::lock_guard<std::mutex> lock(g_dvdReadStatsMutex);
        g_dvdReadNanos += readNanos;
    }
#else
    g_dvdReadNanos.fetch_add(readNanos, std::memory_order_relaxed);
#endif
    g_dvdReads.fetch_add(1, std::memory_order_relaxed);
    if (stepLog) DVD_WIIU_LOG("dvd: ReadHostFile done ok=%d", ok ? 1 : 0);
    return ok;
}

void StartReadCachePreload() {
#if defined(_WIN32)
    constexpr uint64_t kCacheLimitBytes = 1ull << 30;  // mods can be larger than the disc; stop at 1 GiB
    std::vector<fs::path> paths;
    for (const DVDFileEntry& entry : g_fileEntries) {
        if (!entry.isDirectory && entry.size > 0) {
            paths.push_back(entry.hostPath);
        }
    }
    std::thread([paths = std::move(paths)] {
        ::SetThreadPriority(::GetCurrentThread(), THREAD_MODE_BACKGROUND_BEGIN);
        const auto start = std::chrono::steady_clock::now();
        uint64_t total = 0;
        size_t files = 0;
        for (const fs::path& path : paths) {
            std::error_code ec;
            const uint64_t size = fs::file_size(path, ec);
            if (ec || size == 0 || total + size > kCacheLimitBytes || CachedFile(path)) {
                continue;
            }
            std::ifstream file(path, std::ios::binary);
            auto bytes = std::make_shared<std::vector<uint8_t>>(static_cast<size_t>(size));
            if (!file.read(reinterpret_cast<char*>(bytes->data()), static_cast<std::streamsize>(size))) {
                continue;
            }
            {
                std::lock_guard lock(g_readCacheMutex);
                g_readCache.emplace(path.native(), std::move(bytes));
            }
            total += size;
            ++files;
        }
        ::SetThreadPriority(::GetCurrentThread(), THREAD_MODE_BACKGROUND_END);
        RT_LOG(RT_TAG_DVD) << "read cache: " << files << " file(s), " << (total >> 20) << " MiB in "
                           << std::chrono::duration_cast<std::chrono::milliseconds>(
                                  std::chrono::steady_clock::now() - start)
                                  .count()
                           << " ms" << std::endl;
    }).detach();
#endif
}

}  // namespace

// Time spent in the game's disc reads since start, and how many (slow-frame breakdowns take deltas).
uint64_t DvdReadNanosTotal() {
#if defined(__WIIU__)
    std::lock_guard<std::mutex> lock(g_dvdReadStatsMutex);
    return g_dvdReadNanos;
#else
    return g_dvdReadNanos.load(std::memory_order_relaxed);
#endif
}
uint32_t DvdReadCount() { return g_dvdReads.load(std::memory_order_relaxed); }
static std::map<std::string, int32_t> g_pathToEntry;
// Maps each published file's disc range back to its runtime entry.
struct PublishedExtent {
    uint64_t startBytes = 0;
    uint64_t endBytes = 0;
    int32_t entryIndex = -1;
};
static std::vector<PublishedExtent> g_publishedExtents;
static bool g_dvdInitialized = false;
static std::vector<FstFileEntry> g_fstFiles;
static bool g_fstLoaded = false;
static std::unordered_set<std::string> g_loggedReadErrors;
static constexpr int32_t kDvdFatalError = -3;

extern "C" void DVDInit_8015EA1C();

// This MEM2 region is reserved at startup for the published FST.
extern "C" uint32_t g_dvdFstReservedBase;
extern "C" uint32_t g_dvdFstReservedSize;

// Byte-wise copy into guest RAM plus the DMA notification the GX caches need.
static void CopyToGuestAsDma(uint32_t dest, const uint8_t* data, size_t size) {
#if defined(__WIIU__)
    if (void* to = size != 0 ? GuestToHostPtr(dest, static_cast<uint32_t>(size)) : nullptr) {
        std::memcpy(to, data, size);
        GxNotifyGuestRamDmaWrite(dest, static_cast<uint32_t>(size));
        return;
    }
#endif
    for (size_t i = 0; i < size; ++i) {
        Memory::Write8(dest + static_cast<uint32_t>(i), data[i]);
    }
    GxNotifyGuestRamDmaWrite(dest, static_cast<uint32_t>(size));
}

// Host path strings only ever leave this module as UTF-8 display text.
static std::string HostPathText(const fs::path& path) {
    return RuntimeConfigFile::PathToUtf8(path);
}

static bool IsDvdDataRoot(const fs::path& path) {
    std::error_code ec;
    return fs::is_directory(path, ec) && !ec &&
           fs::is_directory(path / "files", ec) && !ec &&
           fs::is_regular_file(path / "sys" / "fst.bin", ec) && !ec;
}

// Single fatal idiom for this module: crash artifacts under `reason`, the same
// text in the popup, a non-zero exit code, and no second generic report from
// the atexit handler.
[[noreturn]] static void FailDvd(const char* reason, const char* category,
                                 const std::string& details) {
#if defined(__WIIU__)
    (void)reason;
    RT_LOGF(RT_TAG_DVD, "FATAL: %s: %s\\n", category, details.c_str());
    ShowRuntimeFatalPopup(category, details);
    std::abort();
#else
    RuntimeCrash::WriteCrashArtifacts(reason, details);
    SetRuntimeExitCode(EXIT_FAILURE);
    ShowRuntimeFatalPopup(category, details);
    MarkFatalErrorReported();
    std::exit(EXIT_FAILURE);
#endif
}

[[noreturn]] static void FailDvdRoot(const char* source, const fs::path& path = {}) {
    RT_LOGF(RT_TAG_DVD, "ERROR: %s", source);
#if !defined(__WIIU__)
    if (!path.empty()) {
        std::fprintf(stderr, ": %s", HostPathText(path).c_str());
    }
    std::fprintf(stderr,
                 "\n[dvd] Set [paths] dvd_root in Config.toml to your Scooby-Doo! Night of 100 Frights, "
                 "extracted with Dolphin's Extract Entire Disc.\n");
#endif
    std::string details = source ? source : "The configured DVD root could not be opened.";
    if (!path.empty()) {
        details += "\n\nPath: ";
        details += HostPathText(path);
    }
    details += "\n\nSet [paths] dvd_root in Config.toml to your Scooby-Doo! Night of 100 Frights "
               "(R8PE01 revision 0), extracted with Dolphin's Extract Entire Disc.";
    FailDvd("dvd_root", "DVD data is unavailable", details);
}

static const fs::path& GetDvdRoot() {
#if defined(__WIIU__)
    // Cafe startup must not enter the desktop runtime-config/filesystem path.
    // The WUHB owns this app-local SD layout; user disc data remains external.
    if (g_dvdRoot.empty()) {
        g_dvdRoot = WiiUInstalled() ? kWiiUDvdRootInstalled : kWiiUDvdRoot;
    }
    return g_dvdRoot;
#else
    std::call_once(g_dvdRootOnce, []() {
        const fs::path path = RuntimeConfigFile::ResolvedDvdRoot();
        if (path.empty()) {
            FailDvdRoot("No DVD root is configured");
        }
        if (!IsDvdDataRoot(path)) {
            FailDvdRoot("Configured DVD root is not an extracted DATA directory", path);
        }
        g_dvdRoot = path;
    });

    return g_dvdRoot;
#endif
}

static std::string NormalizePath(const std::string& path);
static fs::path ResolveDvdMappedHostPath(const std::string& dvdPath, const fs::path& fallbackHostPath);

[[maybe_unused]] static void InvokeDvdCallback(uint32_t callbackPtr, int32_t result, uint32_t fileInfoPtr) {
    if (callbackPtr == 0) {
        return;
    }
    if (!TranslatedFunctionRegistry::FindByAddressPtr(callbackPtr)) {
        return;
    }
    auto& cpu = GetPersistentCpuContext();
    cpu.gpr[3] = static_cast<uint32_t>(result);
    cpu.gpr[4] = fileInfoPtr;
    InvokeIndirectCpu(callbackPtr, &cpu);
}

// DVD*Async completions are queued and run from the scheduler's callback drain, as the DI interrupt
// does on hardware. Calling them inside DVDReadAsync re-entered SPM's chunked loaders (fontmgrInit ->
// DVDMgrRead: the callback issues the next chunk before the caller has advanced its offset) without end.
struct PendingDvdCallback { uint32_t callbackPtr; int32_t result; uint32_t commandBlock; };
static std::mutex g_pendingDvdCallbackMutex;
static std::deque<PendingDvdCallback> g_pendingDvdCallbacks;
static void QueueDvdCallback(uint32_t callbackPtr, int32_t result, uint32_t commandBlock) {
    static const bool trace = std::getenv("SCOOBY_TRACE_IO") != nullptr;  // diagnostic: async completions
    if (trace) {
        static int n = 0;
        if (n++ < 400) RT_LOGF(RT_TAG_DVD, "[io] queue cb 0x%08X (r3=0x%08X r4=0x%08X)\n", callbackPtr,
                               static_cast<uint32_t>(result), commandBlock);
    }
    {
        static int n = 0;
        WIIU_DIAG_INC(1);
        if (n++ < 64) DVD_WIIU_LOG("dvd: queue cb %08X result=%d block=%08X",
                                   callbackPtr, static_cast<int>(result), commandBlock);
    }
    if (callbackPtr == 0) return;
    std::lock_guard<std::mutex> lock(g_pendingDvdCallbackMutex);
    g_pendingDvdCallbacks.push_back({callbackPtr, result, commandBlock});
}
// Two-argument guest callback (r3, r4) on the same drain, for other async HLE (memory card: cb(chan, result)).
void QueueGuestCallback(uint32_t callbackPtr, uint32_t r3, uint32_t r4) {
    QueueDvdCallback(callbackPtr, static_cast<int32_t>(r3), r4);
}
// True while a completion (DVD, ARQ, memory card) is queued for delivery.
extern "C" bool DvdHasPendingCallbacks() {
    std::lock_guard<std::mutex> lock(g_pendingDvdCallbackMutex);
    return !g_pendingDvdCallbacks.empty();
}
extern "C" int32_t OS__DisableInterrupts_801a65ac();
extern "C" int32_t OS__RestoreInterrupts_801a65d4(int32_t level);
bool DvdProcessPendingCallbacks(CpuContext* cpu) {
#if defined(__WIIU__)
    static int depth = 0;  // Guest HLE callbacks are serialized by the Wii U scheduler.
#else
    static thread_local int depth = 0;
#endif
    if (depth != 0) return false;   // a callback that queues another read drains on the outer loop
    ++depth;
    bool any = false;
    for (;;) {
        PendingDvdCallback cb{};
        {
            std::lock_guard<std::mutex> lock(g_pendingDvdCallbackMutex);
            if (g_pendingDvdCallbacks.empty()) break;
            cb = g_pendingDvdCallbacks.front();
            g_pendingDvdCallbacks.pop_front();
        }
        any = true;
        {
            static int n = 0;
            WIIU_DIAG_INC(2);
            if (n++ < 64) DVD_WIIU_LOG("dvd: drain cb %08X result=%d registered=%d", cb.callbackPtr,
                                       static_cast<int>(cb.result),
                                       TranslatedFunctionRegistry::FindByAddressPtr(cb.callbackPtr) ? 1 : 0);
        }
        if (!TranslatedFunctionRegistry::FindByAddressPtr(cb.callbackPtr)) continue;
        CpuContext callbackCpu = cpu ? *cpu : GetPersistentCpuContext();
        callbackCpu.gpr[3] = static_cast<uint32_t>(cb.result);
        callbackCpu.gpr[4] = cb.commandBlock;
        CpuContextScope scope(&callbackCpu);
        // Completions are interrupts (DI, PE, CP, EXI): their handlers run with interrupts disabled,
        // so nothing else is delivered inside them. Pending work runs when they return.
        const int32_t irqLevel = OS__DisableInterrupts_801a65ac();
        InvokeIndirectCpu(cb.callbackPtr, &callbackCpu);
        OS__RestoreInterrupts_801a65d4(irqLevel);
    }
    --depth;
    return any;
}

// Same shape as InvokeDvdCallback minus the command block: the DVDLow callbacks
// take only a result, so r4 is deliberately left untouched here.
static void InvokeDvdLowCallback(uint32_t callbackPtr, int32_t result) {
    if (callbackPtr == 0) {
        return;
    }
    if (!TranslatedFunctionRegistry::FindByAddressPtr(callbackPtr)) {
        return;
    }
    auto& cpu = GetPersistentCpuContext();
    cpu.gpr[3] = static_cast<uint32_t>(result);
    InvokeIndirectCpu(callbackPtr, &cpu);
}

static void ReportDvdReadError(const std::string& hostPath,
                               int64_t offset,
                               uint32_t length,
                               const char* reason) {
    const std::string key = hostPath + "\n" + std::to_string(offset);
    if (!g_loggedReadErrors.insert(key).second) {
        return;
    }

    RT_LOGF(RT_TAG_DVD,
                 "ERROR: DVD read failed: host=\"%s\" offset=%lld (0x%llx) "
                 "length=%u: %s\n",
                 hostPath.c_str(),
                 static_cast<long long>(offset),
                 static_cast<unsigned long long>(offset),
                 length,
                 reason ? reason : "unknown read error");
}

static int32_t DvdReadFatal(uint32_t fileInfoPtr,
                            const std::string& hostPath,
                            int64_t offset,
                            uint32_t length,
                            const char* reason) {
    ReportDvdReadError(hostPath, offset, length, reason);
    uint32_t start = 0, size = 0;
    Memory::TryRead32(fileInfoPtr + 0x30u, start);
    Memory::TryRead32(fileInfoPtr + 0x34u, size);
    RT_LOGF(RT_TAG_DVD, "[dvd] failed read: fileInfo 0x%08X start 0x%08X len 0x%08X, active guest 0x%08X\n", fileInfoPtr,
            start, size, RecompMod::CurrentTranslatedExecutionAddress());
    for (const auto& e : g_publishedExtents) {
        if (e.endBytes + 0x100000 > start && e.startBytes < uint64_t(start) + 0x100000)
            RT_LOGF(RT_TAG_DVD, "[dvd]   nearby extent 0x%llX..0x%llX entry %d (of %zu)\n", (unsigned long long)e.startBytes,
                    (unsigned long long)e.endBytes, e.entryIndex, g_publishedExtents.size());
    }
    try {
        Memory::Write32(fileInfoPtr + DVD_CB_OFFSET_STATE,
                        static_cast<uint32_t>(DVD_STATE_FATAL_ERROR));
        Memory::Write32(fileInfoPtr + DVD_CB_OFFSET_TRANSFERRED, 0);
    } catch (const Memory::AccessViolation&) {
    }
    return kDvdFatalError;
}

static void LoadFstIndex() {
    if (g_fstLoaded) {
        return;
    }
    g_fstLoaded = true;

    const fs::path fstPath = GetDvdRoot() / "sys" / "fst.bin";
#if defined(__WIIU__)
    std::vector<uint8_t> data;
    if (!ReadWholeWiiUFile(fstPath, data) || data.size() < 12) {
        DVD_WIIU_LOG("dvd-init: Cafe FSA fst.bin read FAILED");
        return;
    }
    DVD_WIIU_LOG("dvd-init: Cafe FSA fst.bin bytes=%u",
                  static_cast<unsigned>(data.size()));
#else
    std::ifstream fstFile(fstPath, std::ios::binary);
    if (!fstFile.is_open()) {
        return;
    }

    fstFile.seekg(0, std::ios::end);
    const std::streamsize size = fstFile.tellg();
    fstFile.seekg(0, std::ios::beg);
    if (size < 12) {
        return;
    }

    std::vector<uint8_t> data(static_cast<size_t>(size));
    fstFile.read(reinterpret_cast<char*>(data.data()), size);
    if (!fstFile) {
        return;
    }
#endif

    const uint32_t entryCount = BigEndian::Read32(&data[8]);
    if (entryCount == 0 || entryCount > 0x10000) {
        return;
    }

    const size_t entriesSize = static_cast<size_t>(entryCount) * 12;
    if (entriesSize >= data.size()) {
        return;
    }

    const size_t stringBase = entriesSize;

    struct DirFrame {
        uint32_t endIndex;
        std::string path;
    };

    std::vector<DirFrame> stack;
    stack.push_back({entryCount, std::string()});

    g_fstFiles.clear();
    g_fstFiles.reserve(entryCount / 2);

    for (uint32_t i = 1; i < entryCount; ++i) {
        while (!stack.empty() && i >= stack.back().endIndex) {
            stack.pop_back();
        }
        if (stack.empty()) {
            break;
        }

        const size_t entryOff = static_cast<size_t>(i) * 12;
        const uint32_t nameWord = BigEndian::Read32(&data[entryOff]);
        const uint8_t type = static_cast<uint8_t>(nameWord >> 24);
        const uint32_t nameOffset = nameWord & 0x00FFFFFFu;
        if (stringBase + nameOffset >= data.size()) {
            break;
        }

        const char* namePtr = reinterpret_cast<const char*>(&data[stringBase + nameOffset]);
        std::string name(namePtr);

        if (type != 0) {
            const uint32_t nextIndex = BigEndian::Read32(&data[entryOff + 8]);
            std::string dirPath = stack.back().path;
            if (!dirPath.empty()) {
                dirPath += "/";
            }
            dirPath += name;
            stack.push_back({nextIndex, dirPath});
            continue;
        }

        const uint32_t fileOffset = BigEndian::Read32(&data[entryOff + 4]);
        const uint32_t fileSize = BigEndian::Read32(&data[entryOff + 8]);

        std::string relPath = stack.back().path;
        if (!relPath.empty()) {
            relPath += "/";
        }
        relPath += name;

        const uint64_t startBytes64 = fileOffset;  // GameCube fst.bin: byte offsets (Wii: offset >> 2)
        if (startBytes64 > 0xFFFFFFFFu) {
            continue;
        }
        const uint32_t startBytes = static_cast<uint32_t>(startBytes64);
        const uint32_t endBytes = startBytes + fileSize;

        FstFileEntry entry;
        entry.start = startBytes;
        entry.end = endBytes;
        entry.size = fileSize;
        entry.dvdPath = "/" + relPath;
        const fs::path baseHostPath = GetDvdRoot() / "files" / fs::path(relPath);
        entry.hostPath = ResolveDvdMappedHostPath(entry.dvdPath, baseHostPath);
        g_fstFiles.push_back(std::move(entry));
    }

    std::sort(g_fstFiles.begin(), g_fstFiles.end(),
              [](const FstFileEntry& a, const FstFileEntry& b) { return a.start < b.start; });

}

static const PublishedExtent* FindPublishedExtentForByteOffset(uint64_t offset) {
    if (g_publishedExtents.empty()) {
        return nullptr;
    }

    auto it = std::upper_bound(
        g_publishedExtents.begin(), g_publishedExtents.end(), offset,
        [](uint64_t value, const PublishedExtent& extent) { return value < extent.startBytes; });
    if (it == g_publishedExtents.begin()) {
        return nullptr;
    }
    --it;
    if (offset >= it->startBytes && offset < it->endBytes) {
        return &(*it);
    }
    return nullptr;
}

struct AbsReadResult {
    const DVDFileEntry* entry = nullptr;
    uint32_t fileOffset = 0;
    uint32_t readLength = 0;
};

static bool ResolveAbsRead(uint32_t offset, uint32_t length, AbsReadResult& out) {
    // The extent table is available after DVDInit publishes the FST.
    DVDInit_8015EA1C();
    const PublishedExtent* extent = FindPublishedExtentForByteOffset(offset);
    uint64_t effectiveOffset = offset;

    if (!extent) {
        // Accept both byte offsets and the FST's four-byte word offsets.
        const uint64_t scaledOffset = static_cast<uint64_t>(offset) * 4ull;
        extent = FindPublishedExtentForByteOffset(scaledOffset);
        if (extent) {
            effectiveOffset = scaledOffset;
        }
    }

    if (!extent) {
        return false;
    }

    const DVDFileEntry& entry = g_fileEntries[extent->entryIndex];
    const uint32_t fileOffset = static_cast<uint32_t>(effectiveOffset - extent->startBytes);
    uint32_t readLength = length;
    if (readLength == 0 || fileOffset + readLength > entry.size) {
        readLength = entry.size - fileOffset;
    }

    out.entry = &entry;
    out.fileOffset = fileOffset;
    out.readLength = readLength;
    return true;
}

// Helper: Normalize paths (Windows backslash -> forward slash, lowercase for lookup)
static std::string NormalizePath(const std::string& path) {
    return DvdFstContract::NormalizeLookupPath(path);
}

static void RegisterFileEntry(std::string dvdPath, const fs::path& hostPath, uint32_t size) {
    dvdPath = DvdFstContract::CanonicalizePath(dvdPath);

    DVDFileEntry fileEntry;
    fileEntry.hostPath = hostPath;
    fileEntry.dvdPath = dvdPath;
    fileEntry.size = size;

    const int32_t entryNum = static_cast<int32_t>(g_fileEntries.size());
    g_fileEntries.push_back(std::move(fileEntry));
    g_pathToEntry[NormalizePath(dvdPath)] = entryNum;
}

// True when a disc path already has an entry (vanilla disc or an earlier
// overlay registration). Uses the same canonicalization as RegisterFileEntry.
static bool DvdEntryExists(const std::string& dvdPath) {
    return g_pathToEntry.find(NormalizePath(DvdFstContract::CanonicalizePath(dvdPath))) !=
           g_pathToEntry.end();
}

// Walk `root` and hand every entry to `visit`. Uses the error_code iterator forms so an
// unreadable entry doesn't abort the rest of the overlay. `announceErrors` keeps the
// disc-index scan noisy and the by-name mapping quiet, matching each caller's old behavior.
template <typename Visit>
static void WalkDirectory(const fs::path& root, bool recursive, bool announceErrors, Visit&& visit) {
    std::error_code ec;

    if (!recursive) {
        for (const auto& entry : fs::directory_iterator(
                 root, fs::directory_options::skip_permission_denied, ec)) {
            if (ec) {
                break;
            }
            visit(entry);
        }
        return;
    }

    fs::recursive_directory_iterator it(root, fs::directory_options::skip_permission_denied, ec);
    if (ec) {
        if (announceErrors) {
            RT_LOG(RT_TAG_DVD) << "WARNING: cannot enumerate " << HostPathText(root) << ": "
                      << ec.message() << std::endl;
        }
        return;
    }

    const fs::recursive_directory_iterator end;
    while (it != end) {
        const fs::directory_entry entry = *it;

        it.increment(ec);
        if (ec) {
            if (announceErrors) {
                RT_LOG(RT_TAG_DVD) << "WARNING: stopped enumerating " << HostPathText(root) << ": "
                          << ec.message() << std::endl;
                return;
            }
            visit(entry);
            return;
        }

        visit(entry);
    }
}

// Helper: Scan directory and build file index.
// addNewFiles=false is Riivolution's create="false": only files already on
// the disc may be replaced, nothing new is added.
static void ScanDirectory(const fs::path& root, const std::string& virtualPrefix,
                          bool recursive = true, bool addNewFiles = true) {
    std::error_code ec;
    if (!fs::exists(root, ec)) {
        return;
    }

    const auto registerEntry = [&](const fs::directory_entry& entry) {
        std::error_code entryEc;
        if (!entry.is_regular_file(entryEc) || entryEc) {
            return;
        }

        const std::uintmax_t size = fs::file_size(entry.path(), entryEc);
        if (entryEc) {
            RT_LOG(RT_TAG_DVD) << "WARNING: skipping " << HostPathText(entry.path()) << ": "
                      << entryEc.message() << std::endl;
            return;
        }

        const fs::path relative = fs::relative(entry.path(), root, entryEc);
        if (entryEc) {
            return;
        }

        std::string prefix = virtualPrefix.empty() ? "/" : virtualPrefix;
        if (prefix.back() != '/' && prefix.back() != '\\') {
            prefix += "/";
        }
        std::string dvdPath = prefix + HostPathText(relative);
        if (!addNewFiles && !DvdEntryExists(dvdPath)) {
            return;
        }
        RegisterFileEntry(std::move(dvdPath), entry.path(), static_cast<uint32_t>(size));
    };

    WalkDirectory(root, recursive, /*announceErrors=*/true, registerEntry);
}

// Riivolution <folder> without a disc path: replace disc files that share a
// filename with a file in the external folder (Dolphin's
// FindFilenameNodeInFST behavior, applied across the whole index).
static void ApplyFolderByNameMapping(const RuntimeRiivolution::Mapping& mapping) {
    // Snapshot the current index: matches by filename may only target entries
    // that exist before this mapping, and RegisterFileEntry appends.
    std::map<std::string, std::vector<std::string>> discPathsByName;
    const size_t entryCount = g_fileEntries.size();
    for (size_t i = 0; i < entryCount; ++i) {
        const std::string& dvdPath = g_fileEntries[i].dvdPath;
        const size_t lastSlash = dvdPath.rfind('/');
        std::string name = lastSlash == std::string::npos ? dvdPath : dvdPath.substr(lastSlash + 1);
        RuntimeHle::LowerInPlace(name);
        if (!name.empty()) {
            discPathsByName[name].push_back(dvdPath);
        }
    }

    uint32_t replaced = 0;
    const auto applyEntry = [&](const fs::directory_entry& entry) {
        std::error_code entryEc;
        if (!entry.is_regular_file(entryEc) || entryEc) {
            return;
        }
        std::string name = HostPathText(entry.path().filename());
        RuntimeHle::LowerInPlace(name);
        const auto matches = discPathsByName.find(name);
        if (matches == discPathsByName.end()) {
            return;
        }
        const std::uintmax_t size = fs::file_size(entry.path(), entryEc);
        if (entryEc) {
            return;
        }
        for (const std::string& dvdPath : matches->second) {
            RegisterFileEntry(dvdPath, entry.path(), static_cast<uint32_t>(size));
            ++replaced;
        }
    };

    WalkDirectory(mapping.hostPath, mapping.recursive, /*announceErrors=*/false, applyEntry);

    RT_LOG(RT_TAG_DVD) << HostPathText(mapping.hostPath) << ": replaced " << replaced
              << " disc file(s) by filename" << std::endl;
}

static void ScanOverlayRoot(const RuntimeRiivolution::Overlay& overlay) {
    if (!overlay.patches) {
        // Fallback for mod roots that mirror the disc filesystem directly (not a
        // Riivolution pack, which wouldn't map anything useful this way).
        RT_LOG(RT_TAG_DVD) << HostPathText(overlay.root)
                  << ": no Riivolution XML found, treating the root as a disc-shaped overlay"
                  << std::endl;
        ScanDirectory(overlay.root, "/");
        return;
    }

    for (const auto& mapping : overlay.patches->mappings) {
        switch (mapping.kind) {
        case RuntimeRiivolution::Mapping::Kind::File: {
            if (!mapping.create && !DvdEntryExists(mapping.discPath)) {
                break;
            }
            std::error_code ec;
            const std::uintmax_t size = fs::file_size(mapping.hostPath, ec);
            if (!ec) {
                RegisterFileEntry(mapping.discPath, mapping.hostPath, static_cast<uint32_t>(size));
            }
            break;
        }
        case RuntimeRiivolution::Mapping::Kind::Folder:
            ScanDirectory(mapping.hostPath, mapping.discPath, mapping.recursive, mapping.create);
            break;
        case RuntimeRiivolution::Mapping::Kind::FolderByName:
            ApplyFolderByNameMapping(mapping);
            break;
        }
    }
}

static fs::path ResolveDvdMappedHostPath(const std::string& dvdPath, const fs::path& fallbackHostPath) {
    const std::string normalized = NormalizePath(dvdPath);
    const auto it = g_pathToEntry.find(normalized);
    if (it != g_pathToEntry.end() && it->second >= 0 &&
        it->second < static_cast<int32_t>(g_fileEntries.size())) {
        return g_fileEntries[it->second].hostPath;
    }

#if !defined(__WIIU__)
    for (const auto& overlay : RuntimeRiivolution::Overlays()) {
        const fs::path candidate = overlay.root / fs::path(normalized.substr(1));
        std::error_code ec;
        if (fs::is_regular_file(candidate, ec)) {
            return candidate;
        }
    }
#endif

    return fallbackHostPath;
}

[[noreturn]] static void FailRuntimeFst(const std::string& reason) {
    RT_LOGF(RT_TAG_DVD, "ERROR: cannot publish the runtime FST: %s\n", reason.c_str());
    FailDvd("dvd_fst", "DVD file table is unavailable", reason);
}

static void BuildAndPublishRuntimeFst() {
    // Preserve real disc offsets where a runtime entry replaces a file from the
    // extracted image. Created Riivolution paths have no physical disc extent;
    // they are opened by their shared FST/SDK entry number instead.
    for (const FstFileEntry& fstFile : g_fstFiles) {
        const auto mapped = g_pathToEntry.find(NormalizePath(fstFile.dvdPath));
        if (mapped == g_pathToEntry.end() || mapped->second < 0 ||
            mapped->second >= static_cast<int32_t>(g_fileEntries.size())) {
            continue;
        }
        g_fileEntries[mapped->second].discOffsetWords = fstFile.start / 4u;
    }

    // Give runtime-added files unique synthetic disc ranges so reads can find them.
    uint64_t nextFreeBytes = 0;
    for (const FstFileEntry& fstFile : g_fstFiles) {
        nextFreeBytes = std::max(nextFreeBytes, static_cast<uint64_t>(fstFile.end));
    }
    for (const DVDFileEntry& entry : g_fileEntries) {
        if (entry.discOffsetWords != 0) {
            nextFreeBytes = std::max(
                nextFreeBytes, static_cast<uint64_t>(entry.discOffsetWords) * UINT64_C(4) +
                                   static_cast<uint64_t>(entry.size));
        }
    }
    for (DVDFileEntry& entry : g_fileEntries) {
        if (entry.isDirectory || entry.discOffsetWords != 0) {
            continue;
        }
        nextFreeBytes = (nextFreeBytes + 31ull) & ~31ull;
        if (nextFreeBytes / 4ull > 0xFFFFFFFFull) {
            FailRuntimeFst("synthetic disc extents exceed the 32-bit FST word offset range");
        }
        entry.discOffsetWords = static_cast<uint32_t>(nextFreeBytes / 4ull);
        nextFreeBytes += std::max<uint32_t>(entry.size, 4u);
    }

    std::vector<DvdFstContract::RegisteredFile> registrations;
    registrations.reserve(g_fileEntries.size());
    for (const DVDFileEntry& entry : g_fileEntries) {
        registrations.push_back({entry.hostPath, entry.dvdPath, entry.size, entry.discOffsetWords});
    }

    DvdFstContract::Image image;
    try {
        image = DvdFstContract::BuildImage(registrations);
    } catch (const std::exception& error) {
        FailRuntimeFst(error.what());
    }

    std::vector<DVDFileEntry> indexedEntries;
    indexedEntries.reserve(image.entries.size());
    for (const DvdFstContract::IndexedEntry& entry : image.entries) {
        indexedEntries.push_back({entry.hostPath, entry.dvdPath, entry.size,
                                  entry.discOffsetWords, entry.isDirectory});
    }
    g_fileEntries = std::move(indexedEntries);
    g_pathToEntry = std::move(image.pathToEntry);

    g_publishedExtents.clear();
    g_publishedExtents.reserve(g_fileEntries.size());
    for (size_t i = 0; i < g_fileEntries.size(); ++i) {
        const DVDFileEntry& entry = g_fileEntries[i];
        if (entry.isDirectory || entry.discOffsetWords == 0) {
            continue;
        }
        const uint64_t startBytes = static_cast<uint64_t>(entry.discOffsetWords) * 4ull;
        // Give empty files a one-byte range so their handles still resolve.
        const uint64_t endBytes = startBytes + std::max<uint32_t>(entry.size, 1u);
        g_publishedExtents.push_back({startBytes, endBytes, static_cast<int32_t>(i)});
    }
    std::sort(g_publishedExtents.begin(), g_publishedExtents.end(),
              [](const PublishedExtent& a, const PublishedExtent& b) {
                  return a.startBytes < b.startBytes;
              });

    // Use the FST memory reserved before guest code can allocate over it.
    if (g_dvdFstReservedBase == 0 || image.bytes.size() > g_dvdFstReservedSize ||
        !Memory::Contains(g_dvdFstReservedBase, g_dvdFstReservedSize)) {
        std::ostringstream reason;
        reason << "The " << image.bytes.size() << "-byte runtime FST does not fit the "
               << g_dvdFstReservedSize << "-byte guest reservation at 0x" << std::hex
               << g_dvdFstReservedBase << ".";
        FailRuntimeFst(reason.str());
    }

    const uint32_t fstAddress = g_dvdFstReservedBase;
    for (size_t i = 0; i < image.bytes.size(); ++i) {
        Memory::Write8(fstAddress + static_cast<uint32_t>(i), image.bytes[i]);
    }

    Memory::Write32(0x80000038u, fstAddress);
    Memory::Write32(0x8000003Cu, static_cast<uint32_t>(image.bytes.size()));

    RT_LOG(RT_TAG_DVD) << "published " << image.entries.size() << " FST entries ("
              << image.bytes.size() << " bytes) at 0x" << std::hex << fstAddress
              << " inside the boot-time MEM2 reservation" << std::dec << std::endl;

    if (const char* dumpPath = std::getenv("MKW_DUMP_FST")) {
        std::ofstream dump(dumpPath, std::ios::binary);
        dump.write(reinterpret_cast<const char*>(image.bytes.data()),
                   static_cast<std::streamsize>(image.bytes.size()));
        RT_LOG(RT_TAG_DVD) << "dumped published FST to " << dumpPath << std::endl;
    }
}

extern "C" const char* DVDResolveHostPathForTest(const char* dvdPath)
{
    static std::string resolved;
    resolved.clear();

    if (!dvdPath || dvdPath[0] == '\0') {
        return nullptr;
    }

    DVDInit_8015EA1C();
    const std::string normalized = NormalizePath(dvdPath);
    const auto it = g_pathToEntry.find(normalized);
    if (it == g_pathToEntry.end() ||
        it->second < 0 ||
        it->second >= static_cast<int32_t>(g_fileEntries.size()) ||
        g_fileEntries[it->second].isDirectory) {
        return nullptr;
    }

    resolved = HostPathText(g_fileEntries[it->second].hostPath);
    return resolved.c_str();
}

// ============================================================================
// High-Level DVD API
// ============================================================================

static void InitDvdWaitingQueues()
{
    // NO100F __DVDClearWaitingQueue only initializes four intrusive list heads
    // at this fixed SDK global. Do it natively: calling back through the
    // indirect translated dispatcher while DVDInit itself is already running
    // as a native ABI thunk can unwind through that thunk on Cafe.
    constexpr uint32_t kWaitingQueueBase = 0x8026E098u;
    for (uint32_t i = 0; i < 4; ++i) {
        const uint32_t head = kWaitingQueueBase + i * 8u;
        Memory::Write32(head, head);
        Memory::Write32(head + 4u, head);
    }
}

static void CompleteDvdCancelState()
{
    InitDvdWaitingQueues();

    // These are the SDK DVD globals used by DVDCancelAll/__DVDPrepareReset.
    // The actual drive work is HLE'd, so complete pending cancel/reset waits.
    // NO100F: Canceling/ResumeFromHere/PausingFlag/Prepared/executing were Unmasked addresses (inside NO100F's
    // .sdata2) and are not written. They start zeroed in .sbss; shortcut: map them if DVDCancelAll/reset is used.
}

// 0x801CAD30 -> DVDInit
extern "C" void DVDInit_8015EA1C()
{
    if (g_dvdInitialized) return;
    // The scan below builds g_fileEntries incrementally, so a re-entrant call
    // must not start a second scan on top of a half-built index and duplicate
    // every entry.
    static bool initializing = false;
    if (initializing) return;
    initializing = true;

    DVD_WIIU_LOG("dvd-init: begin");
    // 1. Initialize Global Flags (Emulate OS state)
    // These addresses are standard OS globals for DVD context
    // (dvdContextsInited / DVDLowInitCalled / freeDvdContext are Wii DVD-over-IOS globals; not in this SDK.)
    Memory::Write32(0x802714BCu, 1);  // DVDInitialized (NO100F r13-0x6DC4, DVDInit)
    CompleteDvdCancelState();
    DVD_WIIU_LOG("dvd-init: queues ready");

    // 2. (dvdContexts[4] are Wii DVD-over-IOS state; not in this SDK.)

    // 3. Set Low Memory Globals (The "Magic" Identification)
    // This tells the game "Yes, I am Mario Kart Wii"
    uint32_t diskHeader = 0x80000000;
    Memory::Write32(diskHeader + 0x00, CurrentDiscGameCode());
    Memory::Write16(diskHeader + 0x04, 0x3738);     // '78' (THQ)
    Memory::Write8(diskHeader + 0x06, 0x00);        // disc 0 (boot.bin)
    // 4. Scan Files
    const fs::path& rootPath = GetDvdRoot();
    DVD_WIIU_LOG("dvd-init: root ready");

#if defined(__WIIU__)
    // The extracted GameCube FST is authoritative and already lists every
    // disc file. Avoid a recursive std::filesystem walk of the SD card during
    // early Cafe startup; devkitPro can surface iterator failures as C++
    // exceptions even when individual metadata calls use error_code.
    LoadFstIndex();
    for (const FstFileEntry& entry : g_fstFiles) {
        RegisterFileEntry(entry.dvdPath, entry.hostPath, entry.size);
    }
    DVD_WIIU_LOG("dvd-init: FST indexed files=%u",
                  static_cast<unsigned>(g_fileEntries.size()));
#else
    // Map "<dvd_root>/files" -> "/"
    ScanDirectory(rootPath / "files", "/");

    // Map "<dvd_root>/sys" -> "/sys/" (e.g. main.dol, bi2.bin)
    ScanDirectory(rootPath / "sys", "/sys/");
#endif

#if !defined(__WIIU__)
    const auto& overlays = RuntimeRiivolution::Overlays();
#else
    const std::vector<RuntimeRiivolution::Overlay> overlays;
#endif
    if (overlays.empty() && RuntimeProduct::IsRetroRewind()) {
        RT_LOG(RT_TAG_DVD) << "WARNING: no Retro Rewind overlay root was found. "
                     "File replacements (menu archives, karts, drivers, courses) will not apply "
                     "and the game will look and play like the unmodded disc. Set "
                     "[paths] retro_rewind_root in Config.toml "
                     "with the RetroRewind6 folder."
                  << std::endl;
    }
    // RegisterFileEntry lets the last registration win, so apply the roots in
    // reverse discovery order: the explicitly configured root outranks the mod
    // manifest.
    const size_t vanillaEntryCount = g_fileEntries.size();
    for (auto overlay = overlays.rbegin(); overlay != overlays.rend(); ++overlay) {
        ScanOverlayRoot(*overlay);
    }
    RT_LOG(RT_TAG_DVD) << "disc index: " << vanillaEntryCount << " disc file(s), "
              << (g_fileEntries.size() - vanillaEntryCount) << " overlay registration(s) from "
              << overlays.size() << " root(s)" << std::endl;

    StartReadCachePreload();

    // Load FST mapping so real files keep their physical disc extents.
    LoadFstIndex();
    DVD_WIIU_LOG("dvd-init: publishing runtime FST");
    BuildAndPublishRuntimeFst();

    // Initialize the translated DVD filesystem so it can use the published FST.
    constexpr uint32_t kDvdFsInitAddress = 0x8010EB88;  // NO100F __DVDFSInit
    if (TranslatedFunctionRegistry::FindByAddressPtr(kDvdFsInitAddress)) {
        InvokeIndirectCpu(kDvdFsInitAddress, &GetPersistentCpuContext());
    }
    DVD_WIIU_LOG("dvd-init: complete");

    g_dvdInitialized = true;
    initializing = false;
}
PPC_NATIVE_OVERRIDE_VOID(8010F52C, DVDInit_8015EA1C, (), ());

// FST-only DVD functions run translated so mods can override them safely.

// 0x801CAB20 -> DVDReadPrio
extern "C" int32_t DVDReadPrio_8015E834(uint32_t fileInfoPtr, uint32_t bufferPtr, int32_t length, int32_t offset, int32_t prio)
{
    (void)prio;

    uint32_t startWords = 0;
    try {
        startWords = Memory::Read32(fileInfoPtr + DVD_FILEINFO_OFFSET_ADDR);
    } catch (const Memory::AccessViolation&) {
        return DvdReadFatal(fileInfoPtr, "<invalid DVD file info>", offset,
                            length > 0 ? static_cast<uint32_t>(length) : 0,
                            "DVD file info is outside guest memory");
    }

    // Treat startAddr as an FST offset, including offsets inside a file. GameCube: bytes (Wii: words).
    const uint64_t startBytes = startWords;
    const PublishedExtent* extent = FindPublishedExtentForByteOffset(startBytes);
    if (!extent) {
        return DvdReadFatal(fileInfoPtr, "<unresolved DVD file handle>", offset,
                            length > 0 ? static_cast<uint32_t>(length) : 0,
                            "DVD file info does not reference a published FST extent");
    }

    const DVDFileEntry& entry = g_fileEntries[extent->entryIndex];
    {  // SPM bring-up: which disc files the game reads (first chunk of each)
        static int n = 0;
        if (offset == 0 && n++ < 400) RT_LOGF(RT_TAG_RUNTIME, "[dvdread] %s len %d\n", HostPathText(entry.hostPath).c_str(), length);
        static int w = 0;
        WIIU_DIAG_INC(0);
        if (w++ < 64) DVD_WIIU_LOG("dvd: read %s off=%d len=%d", HostPathText(entry.hostPath).c_str(),
                                   static_cast<int>(offset), static_cast<int>(length));
        static const bool traceAll = std::getenv("NO100F_TRACE_DVD") != nullptr;  // diagnostic: every read
        static int m = 0;
        if (traceAll && HostPathText(entry.hostPath).find("fmv") != std::string::npos && m++ < 300)
            RT_LOGF(RT_TAG_DVD, "[dvdread] %s off 0x%X len 0x%X (file 0x%X)\n", HostPathText(entry.hostPath).c_str(),
                    offset, length, entry.size);
    }

    if (offset < 0 || length < 0) {
        return DvdReadFatal(fileInfoPtr, HostPathText(entry.hostPath), offset,
                            length > 0 ? static_cast<uint32_t>(length) : 0,
                            "negative DVD read offset or length");
    }

    const uint64_t extentBias = startBytes - extent->startBytes;
    const uint64_t requestedOffset = extentBias + static_cast<uint32_t>(offset);
    uint32_t uLength = (uint32_t)length;

    // A zero-length read (Scooby's IO manager issues one at end of file) transfers nothing and succeeds.
    if (uLength == 0 && requestedOffset <= entry.size) {
        Memory::Write32(fileInfoPtr + DVD_CB_OFFSET_TRANSFERRED, 0);
        Memory::Write32(fileInfoPtr + DVD_CB_OFFSET_STATE, DVD_STATE_END);
        CompleteDvdCancelState();
        return 0;
    }

    // A read past the end of the file (NO100F reads sd2.ini in 32-byte rounded chunks) gets the bytes that
    // exist and zeros after them, with the full length transferred, as a disc read past a file would.
    const uint32_t requested = uLength;
    const uint32_t uOffset = requestedOffset < entry.size ? static_cast<uint32_t>(requestedOffset) : entry.size;
    if (uLength > entry.size - uOffset) {
        uLength = entry.size - uOffset;
    }

    if (requested != 0 && !Memory::Contains(bufferPtr, requested)) {
        return DvdReadFatal(fileInfoPtr, HostPathText(entry.hostPath), offset, requested,
                            "DVD read destination is outside guest memory");
    }

    std::vector<uint8_t> tempBuf;
    DvdReadContract::HostReadFailure failure;
    if (uLength != 0 && !ReadHostFile(entry.hostPath, uOffset, uLength, tempBuf, failure)) {
        return DvdReadFatal(fileInfoPtr, HostPathText(entry.hostPath), offset, uLength,
                            DvdReadContract::Describe(failure));
    }
    tempBuf.resize(requested, 0);
    uLength = requested;
    // Skip intro: the boot logos and the intro movie report a single frame (Bink header, frame count at 0x08 and
    // 0x10), so the game's own player ends them at once. Only their first showing per launch (the title screen's
    // idle loop replays the intro); story cutscenes are untouched.
#if defined(__WIIU__)
    // Wii U has no launcher Config.toml: loading it here pulls desktop
    // fstream/filesystem into the first game-file read and hangs under Cafe.
    constexpr bool kSkipIntro = false;
#else
    const bool kSkipIntro = RuntimeConfigFile::SkipIntro();
#endif
    if (uOffset == 0 && uLength >= 0x14 && kSkipIntro) {
        const std::string path = HostPathText(entry.hostPath);
        static constexpr const char* kIntroMovies[] = {"WBLogo.bik", "THQLogo.bik", "HILogo.bik", "RW4.bik", "Intro.bik"};
        static bool skipped[std::size(kIntroMovies)] = {};
        for (size_t m = 0; m < std::size(kIntroMovies); ++m) {
            const char* name = kIntroMovies[m];
            if (!skipped[m] && path.size() >= std::strlen(name) && path.compare(path.size() - std::strlen(name), std::string::npos, name) == 0 &&
                std::memcmp(tempBuf.data(), "BIK", 3) == 0) {
                skipped[m] = true;
                const uint8_t one[4] = {1, 0, 0, 0};
                std::memcpy(tempBuf.data() + 0x08, one, 4);
                std::memcpy(tempBuf.data() + 0x10, one, 4);
            }
        }
    }

    CopyToGuestAsDma(bufferPtr, tempBuf.data(), uLength);

    Memory::Write32(fileInfoPtr + DVD_CB_OFFSET_TRANSFERRED, uLength);
    Memory::Write32(fileInfoPtr + DVD_CB_OFFSET_STATE, DVD_STATE_END);
    CompleteDvdCancelState();

    return static_cast<int32_t>(uLength);
}
#if 0  // SCOOBY: DVDReadPrio: name not in Scooby
PPC_NATIVE_OVERRIDE(80001434, DVDReadPrio_8015E834, int32_t, (uint32_t f, uint32_t b, int32_t l, int32_t o, int32_t p), (f, b, l, o, p));
#endif

// 0x801CAA30 -> DVDReadAsyncPrio (internal)
// HLE: perform synchronous read and invoke callback immediately.
extern "C" int32_t DVD__ReadAsyncPrio_HLE_8015e74c(uint32_t fileInfoPtr,
                                                   uint32_t bufferPtr,
                                                   int32_t length,
                                                   int32_t offset,
                                                   uint32_t callbackPtr,
                                                   int32_t prio)
{
    const int32_t bytesRead = DVDReadPrio_8015E834(fileInfoPtr, bufferPtr, length, offset, prio);

    QueueDvdCallback(callbackPtr, bytesRead, fileInfoPtr);
    CompleteDvdCancelState();
    return bytesRead >= 0 ? 1 : 0;
}
PPC_NATIVE_OVERRIDE(8010F238, DVD__ReadAsyncPrio_HLE_8015e74c, int32_t,
         (uint32_t f, uint32_t b, int32_t l, int32_t o, uint32_t cb, int32_t p),
         (f, b, l, o, cb, p));

// 0x801CECC0 -> DVDReadAbsAsyncPrio (internal)
// HLE: resolve the absolute disc offset to a host file and read it.
extern "C" int32_t DVD__ReadAbsAsyncPrio_HLE_801628cc(uint32_t cmdBlockPtr,
                                                      uint32_t bufferPtr,
                                                      int32_t length,
                                                      int32_t offset,
                                                      uint32_t callbackPtr,
                                                      int32_t prio)
{
    (void)prio;
    int32_t bytesRead = -1;
    {
        AbsReadResult readInfo;
        const uint32_t requestedLength = length > 0 ? static_cast<uint32_t>(length) : 0;
        const uint32_t absoluteOffset = static_cast<uint32_t>(offset);
        if (length < 0) {
            bytesRead = DvdReadFatal(cmdBlockPtr, "<unmapped DVD offset>", absoluteOffset, 0,
                                     "negative absolute DVD read length");
        } else if (!ResolveAbsRead(absoluteOffset, requestedLength, readInfo)) {
            bytesRead = DvdReadFatal(cmdBlockPtr, "<unmapped DVD offset>", absoluteOffset,
                                     requestedLength,
                                     "absolute DVD read offset is not mapped to a host file");
        } else if (requestedLength != 0 && readInfo.readLength != requestedLength) {
            bytesRead = DvdReadFatal(cmdBlockPtr, HostPathText(readInfo.entry->hostPath),
                                     readInfo.fileOffset, requestedLength,
                                     "requested range extends beyond the indexed DVD file");
        } else if (requestedLength != 0 && !Memory::Contains(bufferPtr, requestedLength)) {
            bytesRead = DvdReadFatal(cmdBlockPtr, HostPathText(readInfo.entry->hostPath),
                                     readInfo.fileOffset, requestedLength,
                                     "DVD read destination is outside guest memory");
        } else {
            std::vector<uint8_t> tempBuf;
            DvdReadContract::HostReadFailure failure;
            if (!ReadHostFile(readInfo.entry->hostPath,
                                            readInfo.fileOffset,
                                            readInfo.readLength,
                                            tempBuf,
                                            failure)) {
                bytesRead = DvdReadFatal(cmdBlockPtr, HostPathText(readInfo.entry->hostPath),
                                         readInfo.fileOffset, readInfo.readLength,
                                         DvdReadContract::Describe(failure));
            } else {
                CopyToGuestAsDma(bufferPtr, tempBuf.data(), tempBuf.size());
                bytesRead = static_cast<int32_t>(tempBuf.size());
            }
        }

        if (bytesRead >= 0) {
            try {
                Memory::Write32(cmdBlockPtr + DVD_CB_OFFSET_STATE, DVD_STATE_END);
                Memory::Write32(cmdBlockPtr + DVD_CB_OFFSET_TRANSFERRED,
                                static_cast<uint32_t>(bytesRead));
            } catch (const Memory::AccessViolation&) {
            }
        }
    }

    QueueDvdCallback(callbackPtr, bytesRead, cmdBlockPtr);
    CompleteDvdCancelState();
    return bytesRead >= 0 ? 1 : 0;
}
PPC_NATIVE_OVERRIDE(80110FCC, DVD__ReadAbsAsyncPrio_HLE_801628cc, int32_t,
         (uint32_t cb, uint32_t b, int32_t l, int32_t o, uint32_t cbfn, int32_t p),
         (cb, b, l, o, cbfn, p));


// ============================================================================
// Low-Level / Core DVD (The "Magic" Handlers)
// ============================================================================

// 0x801D1230 -> DVDLowInit
extern "C" int32_t DVDLowInit_80164848() {
    // Just ensure init is done
    DVDInit_8015EA1C(); 
    return 1;
}
#if 0  // SCOOBY: DVDLowInit: name not in Scooby
PPC_NATIVE_OVERRIDE(80001438, DVDLowInit_80164848, int32_t, (), ());
#endif

extern "C" int32_t DVDLowInquiry_80165A30(uint32_t cmdBlockPtr, uint32_t callback)
{
    // HLE: acknowledge the drive is present. Must mark the command block complete
    // (State = 0) or callers polling this address hang waiting for "Busy" to clear.
    if (cmdBlockPtr) {
        Memory::Write32(cmdBlockPtr + DVD_CB_OFFSET_STATE, DVD_STATE_END);
    }
    CompleteDvdCancelState();

    return 1; // Return 1 to indicate the command was successfully issued.
}
PPC_NATIVE_OVERRIDE(8010E800, DVDLowInquiry_80165A30, int32_t, (uint32_t b, uint32_t c), (b, c));

// 0x801D14A0 -> DVDLowReadDiskID
extern "C" int32_t DVDLowReadDiskID_80164AAC(uint32_t diskIdPtr, uint32_t callback) {
    if (diskIdPtr) {
        Memory::Write32(diskIdPtr + 0x00, CurrentDiscGameCode());
        Memory::Write16(diskIdPtr + 0x04, 0x3031);
        Memory::Write8 (diskIdPtr + 0x06, 0x01);
    }
    CompleteDvdCancelState();
    return 1; // Success
}
PPC_NATIVE_OVERRIDE(8010E644, DVDLowReadDiskID_80164AAC, int32_t, (uint32_t p, uint32_t c), (p, c));

// ----------------------------------------------------------------------------
// GameCube SDK (Scooby-Doo! Unmasked): requests not covered above would reach the drive state machine
// (stateReady/stateBusy), which polls the DI registers. Complete them on the spot like the read HLE does.
// ----------------------------------------------------------------------------
static void CompleteGcCommandBlock(uint32_t block, uint32_t transferred, uint32_t callback)
{
    if (block) {
        Memory::Write32(block + DVD_CB_OFFSET_STATE, DVD_STATE_END);
        Memory::Write32(block + DVD_CB_OFFSET_TRANSFERRED, transferred);
    }
    QueueDvdCallback(callback, static_cast<int32_t>(transferred), block);
    CompleteDvdCancelState();
}

// DVDInquiryAsync(DVDCommandBlock*, DVDDriveInfo*, DVDCBCallback): OSInit asks for the drive revision.
extern "C" int32_t DVDInquiryAsync_Gc(uint32_t block, uint32_t info, uint32_t callback)
{
    if (info && Memory::Contains(info, 0x20)) {
        for (uint32_t i = 0; i < 0x20; i += 4) Memory::Write32(info + i, 0);
        Memory::Write16(info + 0x00, 0x0002);      // revisionLevel
        Memory::Write16(info + 0x02, 0x0006);      // deviceCode (retail drive)
        Memory::Write32(info + 0x04, 0x20020402);  // releaseDate
    }
    CompleteGcCommandBlock(block, 0x20, callback);
    return 1;
}
PPC_NATIVE_OVERRIDE(80111318, DVDInquiryAsync_Gc, int32_t, (uint32_t b, uint32_t i, uint32_t c), (b, i, c));

// DVDReadDiskID(DVDCommandBlock*, DVDDiskID*, DVDCBCallback): the disc header is already at 0x80000000.
extern "C" int32_t DVDReadDiskID_Gc(uint32_t block, uint32_t diskId, uint32_t callback)
{
    if (diskId && Memory::Contains(diskId, 0x20)) {
        for (uint32_t i = 0; i < 0x20; i += 4) Memory::Write32(diskId + i, Memory::Read32(0x80000000u + i));
    }
    CompleteGcCommandBlock(block, 0x20, callback);
    return 1;
}
PPC_NATIVE_OVERRIDE(80111244, DVDReadDiskID_Gc, int32_t, (uint32_t b, uint32_t d, uint32_t c), (b, d, c));

extern "C" int32_t DVDCheckDisk_Gc() { return 1; }  // disc present, cover closed
PPC_NATIVE_OVERRIDE(801119E0, DVDCheckDisk_Gc, int32_t, (), ());

// DVD_STATE_END: requests finish as they are issued. The game's IO manager busy-waits on a flag its read
// callback sets and polls this each pass, so deliver queued completions here, as the DI interrupt would.
extern "C" int32_t DVDGetDriveStatus_Gc() {
    DvdProcessPendingCallbacks(nullptr);
    return 0;
}
PPC_NATIVE_OVERRIDE(80111478, DVDGetDriveStatus_Gc, int32_t, (), ());

// NO100F: Bink (ReadKickoff) polls DVDGetCommandBlockStatus and re-issues the same read while the completion
// callback that advances its buffer is still queued. Deliver queued completions first, as the DI interrupt would.
extern "C" int32_t DVDGetCommandBlockStatus_Gc(uint32_t block) {
    DvdProcessPendingCallbacks(nullptr);
    uint32_t state = 0;
    if (!Memory::TryRead32(block + DVD_CB_OFFSET_STATE, state)) return -1;
    return state == 3 ? 1 : static_cast<int32_t>(state);  // DVD_STATE_COVER_CLOSED reads as busy, as in the SDK
}
PPC_NATIVE_OVERRIDE(8011142C, DVDGetCommandBlockStatus_Gc, int32_t, (uint32_t block), (block));

// 0x801D2F20 -> DVDLowRead (And 0x801D2130 UnencryptedRead)
// The game calls this to read the Disk Header (offset 0) or raw data.
extern "C" int32_t DVDLowRead_80166330(uint32_t buffer, uint32_t length, uint32_t offset, uint32_t callback)
{
    const auto finish = [callback](bool succeeded) {
        const auto completion = DvdReadContract::CompletionFor(succeeded);
        InvokeDvdLowCallback(callback, completion.callbackResult);
        CompleteDvdCancelState();
        return completion.returnValue;
    };

    if (length == 0) {
        return finish(true);
    }

    if (offset == 0 && length >= 0x20) {
        if (!Memory::Contains(buffer, length)) {
            ReportDvdReadError("<synthetic disc header>", offset, length,
                               "DVD read destination is outside guest memory");
            return finish(false);
        }
        Memory::Write32(buffer + 0x00, CurrentDiscGameCode());
        Memory::Write16(buffer + 0x04, 0x3031);     // 01
        GxNotifyGuestRamDmaWrite(buffer, length);
        return finish(true);
    }

    AbsReadResult readInfo;
    if (!ResolveAbsRead(offset, length, readInfo)) {
        ReportDvdReadError("<unmapped DVD offset>", offset, length,
                           "absolute DVD read offset is not mapped to a host file");
        return finish(false);
    }
    if (readInfo.readLength != length) {
        ReportDvdReadError(HostPathText(readInfo.entry->hostPath), readInfo.fileOffset, length,
                           "requested range extends beyond the indexed DVD file");
        return finish(false);
    }
    if (!Memory::Contains(buffer, length)) {
        ReportDvdReadError(HostPathText(readInfo.entry->hostPath), readInfo.fileOffset, length,
                           "DVD read destination is outside guest memory");
        return finish(false);
    }

    std::vector<uint8_t> tempBuf;
    DvdReadContract::HostReadFailure failure;
    if (!ReadHostFile(readInfo.entry->hostPath,
                                    readInfo.fileOffset,
                                    readInfo.readLength,
                                    tempBuf,
                                    failure)) {
        ReportDvdReadError(HostPathText(readInfo.entry->hostPath), readInfo.fileOffset,
                           readInfo.readLength, DvdReadContract::Describe(failure));
        return finish(false);
    }

    CopyToGuestAsDma(buffer, tempBuf.data(), tempBuf.size());
    return finish(true);
}
PPC_NATIVE_OVERRIDE(8010E2EC, DVDLowRead_80166330, int32_t, (uint32_t b, uint32_t l, uint32_t o, uint32_t c), (b, l, o, c));

// UnencryptedRead has the same completion and failure contract as DVDLowRead.
extern "C" int32_t DVDLowUnencryptedRead_80165708(uint32_t b, uint32_t l, uint32_t o, uint32_t c) {
    return DVDLowRead_80166330(b, l, o, c);
}
#if 0  // SCOOBY: DVDLowUnencryptedRead: name not in Scooby
PPC_NATIVE_OVERRIDE(8000143C, DVDLowUnencryptedRead_80165708, int32_t, (uint32_t b, uint32_t l, uint32_t o, uint32_t c), (b, l, o, c));
#endif

// ============================================================================
// Other Necessary Stubs
// ============================================================================

extern "C" int32_t DVDCheckDevice_801643FC() { return 1; } // Ready
#if 0  // SPM: __DVDCheckDevice: name not in SPM
PPC_NATIVE_OVERRIDE(80001440, DVDCheckDevice_801643FC, int32_t, (), ());
#endif

extern "C" int32_t DVDLowClearCoverInterrupt_80166964(uint32_t cb) { return 1; }
#if 0  // SCOOBY: DVDLowClearCoverInterrupt: name not in Scooby
PPC_NATIVE_OVERRIDE(80001444, DVDLowClearCoverInterrupt_80166964, int32_t, (uint32_t cb), (cb));
#endif


