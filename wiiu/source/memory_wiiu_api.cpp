#include "memory.h"
#include "guest_flat_memory.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <limits>
#include <mutex>
#include <sstream>
#include <stdexcept>

// The diagnostic bootstrap does not link the full recomp mod loader. Keep its
// guard storage and no-op write hook isolated behind a bootstrap-only define so
// a future native runtime build resolves these symbols from the real loader.
#if defined(MKW_WIIU_BOOTSTRAP)
namespace RecompMod {
std::atomic<bool> g_executableWriteGuardEnabled{false};
std::atomic<uint8_t> g_executableWriteGuardPages[kExecutableWriteGuardPageCount]{};
std::atomic<uint8_t> g_executableWriteGuardCoarsePages[kExecutableWriteGuardCoarsePageCount]{};
std::atomic<uint8_t> g_executableWriteGuardMidPages[kExecutableWriteGuardMidPageCount]{};

bool HandleExecutableWrite(uint32_t, size_t, uint64_t) {
    return false;
}
}
#endif

namespace MemoryInline {
PageEntry g_pageTable[kPageCount]{};
uintptr_t g_fullPageBias[kPageCount]{};
uintptr_t g_fullReadablePageBias[kPageCount]{};
uintptr_t g_fullWritablePageBias[kPageCount]{};
const SparseWritablePageTable* g_sparseWritablePageTables[kPageCount]{};
uint8_t g_deferredReadCoveredPages[kPageCount]{};
}

namespace {
struct Region {
    Memory::RegionConfig config;
    uint8_t* storage = nullptr;
};
std::vector<Region> g_regions;

struct DeferredRead {
    uint64_t token = 0;
    uint32_t start = 0;
    size_t length = 0;
    Memory::DeferredReadCallback callback = nullptr;
    void* user = nullptr;
};

std::mutex g_deferredReadMutex;
std::vector<DeferredRead> g_deferredReads;
uint64_t g_nextDeferredReadToken = 1;

struct MmioFile {
    std::array<uint8_t, 0x10000> bytes{};

    MmioFile() {
        // The retail GameCube PI revision value used by the upstream runtime.
        Seed32(0x302Cu, 0x246500B1u);
    }

    void Seed32(uint32_t offset, uint32_t value) {
        bytes[offset] = static_cast<uint8_t>(value >> 24);
        bytes[offset + 1] = static_cast<uint8_t>(value >> 16);
        bytes[offset + 2] = static_cast<uint8_t>(value >> 8);
        bytes[offset + 3] = static_cast<uint8_t>(value);
    }
};

MmioFile& Mmio() {
    static MmioFile file;
    return file;
}

bool IsMmioRegisterMirror(uint32_t address) {
    const uint32_t page = address & 0xFFFF0000u;
    return page == 0xCC000000u || page == 0xCD000000u;
}

uint64_t MmioRead(uint32_t address, size_t length) {
    uint64_t value = 0;
    const auto& bytes = Mmio().bytes;
    for (size_t i = 0; i < length; ++i) {
        value = (value << 8) | bytes[(address + static_cast<uint32_t>(i)) & 0xFFFFu];
    }
    return value;
}

void MmioWrite(uint32_t address, size_t length, uint64_t value) {
    auto& bytes = Mmio().bytes;
    for (size_t i = 0; i < length; ++i) {
        const unsigned shift = static_cast<unsigned>((length - 1 - i) * 8);
        bytes[(address + static_cast<uint32_t>(i)) & 0xFFFFu] =
            static_cast<uint8_t>(value >> shift);
    }
}

[[noreturn]] void ThrowMmioBlocked(uint32_t address, size_t length,
                                   const char* reason) {
    throw Memory::AccessViolation(address, length, reason);
}

bool RangesOverlap(uint32_t aStart, size_t aLength,
                   uint32_t bStart, size_t bLength) {
    const uint64_t aEnd = static_cast<uint64_t>(aStart) + aLength;
    const uint64_t bEnd = static_cast<uint64_t>(bStart) + bLength;
    return static_cast<uint64_t>(aStart) < bEnd &&
           static_cast<uint64_t>(bStart) < aEnd;
}

void RefreshDeferredReadPage(uint32_t page) {
    const uint64_t pageStart =
        static_cast<uint64_t>(page) << MemoryInline::kPageShift;
    const bool covered = std::any_of(
        g_deferredReads.begin(), g_deferredReads.end(),
        [pageStart](const DeferredRead& read) {
            return RangesOverlap(static_cast<uint32_t>(pageStart),
                                 MemoryInline::kPageSize,
                                 read.start, read.length);
        });
    MemoryInline::g_fullReadablePageBias[page] =
        covered ? 0 : MemoryInline::g_fullPageBias[page];
    MemoryInline::g_deferredReadCoveredPages[page] = covered ? 1 : 0;
}

[[noreturn]] void Fail(uint32_t address, size_t length, const char* why) {
    throw Memory::AccessViolation(address, length, why);
}

uint8_t* Resolve(uint32_t address, size_t length) {
    if (length == 0 || static_cast<uint64_t>(address) + length > (uint64_t{1} << 32))
        Fail(address, length, "invalid or wrapped access");
    for (const auto& region : g_regions) {
        const uint64_t begin = region.config.baseAddress;
        const uint64_t end = begin + region.config.sizeBytes;
        const uint64_t accessEnd = static_cast<uint64_t>(address) + length;
        if (address >= begin && accessEnd <= end) {
            auto* p = GuestFlat::HostPointer(address);
            if (p) return p;
        }
    }
    Fail(address, length, "unmapped guest address");
}

template<class T> T Read(uint32_t address) {
    T value{};
    auto* p = Resolve(address, sizeof(T));
    std::memcpy(&value, p, sizeof(T));
    return value; // Wii U and GameCube are both big-endian.
}
template<class T> void Write(uint32_t address, T value) {
    if (RecompMod::HandleExecutableWrite(
            address, sizeof(T), static_cast<uint64_t>(value))) {
        return;
    }
    auto* p = Resolve(address, sizeof(T));
    std::memcpy(p, &value, sizeof(T));
}
}

Memory::AccessViolation::AccessViolation(uint32_t address, size_t length, std::string_view reason)
    : std::runtime_error([&] {
        std::ostringstream s;
        s << "Memory access violation at 0x" << std::hex << address << " (+" << length << ") :: " << reason;
        return s.str();
      }()), address_(address), length_(length), reason_(reason) {}

Memory::Config Memory::Config::WiiDefaults() {
    Config c;
    auto add = [&](const char* name, uint32_t base, size_t size) {
        c.regions.push_back(RegionConfig{.name=name, .baseAddress=base, .sizeBytes=size});
    };
    add("MEM1_PHYS", kMem1PhysicalBase, kMem1Size);
    add("MEM1", kMem1CachedBase, kMem1Size);
    add("MEM1_UNCACHED", kMem1UncachedBase, kMem1Size);
    add("MEM2_PHYS", kMem2PhysicalBase, kMem2Size);
    add("MEM2", kMem2CachedBase, kMem2Size);
    add("MEM2_UNCACHED", kMem2UncachedBase, kMem2Size);
    add("MEM1_KAMEK_OVERLAY", 0x81800000u, 0x01800000u);
    add("LOCKED_CACHE", 0xE0000000u, MemoryInline::kPageSize + 4096u);
    return c;
}
void Memory::Init(size_t size) {
    Config c;
    c.regions.push_back(RegionConfig{.name="MEM1", .baseAddress=kMem1CachedBase, .sizeBytes=size});
    Init(c);
}
void Memory::Init(const Config& config) {
    ClearDeferredReads();
    std::vector<GuestFlat::RegionRequest> requests;
    requests.reserve(config.regions.size());
    for (const auto& r : config.regions) {
        GuestFlat::Backing backing = GuestFlat::Backing::Owned;
        const uint64_t end = static_cast<uint64_t>(r.baseAddress) + r.sizeBytes;
        if ((r.baseAddress < kMem1Size) ||
            (r.baseAddress >= kMem1CachedBase && end <= uint64_t{kMem1CachedBase}+kMem1Size) ||
            (r.baseAddress >= kMem1UncachedBase && end <= uint64_t{kMem1UncachedBase}+kMem1Size))
            backing = GuestFlat::Backing::Mem1;
        else if ((r.baseAddress >= kMem2PhysicalBase && end <= kMem2PhysicalEnd) ||
                 (r.baseAddress >= kMem2CachedBase && end <= kMem2CachedEnd) ||
                 (r.baseAddress >= kMem2UncachedBase && end <= kMem2UncachedEnd))
            backing = GuestFlat::Backing::Mem2;
        requests.push_back({r.baseAddress, r.sizeBytes, backing});
    }
    GuestFlat::Initialize(requests);
    g_regions.clear();
    g_regions.reserve(config.regions.size());
    for (const auto& r : config.regions) {
        if (r.sizeBytes && !GuestFlat::HostPointer(r.baseAddress))
            throw std::runtime_error("Wii U GuestFlat mapping missing: " + r.name);
        g_regions.push_back({r, GuestFlat::HostPointer(r.baseAddress)});
    }
    for (uint32_t i=0; i<MemoryInline::kPageCount; ++i) {
        auto& e = MemoryInline::g_pageTable[i];
        e.base = nullptr; e.limit = 0;
        MemoryInline::g_fullPageBias[i] = 0;
        MemoryInline::g_fullReadablePageBias[i] = 0;
        MemoryInline::g_fullWritablePageBias[i] = 0;
        MemoryInline::g_sparseWritablePageTables[i] = nullptr;
        MemoryInline::g_deferredReadCoveredPages[i] = 0;
    }
    for (const auto& r : g_regions) {
        if (!r.config.sizeBytes) continue;
        const uint64_t end = uint64_t{r.config.baseAddress} + r.config.sizeBytes;
        for (uint64_t a = r.config.baseAddress; a < end;) {
            const uint32_t page = static_cast<uint32_t>(a >> MemoryInline::kPageShift);
            const uint32_t off = static_cast<uint32_t>(a & MemoryInline::kPageMask);
            const uint32_t n = static_cast<uint32_t>(std::min<uint64_t>(MemoryInline::kPageSize-off, end-a));
            auto* p = GuestFlat::HostPointer(static_cast<uint32_t>(a));
            if (p) {
                MemoryInline::g_pageTable[page] = {p-off, off+n};
                MemoryInline::g_fullPageBias[page] = 0;
                MemoryInline::g_fullReadablePageBias[page] = 0;
                MemoryInline::g_fullWritablePageBias[page] = 0;
            }
            a += n;
        }
    }
}
void Memory::Reset() {
    ClearDeferredReads();
    g_regions.clear();
    for (uint32_t i = 0; i < MemoryInline::kPageCount; ++i) {
        auto& entry = MemoryInline::g_pageTable[i];
        entry.base = nullptr;
        entry.limit = 0;
        MemoryInline::g_fullPageBias[i] = 0;
        MemoryInline::g_fullReadablePageBias[i] = 0;
        MemoryInline::g_fullWritablePageBias[i] = 0;
        MemoryInline::g_sparseWritablePageTables[i] = nullptr;
        MemoryInline::g_deferredReadCoveredPages[i] = 0;
    }
}
void Memory::RefreshWritableFastPathsForExecutableRanges() {
    // The Wii U checked-access backend does not use flat host writes. Exact
    // executable-write protection must be wired when the recomp loader is ported.
}
uint8_t* Memory::GetPointer(uint32_t a) { return GetPointer(a,1); }
uint8_t* Memory::GetPointer(uint32_t a,size_t n) { return Resolve(a,n); }
bool Memory::Contains(uint32_t a,size_t n) { try { (void)Resolve(a,n); return true; } catch (...) { return false; } }
uint64_t Memory::RegisterDeferredRead(
    uint32_t address, size_t length, DeferredReadCallback callback, void* user) {
    if (length == 0 || callback == nullptr ||
        static_cast<uint64_t>(address) + length > (uint64_t{1} << 32)) {
        return 0;
    }

    std::lock_guard<std::mutex> lock(g_deferredReadMutex);
    uint64_t token = g_nextDeferredReadToken++;
    if (token == 0) token = g_nextDeferredReadToken++;
    g_deferredReads.push_back({token, address, length, callback, user});

    const uint32_t firstPage = address >> MemoryInline::kPageShift;
    const uint32_t lastPage = static_cast<uint32_t>(
        (static_cast<uint64_t>(address) + length - 1) >> MemoryInline::kPageShift);
    for (uint32_t page = firstPage; page <= lastPage; ++page) {
        MemoryInline::g_fullReadablePageBias[page] = 0;
        MemoryInline::g_deferredReadCoveredPages[page] = 1;
    }
    // Wii U has no separate protected guest-view alias. Reads are routed
    // through the checked slow path, which calls ResolveDeferredReads().
    return token;
}

void Memory::ClearDeferredReads() {
    std::lock_guard<std::mutex> lock(g_deferredReadMutex);
    g_deferredReads.clear();
    for (uint32_t page = 0; page < MemoryInline::kPageCount; ++page) {
        MemoryInline::g_fullReadablePageBias[page] =
            MemoryInline::g_fullPageBias[page];
        MemoryInline::g_deferredReadCoveredPages[page] = 0;
    }
}
std::vector<Memory::RegionConfig> Memory::DescribeRegions() {
    std::vector<RegionConfig> out; out.reserve(g_regions.size());
    for (const auto& r:g_regions) out.push_back(r.config);
    return out;
}

namespace MemoryInline {
uint8_t Read8Slow(uint32_t a) {
    if (IsMmioAddress(a)) {
        if (IsMmioRegisterMirror(a)) return static_cast<uint8_t>(MmioRead(a, 1));
        ThrowMmioBlocked(a, sizeof(uint8_t), "unimplemented MMIO register read");
    }
    ResolveDeferredReads(a, sizeof(uint8_t));
    return Read<uint8_t>(a);
}
uint16_t Read16Slow(uint32_t a) {
    if (IsMmioAddress(a)) {
        if (IsMmioRegisterMirror(a)) return static_cast<uint16_t>(MmioRead(a, 2));
        ThrowMmioBlocked(a, sizeof(uint16_t), "unimplemented MMIO register read");
    }
    ResolveDeferredReads(a, sizeof(uint16_t));
    return Read<uint16_t>(a);
}
uint32_t Read32Slow(uint32_t a) {
    if (IsMmioAddress(a)) {
        if (IsMmioRegisterMirror(a)) return static_cast<uint32_t>(MmioRead(a, 4));
        ThrowMmioBlocked(a, sizeof(uint32_t), "unimplemented MMIO register read");
    }
    ResolveDeferredReads(a, sizeof(uint32_t));
    return Read<uint32_t>(a);
}
uint64_t Read64Slow(uint32_t a) {
    if (IsMmioAddress(a)) {
        if (IsMmioRegisterMirror(a)) return MmioRead(a, 8);
        ThrowMmioBlocked(a, sizeof(uint64_t), "unimplemented MMIO register read");
    }
    ResolveDeferredReads(a, sizeof(uint64_t));
    return Read<uint64_t>(a);
}
float ReadFloat32Slow(uint32_t a) {
    if (IsMmioAddress(a))
        ThrowMmioBlocked(a, sizeof(float), "floating-point MMIO read is unsupported");
    ResolveDeferredReads(a, sizeof(uint32_t));
    return MemoryInline::PpcSingleBitsToFloat(Read<uint32_t>(a));
}
double ReadFloat64Slow(uint32_t a) {
    if (IsMmioAddress(a))
        ThrowMmioBlocked(a, sizeof(double), "floating-point MMIO read is unsupported");
    ResolveDeferredReads(a, sizeof(uint64_t));
    return Read<double>(a);
}
void Write8Slow(uint32_t a,uint8_t v) {
    if (IsGpuFifoAddress(a))
        ThrowMmioBlocked(a, sizeof(v), "GPU FIFO write requires the native GX2 backend");
    if (IsMmioAddress(a)) {
        if (IsMmioRegisterMirror(a)) { MmioWrite(a, 1, v); return; }
        ThrowMmioBlocked(a, sizeof(v), "unimplemented MMIO register write");
    }
    Write(a,v);
}
void Write16Slow(uint32_t a,uint16_t v) {
    if (IsGpuFifoAddress(a))
        ThrowMmioBlocked(a, sizeof(v), "GPU FIFO write requires the native GX2 backend");
    if (IsMmioAddress(a)) {
        if (IsMmioRegisterMirror(a)) { MmioWrite(a, 2, v); return; }
        ThrowMmioBlocked(a, sizeof(v), "unimplemented MMIO register write");
    }
    Write(a,v);
}
void Write32Slow(uint32_t a,uint32_t v) {
    if (IsGpuFifoAddress(a))
        ThrowMmioBlocked(a, sizeof(v), "GPU FIFO write requires the native GX2 backend");
    if (IsMmioAddress(a)) {
        if (IsMmioRegisterMirror(a)) { MmioWrite(a, 4, v); return; }
        ThrowMmioBlocked(a, sizeof(v), "unimplemented MMIO register write");
    }
    Write(a,v);
}
void Write64Slow(uint32_t a,uint64_t v) {
    if (IsGpuFifoAddress(a))
        ThrowMmioBlocked(a, sizeof(v), "GPU FIFO write requires the native GX2 backend");
    if (IsMmioAddress(a)) {
        if (IsMmioRegisterMirror(a)) { MmioWrite(a, 8, v); return; }
        ThrowMmioBlocked(a, sizeof(v), "unimplemented MMIO register write");
    }
    Write(a,v);
}
void WriteFloat32Slow(uint32_t a,double v) {
    if (IsGpuFifoAddress(a))
        ThrowMmioBlocked(a, sizeof(float), "GPU FIFO write requires the native GX2 backend");
    if (IsMmioAddress(a))
        ThrowMmioBlocked(a, sizeof(float), "floating-point MMIO write is unsupported");
    Write(a,MemoryInline::ConvertPpcDoubleToSingleBits(v));
}
void WriteFloat64Slow(uint32_t a,double v) {
    if (IsGpuFifoAddress(a))
        ThrowMmioBlocked(a, sizeof(double), "GPU FIFO write requires the native GX2 backend");
    if (IsMmioAddress(a))
        ThrowMmioBlocked(a, sizeof(double), "floating-point MMIO write is unsupported");
    uint64_t bits = 0;
    std::memcpy(&bits, &v, sizeof(bits));
    Write(a,bits);
}
bool ResolveDeferredReads(uint32_t address, size_t length) {
    if (length == 0 ||
        static_cast<uint64_t>(address) + length > (uint64_t{1} << 32)) {
        return false;
    }

    std::vector<DeferredRead> matches;
    std::vector<uint32_t> affectedPages;
    {
        std::lock_guard<std::mutex> lock(g_deferredReadMutex);
        for (auto it = g_deferredReads.begin(); it != g_deferredReads.end();) {
            if (!RangesOverlap(address, length, it->start, it->length)) {
                ++it;
                continue;
            }

            const uint32_t firstPage = it->start >> kPageShift;
            const uint32_t lastPage = static_cast<uint32_t>(
                (static_cast<uint64_t>(it->start) + it->length - 1) >> kPageShift);
            for (uint32_t page = firstPage; page <= lastPage; ++page) {
                affectedPages.push_back(page);
            }
            matches.push_back(*it);
            it = g_deferredReads.erase(it);
        }

        std::sort(affectedPages.begin(), affectedPages.end());
        affectedPages.erase(
            std::unique(affectedPages.begin(), affectedPages.end()),
            affectedPages.end());
        for (uint32_t page : affectedPages) {
            RefreshDeferredReadPage(page);
        }
    }

    // Remove matching reads before calling renderer code. A callback may itself
    // access guest memory, and must not recursively materialize the same range.
    for (const auto& match : matches) {
        if (!match.callback || !match.callback(match.user)) {
            throw Memory::AccessViolation(
                address, length, "deferred read materialization failed");
        }
    }
    return !matches.empty();
}
template<typename T> T ReadResolvedFallback(uint32_t a) {
    if constexpr (sizeof(T) == 1) return Memory::Read8(a);
    else if constexpr (sizeof(T) == 2) return Memory::Read16(a);
    else if constexpr (sizeof(T) == 4) return Memory::Read32(a);
    else return Memory::Read64(a);
}
template uint8_t ReadResolvedFallback<uint8_t>(uint32_t);
template uint16_t ReadResolvedFallback<uint16_t>(uint32_t);
template uint32_t ReadResolvedFallback<uint32_t>(uint32_t);
template uint64_t ReadResolvedFallback<uint64_t>(uint32_t);
float ReadResolvedFallbackFloat32(uint32_t a) { return Memory::ReadFloat32(a); }
double ReadResolvedFallbackFloat64(uint32_t a) { return Memory::ReadFloat64(a); }
template<typename T> void WriteResolvedFallback(uint32_t a,T v) {
    if constexpr (sizeof(T) == 1) Memory::Write8(a, static_cast<uint8_t>(v));
    else if constexpr (sizeof(T) == 2) Memory::Write16(a, static_cast<uint16_t>(v));
    else if constexpr (sizeof(T) == 4) Memory::Write32(a, static_cast<uint32_t>(v));
    else Memory::Write64(a, static_cast<uint64_t>(v));
}
template void WriteResolvedFallback<uint8_t>(uint32_t, uint8_t);
template void WriteResolvedFallback<uint16_t>(uint32_t, uint16_t);
template void WriteResolvedFallback<uint32_t>(uint32_t, uint32_t);
template void WriteResolvedFallback<uint64_t>(uint32_t, uint64_t);
void WriteResolvedFallbackFloat32(uint32_t a,double v) { Memory::WriteFloat32(a,v); }
void WriteResolvedFallbackFloat64(uint32_t a,double v) { Memory::WriteFloat64(a,v); }
}

