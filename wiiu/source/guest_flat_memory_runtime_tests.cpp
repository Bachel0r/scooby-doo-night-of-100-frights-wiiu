#include "guest_flat_memory_runtime_tests.h"

#include "memory_access.h"
#include "memory.h"

#include <cstdint>

namespace {
bool MaterializeDeferredRead(void* user) {
    if (user == nullptr) return false;
    const auto value = *static_cast<const uint32_t*>(user);
    Memory::Write32(0x80000130u, value);
    return true;
}
}

bool RunWiiUGuestFlatRuntimeSmokeTests()
{
#if !defined(__WIIU__)
    return false;
#else
    if (!GuestFlat::RequiresCheckedAccess()) {
        return false;
    }

    // The GameCube and Wii U are both big-endian. The translated guest scalar
    // access layer must not byte-swap native big-endian host values.
    if (MemoryInline::MaybeByteSwap<std::uint16_t>(0x1234u) != 0x1234u) {
        return false;
    }
    if (MemoryInline::MaybeByteSwap<std::uint32_t>(0x12345678u) != 0x12345678u) {
        return false;
    }
    if (MemoryInline::MaybeByteSwap<std::uint64_t>(0x0123456789ABCDEFull) !=
        0x0123456789ABCDEFull) {
        return false;
    }

    // Exercise the actual public Memory API over the same region layout
    // initialized by RunWiiUGuestFlatSmokeTests. This catches a backend that
    // works in isolation but is not connected to Memory::Init/Read/Write.
    Memory::Config config;
    config.regions.push_back({"MEM1_PHYS", 0x00000000u, 0x01800000u});
    config.regions.push_back({"MEM1", 0x80000000u, 0x01800000u});
    config.regions.push_back({"MEM1_UNCACHED", 0xC0000000u, 0x01800000u});
    config.regions.push_back({"MEM2_PHYS", 0x10000000u, 0x00100000u});
    config.regions.push_back({"MEM2", 0x90000000u, 0x00100000u});
    config.regions.push_back({"MEM2_UNCACHED", 0xD0000000u, 0x00100000u});
    config.regions.push_back({"OVERLAY", 0x81800000u, 0x00001000u});
    config.regions.push_back({"LOCKED_CACHE", 0xE0000000u, 0x00101000u});
    try {
        Memory::Init(config);
        Memory::Write32(0x80000120u, 0x12345678u);
        if (Memory::Read32(0x00000120u) != 0x12345678u) return false;
        if (Memory::Read32(0xC0000120u) != 0x12345678u) return false;
        Memory::Write16(0xC0000124u, 0xABCDu);
        if (Memory::Read16(0x80000124u) != 0xABCDu) return false;
        Memory::Write32(0x90000120u, 0xCAFEBABEu);
        if (Memory::Read32(0x10000120u) != 0xCAFEBABEu) return false;
        if (Memory::Read32(0xD0000120u) != 0xCAFEBABEu) return false;
        Memory::Write16(0xD0000124u, 0xBEEFu);
        if (Memory::Read16(0x90000124u) != 0xBEEFu) return false;

        // Translator-proven RAM stores use a faster API on desktop. Cafe OS
        // has no fixed 4 GiB guest view, so every variant must fall back to
        // the checked Memory backend instead of dereferencing guest address
        // zero plus the emulated address. Exercise the real startup stack
        // range as well as all scalar variants.
        MemoryInline::FlatWriteRam32(0x816FFFF0u, 0x13579BDFu);
        if (Memory::Read32(0x816FFFF0u) != 0x13579BDFu) return false;
        MemoryInline::FlatWriteRam8(0x80000160u, 0x5Au);
        if (Memory::Read8(0x80000160u) != 0x5Au) return false;
        MemoryInline::FlatWriteRam16(0x80000162u, 0xA55Au);
        if (Memory::Read16(0x80000162u) != 0xA55Au) return false;
        MemoryInline::FlatWriteRamFloat32(0x80000164u, 2.5);
        if (Memory::ReadFloat32(0x80000164u) != 2.5f) return false;
        MemoryInline::FlatWriteRamFloat64(0x80000168u, -42.75);
        if (Memory::ReadFloat64(0x80000168u) != -42.75) return false;

        // The Broadway locked-cache area spans a full 1 MiB page and a
        // partial 4 KiB successor page. The final word must remain in bounds.
        Memory::Write32(0xE0000000u, 0x0BADF00Du);
        if (Memory::Read32(0xE0000000u) != 0x0BADF00Du) return false;
        Memory::Write32(0xE0100FFCu, 0xFEEDC0DEu);
        if (Memory::Read32(0xE0100FFCu) != 0xFEEDC0DEu) return false;
        if (Memory::Contains(0xE0100FFEu, 4)) return false;

        // Float stores must preserve the guest IEEE-754 representation and
        // use the PPC single-precision narrowing path.
        Memory::WriteFloat32(0x80000140u, 1.5);
        if (Memory::Read32(0x80000140u) != 0x3FC00000u) return false;
        if (Memory::ReadFloat32(0x80000140u) != 1.5f) return false;
        Memory::WriteFloat64(0x80000148u, -123.25);
        if (Memory::ReadFloat64(0x80000148u) != -123.25) return false;

        if (Memory::GetPointer(0x80000120u, 4) == nullptr) return false;
        if (Memory::Contains(0x80000120u, 4) != true) return false;
        if (Memory::Contains(0x817FFFFEu, 4) != false) return false;
        if (Memory::Contains(0xCC000000u, 4) != false) return false;

        // Deferred reads must materialize their data before the first guest
        // load. The callback writes through the public Memory API after its
        // own registration has been removed, proving there is no recursion.
        const uint32_t deferredValue = 0xD3FEA55Au;
        const uint64_t deferredToken = Memory::RegisterDeferredRead(
            0x80000130u, sizeof(uint32_t), MaterializeDeferredRead,
            const_cast<uint32_t*>(&deferredValue));
        if (deferredToken == 0) return false;
        if (Memory::Read32(0x80000130u) != deferredValue) return false;

        Memory::ClearDeferredReads();
        if (Memory::Read32(0x80000130u) != deferredValue) return false;

        // The first 64 KiB of the GameCube CC/CD register mirrors are kept in
        // a big-endian register file. Both mirrors must observe the same bytes.
        if (Memory::Read32(0xCC00302Cu) != 0x246500B1u) return false;
        Memory::Write32(0xCC000100u, 0x12345678u);
        if (Memory::Read32(0xCD000100u) != 0x12345678u) return false;
        Memory::Write16(0xCD000104u, 0xA55Au);
        if (Memory::Read16(0xCC000104u) != 0xA55Au) return false;
    } catch (...) {
        return false;
    }
    return true;
#endif
}

