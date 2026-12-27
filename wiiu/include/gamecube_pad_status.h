#pragma once

#include <cstddef>
#include <cstdint>

// Wii U-side ABI mirror of the GameCube PADStatus consumed by the translated
// game. Keep this independent of the upstream PC header: that header enables
// TARGET_PC-only BOOL fields and changes the structure layout.
struct GameCubePadStatus
{
    std::uint16_t button;
    std::int8_t stickX;
    std::int8_t stickY;
    std::int8_t substickX;
    std::int8_t substickY;
    union
    {
        std::uint8_t triggerLeft;
        std::uint8_t triggerL;
    };
    union
    {
        std::uint8_t triggerRight;
        std::uint8_t triggerR;
    };
    std::uint8_t analogA;
    std::uint8_t analogB;
    std::int8_t err;
};

constexpr std::int8_t GC_PAD_ERR_NONE = 0;
constexpr std::int8_t GC_PAD_ERR_NO_CONTROLLER = -1;

constexpr std::uint16_t GC_PAD_BUTTON_LEFT  = 0x0001;
constexpr std::uint16_t GC_PAD_BUTTON_RIGHT = 0x0002;
constexpr std::uint16_t GC_PAD_BUTTON_DOWN  = 0x0004;
constexpr std::uint16_t GC_PAD_BUTTON_UP    = 0x0008;
constexpr std::uint16_t GC_PAD_TRIGGER_Z    = 0x0010;
constexpr std::uint16_t GC_PAD_TRIGGER_R    = 0x0020;
constexpr std::uint16_t GC_PAD_TRIGGER_L    = 0x0040;
constexpr std::uint16_t GC_PAD_BUTTON_A     = 0x0100;
constexpr std::uint16_t GC_PAD_BUTTON_B     = 0x0200;
constexpr std::uint16_t GC_PAD_BUTTON_X     = 0x0400;
constexpr std::uint16_t GC_PAD_BUTTON_Y     = 0x0800;
constexpr std::uint16_t GC_PAD_BUTTON_START = 0x1000;

static_assert(offsetof(GameCubePadStatus, button) == 0x00);
static_assert(offsetof(GameCubePadStatus, stickX) == 0x02);
static_assert(offsetof(GameCubePadStatus, stickY) == 0x03);
static_assert(offsetof(GameCubePadStatus, substickX) == 0x04);
static_assert(offsetof(GameCubePadStatus, substickY) == 0x05);
static_assert(offsetof(GameCubePadStatus, triggerLeft) == 0x06);
static_assert(offsetof(GameCubePadStatus, triggerRight) == 0x07);
static_assert(offsetof(GameCubePadStatus, analogA) == 0x08);
static_assert(offsetof(GameCubePadStatus, analogB) == 0x09);
static_assert(offsetof(GameCubePadStatus, err) == 0x0A);
static_assert(sizeof(GameCubePadStatus) == 0x0C,
              "GameCube PADStatus ABI mirror must remain 12 bytes");

