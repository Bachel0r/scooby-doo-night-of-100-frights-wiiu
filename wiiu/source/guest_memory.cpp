#include "guest_memory.h"

#include <cstring>
#include <limits>
#include <new>

bool WiiUGuestMemory::Initialize()
{
    if (mem1_) {
        std::memset(mem1_.get(), 0, kMem1Size);
        return true;
    }

    mem1_.reset(new (std::nothrow) std::uint8_t[kMem1Size]);
    if (!mem1_) {
        return false;
    }

    std::memset(mem1_.get(), 0, kMem1Size);
    return true;
}

bool WiiUGuestMemory::IsInitialized() const noexcept
{
    return static_cast<bool>(mem1_);
}

bool WiiUGuestMemory::DecodeMem1Offset(std::uint32_t address, std::size_t length,
                                       std::uint32_t &offset) noexcept
{
    if (length == 0 || length > kMem1Size) {
        return false;
    }

    std::uint32_t base = 0;
    if (address < kMem1Size) {
        base = kPhysicalBase;
    } else if (address >= kCachedBase &&
               address - kCachedBase < kMem1Size) {
        base = kCachedBase;
    } else if (address >= kUncachedBase &&
               address - kUncachedBase < kMem1Size) {
        base = kUncachedBase;
    } else {
        return false;
    }

    const std::uint32_t relative = address - base;
    if (relative >= kMem1Size ||
        length > static_cast<std::size_t>(kMem1Size - relative)) {
        return false;
    }

    offset = relative;
    return true;
}

std::uint8_t *WiiUGuestMemory::Resolve(std::uint32_t address,
                                       std::size_t length) noexcept
{
    if (!mem1_) {
        return nullptr;
    }

    std::uint32_t offset = 0;
    if (!DecodeMem1Offset(address, length, offset)) {
        return nullptr;
    }
    return mem1_.get() + offset;
}

const std::uint8_t *WiiUGuestMemory::Resolve(std::uint32_t address,
                                             std::size_t length) const noexcept
{
    if (!mem1_) {
        return nullptr;
    }

    std::uint32_t offset = 0;
    if (!DecodeMem1Offset(address, length, offset)) {
        return nullptr;
    }
    return mem1_.get() + offset;
}

bool WiiUGuestMemory::Read8(std::uint32_t address, std::uint8_t &value) const noexcept
{
    const auto *p = Resolve(address, 1);
    if (!p) return false;
    value = p[0];
    return true;
}

bool WiiUGuestMemory::Read16(std::uint32_t address, std::uint16_t &value) const noexcept
{
    const auto *p = Resolve(address, 2);
    if (!p) return false;
    value = (static_cast<std::uint16_t>(p[0]) << 8) |
            static_cast<std::uint16_t>(p[1]);
    return true;
}

bool WiiUGuestMemory::Read32(std::uint32_t address, std::uint32_t &value) const noexcept
{
    const auto *p = Resolve(address, 4);
    if (!p) return false;
    value = (static_cast<std::uint32_t>(p[0]) << 24) |
            (static_cast<std::uint32_t>(p[1]) << 16) |
            (static_cast<std::uint32_t>(p[2]) << 8) |
            static_cast<std::uint32_t>(p[3]);
    return true;
}

bool WiiUGuestMemory::Read64(std::uint32_t address, std::uint64_t &value) const noexcept
{
    const auto *p = Resolve(address, 8);
    if (!p) return false;
    value = 0;
    for (unsigned i = 0; i < 8; ++i) {
        value = (value << 8) | p[i];
    }
    return true;
}

bool WiiUGuestMemory::Write8(std::uint32_t address, std::uint8_t value) noexcept
{
    auto *p = Resolve(address, 1);
    if (!p) return false;
    p[0] = value;
    return true;
}

bool WiiUGuestMemory::Write16(std::uint32_t address, std::uint16_t value) noexcept
{
    auto *p = Resolve(address, 2);
    if (!p) return false;
    p[0] = static_cast<std::uint8_t>(value >> 8);
    p[1] = static_cast<std::uint8_t>(value);
    return true;
}

bool WiiUGuestMemory::Write32(std::uint32_t address, std::uint32_t value) noexcept
{
    auto *p = Resolve(address, 4);
    if (!p) return false;
    p[0] = static_cast<std::uint8_t>(value >> 24);
    p[1] = static_cast<std::uint8_t>(value >> 16);
    p[2] = static_cast<std::uint8_t>(value >> 8);
    p[3] = static_cast<std::uint8_t>(value);
    return true;
}

bool WiiUGuestMemory::Write64(std::uint32_t address, std::uint64_t value) noexcept
{
    auto *p = Resolve(address, 8);
    if (!p) return false;
    for (unsigned i = 0; i < 8; ++i) {
        p[i] = static_cast<std::uint8_t>(value >> (56u - (i * 8u)));
    }
    return true;
}

