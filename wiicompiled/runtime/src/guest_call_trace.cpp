#include "guest_call_trace.h"

#include "isa/ppc_isa_context.h"

#include <array>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#if defined(__WIIU__)
extern void WiiUNativeLog(const char* format, ...) __attribute__((weak));
#endif

namespace {
constexpr std::size_t kRecordSize = 24;
constexpr std::size_t kBufferedRecords = 128;
constexpr uint64_t kDefaultRecordLimit = 65536;
constexpr char kHeader[] = "GCTR1BE\n";

std::FILE* g_file = nullptr;
std::array<unsigned char, kRecordSize * kBufferedRecords> g_buffer{};
std::size_t g_buffered = 0;
uint64_t g_sequence = 0;
uint64_t g_recordLimit = kDefaultRecordLimit;
#if !defined(__WIIU__)
bool g_checkedDesktopOption = false;
#endif
std::atomic_flag g_lock = ATOMIC_FLAG_INIT;

class TraceLock {
public:
    TraceLock() noexcept : held_(!g_lock.test_and_set(std::memory_order_acquire)) {}
    ~TraceLock() { if (held_) g_lock.clear(std::memory_order_release); }
    explicit operator bool() const noexcept { return held_; }
private:
    bool held_;
};

void StoreBe32(unsigned char* out, uint32_t value) noexcept {
    out[0] = static_cast<unsigned char>(value >> 24);
    out[1] = static_cast<unsigned char>(value >> 16);
    out[2] = static_cast<unsigned char>(value >> 8);
    out[3] = static_cast<unsigned char>(value);
}

void StoreBe64(unsigned char* out, uint64_t value) noexcept {
    StoreBe32(out, static_cast<uint32_t>(value >> 32));
    StoreBe32(out + 4, static_cast<uint32_t>(value));
}

uint32_t HashNonvolatileGprs(const CpuContext* cpu) noexcept {
    uint32_t hash = 2166136261u;
    for (std::size_t i = 14; i < 32; ++i) {
        uint32_t value = cpu->gpr[i];
        for (int shift = 24; shift >= 0; shift -= 8) {
            hash ^= static_cast<unsigned char>(value >> shift);
            hash *= 16777619u;
        }
    }
    return hash;
}

void FlushUnlocked() noexcept {
    if (!g_file || g_buffered == 0) return;
    const std::size_t bytes = g_buffered * kRecordSize;
    if (std::fwrite(g_buffer.data(), 1, bytes, g_file) == bytes) {
        std::fflush(g_file);
    }
    g_buffered = 0;
}

void CheckDesktopOption() noexcept {
#if !defined(__WIIU__)
    if (g_checkedDesktopOption) return;
    g_checkedDesktopOption = true;
    const char* path = std::getenv("MKW_GUEST_CALL_TRACE");
    // Local portable reference runs may be launched directly by a GUI host
    // that cannot inject an environment variable.  The explicit marker keeps
    // tracing opt-in and avoids changing installed/default runtime behavior.
    if ((!path || path[0] == '\0')) {
        if (std::FILE* marker = std::fopen("trace-reference.flag", "rb")) {
            std::fclose(marker);
            path = "UserData/pc_guest_call_trace.bin";
        }
    }
    if (path && path[0] != '\0') GuestCallTraceEnable(path);
#endif
}
}

bool GuestCallTraceEnable(const char* path) noexcept {
    if (!path || path[0] == '\0') return false;
    TraceLock lock;
    if (!lock) return false;
    if (g_file) {
        FlushUnlocked();
        std::fclose(g_file);
        g_file = nullptr;
    }
    g_file = std::fopen(path, "wb");
    g_buffered = 0;
    g_sequence = 0;
    g_recordLimit = kDefaultRecordLimit;
#if !defined(__WIIU__)
    if (const char* value = std::getenv("MKW_GUEST_CALL_TRACE_LIMIT")) {
        char* end = nullptr;
        const unsigned long long parsed = std::strtoull(value, &end, 10);
        if (end != value && *end == '\0' && parsed > 0) {
            g_recordLimit = static_cast<uint64_t>(parsed);
        }
    }
#endif
    if (!g_file) return false;
    if (std::fwrite(kHeader, 1, sizeof(kHeader) - 1, g_file) != sizeof(kHeader) - 1) {
        std::fclose(g_file);
        g_file = nullptr;
        return false;
    }
    std::fflush(g_file);
#if defined(__WIIU__)
    g_guestCallTraceActive = true;
#endif
    return true;
}

#if defined(__WIIU__)
void GuestCallTraceRecordEntrySlow(uint32_t entry, const CpuContext* cpu) noexcept {
#else
void GuestCallTraceRecordEntry(uint32_t entry, const CpuContext* cpu) noexcept {
#endif
    CheckDesktopOption();
    if (!g_file || !cpu) return;
    TraceLock lock;
    if (!lock || !g_file) return;
    if (g_sequence >= g_recordLimit) {
        FlushUnlocked();
        std::fclose(g_file);
        g_file = nullptr;
#if defined(__WIIU__)
        g_guestCallTraceActive = false;
#endif
        return;
    }
    const bool firstRecord = g_sequence == 0;
    unsigned char* out = g_buffer.data() + g_buffered * kRecordSize;
    StoreBe64(out, g_sequence++);
    StoreBe32(out + 8, entry);
    StoreBe32(out + 12, cpu->lr);
    StoreBe32(out + 16, cpu->gpr[1]);
    StoreBe32(out + 20, HashNonvolatileGprs(cpu));
#if defined(__WIIU__)
    // Cemu can terminate the process without closing Cafe stdio handles.  The
    // native text logger is known to commit each line, so mirror a bounded
    // startup prefix there and retain the last guest PC/LR before a hard exit.
    if (WiiUNativeLog && g_sequence <= 4096) {
        WiiUNativeLog("gtrace: seq=%u PC=%08X LR=%08X SP=%08X",
                      static_cast<unsigned>(g_sequence - 1), entry, cpu->lr,
                      cpu->gpr[1]);
    }
#endif
    ++g_buffered;
    // Preserve the first useful comparison point even if startup terminates
    // before the normal 128-record ring-buffer flush or guest return path.
    // Later records remain buffered so tracing does not turn every guest call
    // into synchronous SD I/O.
    if (firstRecord || g_buffered == kBufferedRecords) FlushUnlocked();
}

void GuestCallTraceFlush() noexcept {
    TraceLock lock;
    if (lock) FlushUnlocked();
}

void GuestCallTraceDisable() noexcept {
    TraceLock lock;
    if (!lock || !g_file) return;
    FlushUnlocked();
    std::fclose(g_file);
    g_file = nullptr;
}

#if !defined(__WIIU__)
// A handful of locally translated startup checkpoints also feed the physical
// Wii U crash screen.  Keep those generated shards linkable in the Windows
// reference product without adding checkpoint-only records to the common
// function-entry trace.
extern "C" void WiiUGuestBootCheckpoint(uint32_t, CpuContext*) noexcept {}
#endif

