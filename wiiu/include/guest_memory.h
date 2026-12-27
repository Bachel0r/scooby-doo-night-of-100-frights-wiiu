#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>

// A checked guest-memory backing store for the GameCube MEM1 address window.
// This deliberately does not map guest addresses into the Wii U's native
// address space: Espresso/Cafe OS owns that address space. Callers must
// resolve guest addresses through this interface before accessing guest RAM.
class WiiUGuestMemory final
{
public:
    static constexpr std::uint32_t kMem1Size = 0x01800000u; // 24 MiB
    static constexpr std::uint32_t kPhysicalBase = 0x00000000u;
    static constexpr std::uint32_t kCachedBase = 0x80000000u;
    static constexpr std::uint32_t kUncachedBase = 0xC0000000u;

    WiiUGuestMemory() = default;
    WiiUGuestMemory(const WiiUGuestMemory &) = delete;
    WiiUGuestMemory &operator=(const WiiUGuestMemory &) = delete;

    bool Initialize();
    bool IsInitialized() const noexcept;

    // Resolve an entire contiguous read/write range, or return nullptr when
    // the guest range is unmapped, wraps 32-bit space, or crosses a MEM1 edge.
    std::uint8_t *Resolve(std::uint32_t address, std::size_t length) noexcept;
    const std::uint8_t *Resolve(std::uint32_t address, std::size_t length) const noexcept;

    bool Read8(std::uint32_t address, std::uint8_t &value) const noexcept;
    bool Read16(std::uint32_t address, std::uint16_t &value) const noexcept;
    bool Read32(std::uint32_t address, std::uint32_t &value) const noexcept;
    bool Read64(std::uint32_t address, std::uint64_t &value) const noexcept;

    bool Write8(std::uint32_t address, std::uint8_t value) noexcept;
    bool Write16(std::uint32_t address, std::uint16_t value) noexcept;
    bool Write32(std::uint32_t address, std::uint32_t value) noexcept;
    bool Write64(std::uint32_t address, std::uint64_t value) noexcept;

private:
    static bool DecodeMem1Offset(std::uint32_t address, std::size_t length,
                                 std::uint32_t &offset) noexcept;

    std::unique_ptr<std::uint8_t[]> mem1_;
};

