#include "guest_flat_memory_tests.h"

#include "guest_flat_memory.h"

#include <cstdint>
#include <cstring>
#include <vector>

bool RunWiiUGuestFlatSmokeTests()
{
#if !defined(__WIIU__)
    return false;
#else
    using GuestFlat::Backing;
    using GuestFlat::RegionRequest;

    const std::vector<RegionRequest> regions{
        {0x00000000u, 0x01800000u, Backing::Mem1},
        {0x80000000u, 0x01800000u, Backing::Mem1},
        {0xC0000000u, 0x01800000u, Backing::Mem1},
        {0x10000000u, 0x00100000u, Backing::Mem2},
        {0x90000000u, 0x00100000u, Backing::Mem2},
        {0xD0000000u, 0x00100000u, Backing::Mem2},
        {0x81800000u, 0x00001000u, Backing::Owned},
        {0xE0000000u, 0x00101000u, Backing::Owned}
    };

    GuestFlat::Initialize(regions);

    if (!GuestFlat::IsActive() || !GuestFlat::RequiresCheckedAccess()) {
        return false;
    }

    auto *physical = GuestFlat::HostPointer(0x00000100u);
    auto *cached = GuestFlat::HostPointer(0x80000100u);
    auto *uncached = GuestFlat::HostPointer(0xC0000100u);
    auto *overlay = GuestFlat::HostPointer(0x81800000u);
    auto *mem2Physical = GuestFlat::HostPointer(0x10000100u);
    auto *mem2Cached = GuestFlat::HostPointer(0x90000100u);
    auto *mem2Uncached = GuestFlat::HostPointer(0xD0000100u);
    auto *lockedCacheStart = GuestFlat::HostPointer(0xE0000000u);
    auto *lockedCacheEnd = GuestFlat::HostPointer(0xE0100FFCu);

    if (physical == nullptr || cached == nullptr ||
        uncached == nullptr || overlay == nullptr ||
        mem2Physical == nullptr || mem2Cached == nullptr ||
        mem2Uncached == nullptr || lockedCacheStart == nullptr ||
        lockedCacheEnd == nullptr) {
        return false;
    }

    // Physical/cached/uncached GameCube MEM1 views must share exactly the
    // same host backing store on Wii U.
    if (physical != cached || physical != uncached ||
        mem2Physical != mem2Cached || mem2Physical != mem2Uncached) {
        return false;
    }

    const std::uint8_t pattern[8]{
        0x12, 0x34, 0x56, 0x78, 0x9A, 0xBC, 0xDE, 0xF0
    };
    std::memcpy(physical, pattern, sizeof(pattern));

    if (std::memcmp(cached, pattern, sizeof(pattern)) != 0 ||
        std::memcmp(uncached, pattern, sizeof(pattern)) != 0) {
        return false;
    }

    // The runtime's Kamek / DOL overlay is a separately-owned guest region,
    // not part of the 24 MiB physical MEM1 backing store.
    const std::uint8_t mem2Pattern[4]{0xDE, 0xAD, 0xBE, 0xEF};
    std::memcpy(mem2Physical, mem2Pattern, sizeof(mem2Pattern));
    if (std::memcmp(mem2Cached, mem2Pattern, sizeof(mem2Pattern)) != 0 ||
        std::memcmp(mem2Uncached, mem2Pattern, sizeof(mem2Pattern)) != 0) {
        return false;
    }

    std::memset(overlay, 0xA5, 0x1000);
    if (physical[0] != 0x12 || GuestFlat::HostPointer(0x81801000u) != nullptr) {
        return false;
    }

    // The locked-cache window has a full 1 MiB page plus a partial 4 KiB
    // successor page; both must stay bounded and independently addressable.
    lockedCacheStart[0] = 0x5A;
    if (lockedCacheEnd[0] != 0) return false;

    // A physical GameCube address not covered by any requested region must
    // not produce a host pointer.
    if (GuestFlat::HostPointer(0x03000000u) != nullptr) {
        return false;
    }

    return true;
#endif
}

