#pragma once

#include <cstdint>

// The upstream Dolphin headers only define BOOL for TARGET_PC. The Wii U
// target uses the same 32-bit BOOL ABI for the GameCube PAD declarations.
#ifndef TARGET_PC
typedef int BOOL;
#endif

#include <dolphin/pad.h>

// Stable C ABI between the native Wii U controller backend and the translated
// GameCube PAD HLE. The runtime can call these without depending on Cafe OS
// controller structures or the diagnostics UI.
extern "C" {
uint32_t WiiUControllerInput_ReadPad(PADStatus *statuses);
void WiiUControllerInput_ControlMotor(int32_t channel, uint32_t command);
}

