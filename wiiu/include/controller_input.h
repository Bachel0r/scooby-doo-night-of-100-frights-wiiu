#pragma once

#include <cstddef>
#include <cstdint>

#include "gamecube_pad_status.h"

namespace ControllerInput
{
constexpr unsigned kPortCount = 4;

enum Button : std::uint32_t
{
    BUTTON_A      = 1u << 0,
    BUTTON_B      = 1u << 1,
    BUTTON_X      = 1u << 2,
    BUTTON_Y      = 1u << 3,
    BUTTON_START  = 1u << 4,
    BUTTON_UP     = 1u << 5,
    BUTTON_DOWN   = 1u << 6,
    BUTTON_LEFT   = 1u << 7,
    BUTTON_RIGHT  = 1u << 8,
    BUTTON_L      = 1u << 9,
    BUTTON_R      = 1u << 10,
    BUTTON_Z      = 1u << 11,
    // The two back buttons of a Wii U controller one by one (both also set BUTTON_Z).
    BUTTON_ZL     = 1u << 12,
    BUTTON_ZR     = 1u << 13,
};

enum class Source : std::uint8_t
{
    None,
    GamePad,
    WiiRemote,
    Nunchuk,
    ClassicController,
    ProControllerOrHIDVirtual,
    GameCubeAdapter,
};

struct PadState
{
    bool connected = false;
    Source source = Source::None;
    std::uint8_t sourceChannel = 0;
    std::uint32_t buttons = 0;
    float stickX = 0.0f;
    float stickY = 0.0f;
    float substickX = 0.0f;
    float substickY = 0.0f;
    float triggerL = 0.0f;
    float triggerR = 0.0f;
    // Wii Remote pointing at the screen: -1 to 1 from left to right and top to bottom.
    bool pointing = false;
    float pointX = 0.0f;
    float pointY = 0.0f;
};

bool Initialize();
void Shutdown();
void Poll();
bool ControlMotor(unsigned port, std::uint32_t command);
const PadState &GetPort(unsigned port);
GameCubePadStatus ToGameCubePadStatus(const PadState &state);
void CopyToGameCubePadStatuses(GameCubePadStatus *destination, std::size_t count);
const char *SourceName(Source source);
bool IsNativeAdapterBackendAvailable();

// Deterministic mapping tests. These run without physical controllers.
bool RunSmokeTests();
} // namespace ControllerInput

