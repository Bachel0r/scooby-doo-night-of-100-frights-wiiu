#include "runtime_pad_bridge.h"
#include "controller_input.h"

#include <cstdint>

// Minimal GameCube PAD HLE for the native Wii U backend. These symbols match
// the Dolphin PAD API consumed by the translated game. The PC SDL PAD module
// is deliberately not part of the Wii U build.
extern "C" {

BOOL PADInit()
{
    return ControllerInput::Initialize() ? 1 : 0;
}

u32 PADRead(PADStatus *status)
{
    return WiiUControllerInput_ReadPad(status);
}

BOOL PADReset(u32)
{
    return 1;
}

BOOL PADRecalibrate(u32)
{
    return 1;
}

void PADControlMotor(u32 channel, u32 command)
{
    WiiUControllerInput_ControlMotor(static_cast<std::int32_t>(channel), command);
}

void PADControlAllMotors(const u32 *commands)
{
    if (commands == nullptr) return;
    for (u32 channel = 0; channel < PAD_CHANMAX; ++channel) {
        PADControlMotor(channel, commands[channel]);
    }
}

void PADSetSpec(u32) {}
void PADSetAnalogMode(u32) {}

void PADClamp(PADStatus *status)
{
    if (status == nullptr) return;
    for (u32 channel = 0; channel < PAD_CHANMAX; ++channel) {
        PADClampCircle(&status[channel]);
    }
}

void PADClampCircle(PADStatus *status)
{
    if (status == nullptr) return;
    // The fields are signed 8-bit values already; keep trigger travel intact.
    if (status->stickX == -128) status->stickX = -127;
    if (status->stickY == -128) status->stickY = -127;
    if (status->substickX == -128) status->substickX = -127;
    if (status->substickY == -128) status->substickY = -127;
}

} // extern "C"

