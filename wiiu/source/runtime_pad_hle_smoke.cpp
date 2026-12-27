#include "memory.h"

#include <cstdint>

extern "C" std::uint32_t PAD__Init_HLE();
extern "C" std::uint32_t PAD__Read_HLE(std::uint32_t statusPtr);

// Exercise the translated runtime's real PAD HLE against Cafe OS input and
// the real runtime Memory API. This deliberately uses synthetic guest RAM and
// does not require generated game code or copyrighted input data.
bool RunWiiURuntimePadHleSmokeTest()
{
#if !defined(__WIIU__)
    return false;
#else
    if (PAD__Init_HLE() == 0) {
        return false;
    }
    if (PAD__Read_HLE(0) != 0) {
        return false;
    }

    constexpr std::uint32_t kGuestStatusBase = 0x80000200u;
    constexpr std::uint32_t kGuestStatusSize = 0x0Cu;
    for (std::uint32_t port = 0; port < 4; ++port) {
        const std::uint32_t status = kGuestStatusBase + port * kGuestStatusSize;
        Memory::Write8(status + 0x0Au, 0x55u);
        Memory::Write8(status + 0x0Bu, 0xA5u);
    }

    const std::uint32_t rumbleMask = PAD__Read_HLE(kGuestStatusBase);
    for (std::uint32_t port = 0; port < 4; ++port) {
        const std::uint32_t status = kGuestStatusBase + port * kGuestStatusSize;
        const auto error = static_cast<std::int8_t>(Memory::Read8(status + 0x0Au));
        if (error != 0 && error != -1) {
            return false;
        }

        const bool connected = error == 0;
        const bool reportedInMask = (rumbleMask & (0x80000000u >> port)) != 0;
        if (connected != reportedInMask || Memory::Read8(status + 0x0Bu) != 0) {
            return false;
        }
    }

    // The HLE must convert an unmapped guest pointer into a safe failure.
    return PAD__Read_HLE(0x817FFFFFu) == 0;
#endif
}

