#include "guest_memory.h"

#include <cstdint>

bool RunWiiUGuestMemorySmokeTests()
{
    WiiUGuestMemory memory;
    if (!memory.Initialize()) return false;

    std::uint32_t read32 = 0;
    std::uint16_t read16 = 0;
    std::uint64_t read64 = 0;

    // A physical write must be visible through both cached and uncached aliases.
    if (!memory.Write32(WiiUGuestMemory::kPhysicalBase + 0x100u, 0x12345678u))
        return false;
    if (!memory.Read32(WiiUGuestMemory::kCachedBase + 0x100u, read32) ||
        read32 != 0x12345678u)
        return false;
    if (!memory.Read32(WiiUGuestMemory::kUncachedBase + 0x100u, read32) ||
        read32 != 0x12345678u)
        return false;

    // Guest RAM is big-endian regardless of the host compiler's defaults.
    if (!memory.Write16(WiiUGuestMemory::kCachedBase + 0x104u, 0xABCDu) ||
        !memory.Read16(WiiUGuestMemory::kPhysicalBase + 0x104u, read16) ||
        read16 != 0xABCDu)
        return false;

    if (!memory.Write64(WiiUGuestMemory::kUncachedBase + 0x108u,
                        0x0123456789ABCDEFull) ||
        !memory.Read64(WiiUGuestMemory::kPhysicalBase + 0x108u, read64) ||
        read64 != 0x0123456789ABCDEFull)
        return false;

    // Reject MMIO, addresses outside the 24 MiB GameCube MEM1 window and
    // accesses that cross its end instead of silently touching host memory.
    if (memory.Resolve(0xCC000000u, 4) != nullptr) return false;
    if (memory.Resolve(WiiUGuestMemory::kCachedBase +
                       WiiUGuestMemory::kMem1Size, 1) != nullptr)
        return false;
    if (memory.Resolve(WiiUGuestMemory::kCachedBase +
                       WiiUGuestMemory::kMem1Size - 2u, 4) != nullptr)
        return false;

    return true;
}

