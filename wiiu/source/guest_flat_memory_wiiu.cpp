#include "guest_flat_memory.h"

#include <algorithm>
#include <cstring>
#include <limits>
#include <new>
#include <stdexcept>
#include <utility>
#include <vector>

namespace GuestFlat
{
namespace
{
constexpr std::uint64_t kAllocationGranularity = 0x10000u;

struct SectionKey
{
    Backing backing = Backing::Owned;
    std::uint32_t ownedBase = 0;

    bool operator==(const SectionKey &other) const noexcept
    {
        return backing == other.backing && ownedBase == other.ownedBase;
    }
};

struct BackingStore
{
    SectionKey key{};
    std::uint64_t requiredSize = 0;
    std::vector<std::uint8_t> bytes;
};

struct MappedRegion
{
    std::uint32_t guestBase = 0;
    std::uint64_t guestSize = 0;
    std::uint64_t sectionOffset = 0;
    std::size_t sectionIndex = 0;
};

std::vector<RegionRequest> g_activeRegions;
std::vector<BackingStore> g_backingStores;
std::vector<MappedRegion> g_mappedRegions;
bool g_initialized = false;

bool SameLayout(const std::vector<RegionRequest> &lhs,
                const std::vector<RegionRequest> &rhs) noexcept
{
    if (lhs.size() != rhs.size()) return false;

    for (std::size_t i = 0; i < lhs.size(); ++i) {
        if (lhs[i].base != rhs[i].base ||
            lhs[i].size != rhs[i].size ||
            lhs[i].backing != rhs[i].backing) {
            return false;
        }
    }
    return true;
}

SectionKey KeyFor(const RegionRequest &region) noexcept
{
    SectionKey key{};
    key.backing = region.backing;
    // Owned regions are independent allocations; physical/cached/uncached
    // MEM1 and MEM2 windows intentionally share their corresponding stores.
    key.ownedBase = region.backing == Backing::Owned ? region.base : 0;
    return key;
}

std::uint64_t SectionOffsetFor(const RegionRequest &region) noexcept
{
    switch (region.backing) {
    case Backing::Mem1:
        // Physical 0x00000000, cached 0x80000000 and uncached 0xC0000000
        // views all fold onto the same 32 MiB physical MEM1 backing.
        return region.base & 0x01FFFFFFu;
    case Backing::Mem2:
        // Physical 0x10000000, cached 0x90000000 and uncached 0xD0000000
        // views all fold onto the same 256 MiB physical MEM2 backing.
        return region.base & 0x0FFFFFFFu;
    case Backing::Owned:
    default:
        return 0;
    }
}

std::uint64_t RoundUp(std::uint64_t value, std::uint64_t alignment) noexcept
{
    return (value + alignment - 1u) & ~(alignment - 1u);
}

void ClearBackingStores() noexcept
{
    for (auto &store : g_backingStores) {
        if (!store.bytes.empty()) {
            std::memset(store.bytes.data(), 0, store.bytes.size());
        }
    }
}
} // namespace

bool IsActive()
{
    return g_initialized;
}

void Initialize(const std::vector<RegionRequest> &regions)
{
    if (g_initialized) {
        if (!SameLayout(g_activeRegions, regions)) {
            throw std::runtime_error(
                "The Wii U guest-memory backend is initialized once per process; "
                "a second Memory::Init requested a different region layout.");
        }
        ClearBackingStores();
        return;
    }

    // Build a complete candidate layout before publishing it. The page table
    // must never observe a partially-created MEM1/MEM2 or overlay allocation.
    std::vector<BackingStore> backingStores;
    std::vector<MappedRegion> mappedRegions;
    std::vector<RegionRequest> activeRegions;

    backingStores.reserve(regions.size());
    mappedRegions.reserve(regions.size());
    activeRegions = regions;

    for (const auto &region : regions) {
        if (region.size == 0) continue;

        const std::uint64_t guestEnd =
            static_cast<std::uint64_t>(region.base) + region.size;
        if (guestEnd > kGuestSpaceSize) {
            throw std::runtime_error(
                "A Wii U guest region wraps the 32-bit guest address space.");
        }

        const SectionKey key = KeyFor(region);
        std::size_t sectionIndex = 0;
        while (sectionIndex < backingStores.size() &&
               !(backingStores[sectionIndex].key == key)) {
            ++sectionIndex;
        }

        if (sectionIndex == backingStores.size()) {
            BackingStore store{};
            store.key = key;
            backingStores.push_back(std::move(store));
        }

        const std::uint64_t sectionOffset = SectionOffsetFor(region);
        const std::uint64_t requiredSize = sectionOffset + region.size;
        if (requiredSize > kGuestSpaceSize ||
            requiredSize > std::numeric_limits<std::size_t>::max()) {
            throw std::runtime_error(
                "A Wii U guest backing-store range exceeds the host addressable size.");
        }

        auto &store = backingStores[sectionIndex];
        store.requiredSize = std::max(store.requiredSize, requiredSize);

        mappedRegions.push_back(MappedRegion{
            region.base, region.size, sectionOffset, sectionIndex
        });
    }

    for (auto &store : backingStores) {
        const std::uint64_t roundedSize =
            RoundUp(store.requiredSize, kAllocationGranularity);
        if (roundedSize > std::numeric_limits<std::size_t>::max()) {
            throw std::runtime_error(
                "A Wii U guest backing store exceeds the host size_t range.");
        }

        try {
            store.bytes.resize(static_cast<std::size_t>(roundedSize), 0);
        } catch (const std::bad_alloc &) {
            throw std::runtime_error(
                "Unable to allocate backing storage for Wii U guest RAM.");
        }
    }

    g_backingStores.swap(backingStores);
    g_mappedRegions.swap(mappedRegions);
    g_activeRegions.swap(activeRegions);
    g_initialized = true;
}

std::uint8_t *HostPointer(std::uint32_t guestAddress)
{
    if (!g_initialized) return nullptr;

    for (const auto &region : g_mappedRegions) {
        if (guestAddress < region.guestBase) continue;

        const std::uint64_t guestOffset =
            static_cast<std::uint64_t>(guestAddress) - region.guestBase;
        if (guestOffset >= region.guestSize) continue;

        const std::uint64_t backingOffset =
            region.sectionOffset + guestOffset;
        auto &store = g_backingStores[region.sectionIndex];
        if (backingOffset >= store.bytes.size()) return nullptr;

        return store.bytes.data() + static_cast<std::size_t>(backingOffset);
    }

    return nullptr;
}

// All translated accesses use Memory::* and its checked/page-table paths on
// Wii U. These APIs remain present for source compatibility with Memory, but
// no VM page protections or fixed-address guest aliases exist on Cafe OS.
void ProtectDeferredRange(std::uint32_t, std::size_t) {}
void UnprotectDeferredRange(std::uint32_t, std::size_t) {}
void RegisterExecutableRange(std::uint32_t, std::uint32_t) {}

FaultCounters Counters()
{
    return {};
}

void LogFaultSummary() noexcept {}

bool HandleAccessViolation(void *, bool) noexcept
{
    return false;
}

} // namespace GuestFlat

