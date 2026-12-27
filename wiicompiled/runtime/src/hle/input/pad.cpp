#if defined(__WIIU__)
// The GameCube PAD ABI uses BOOL in its declarations; Cafe OS builds do not
// define the PC-only compatibility typedef from dolphin/types.h.
using BOOL = int;
#endif

#include "hle_stubs.h"
#include "memory.h"
#include "hle/controller_status_contract.h"
#include "input_bindings.h"
#include "wii_remote_input.h"
#include "runtime_log.h"

#if !defined(__WIIU__)
#include <aurora/aurora.h>
#include <SDL3/SDL_gamepad.h>
#else
#include "controller_input.h"
#endif

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdint>
#include <cstdlib>
#include <cstring>

#if !defined(__WIIU__)
#include <SDL3/SDL_gamepad.h>
#endif
#if defined(__WIIU__)
// The GameCube PAD ABI uses BOOL in its declarations; Cafe OS builds do not
// define the PC-only compatibility typedef from dolphin/types.h.
using BOOL = int;
#endif
#include <dolphin/pad.h>
#if defined(__WIIU__)
extern "C" uint32_t WiiUControllerInput_ReadPad(PADStatus* statuses);
extern "C" void OS_HLE_ServiceAsyncInterrupts() __attribute__((weak));
extern "C" volatile uint32_t g_wiiuDiag[8] __attribute__((weak));
extern "C" void WiiUControllerInput_ControlMotor(int32_t channel, uint32_t command);
#endif

namespace {

std::atomic<bool> g_rumbleEnabled{true};

#if !defined(__WIIU__)
bool NativeButtonHeld(SDL_Gamepad* gamepad, uint32_t nativeButton) {
    if (gamepad == nullptr || nativeButton == PAD_NATIVE_BUTTON_INVALID ||
        nativeButton >= SDL_GAMEPAD_BUTTON_COUNT) {
        return false;
    }
    return SDL_GetGamepadButton(gamepad, static_cast<SDL_GamepadButton>(nativeButton));
}

// A digital button bound to L or R has no analog travel of its own. On real
// hardware the click only engages at full depression, so report a full pull.
void FillTriggersHeldByButtons(PADStatus* statuses) {
    if (InputBindings::InputBlocked()) {
        return;
    }
    for (uint32_t port = 0; port < PAD_CHANMAX; ++port) {
        if (statuses[port].err != PAD_ERR_NONE) {
            continue;
        }
        const s32 index = PADGetIndexForPort(port);
        if (index < 0) {
            continue;
        }
        SDL_Gamepad* gamepad = PADGetSDLGamepadForIndex(static_cast<u32>(index));
        if (gamepad == nullptr) {
            continue;
        }
        const auto scan = [&](PADButtonMapping* mappings, u32 count) {
            if (mappings == nullptr) {
                return;
            }
            for (u32 i = 0; i < count; ++i) {
                const PADButtonMapping& mapping = mappings[i];
                if (mapping.padButton != PAD_TRIGGER_L && mapping.padButton != PAD_TRIGGER_R) {
                    continue;
                }
                if (!NativeButtonHeld(gamepad, mapping.nativeButton)) {
                    continue;
                }
                if (mapping.padButton == PAD_TRIGGER_L) {
                    statuses[port].triggerLeft = 255;
                } else {
                    statuses[port].triggerRight = 255;
                }
            }
        };
        u32 count = 0;
        scan(PADGetButtonMappings(port, &count), count);
        count = 0;
        scan(PADGetAltButtonMappings(port, &count), count);
    }
}

#endif

void WritePadStatus(uint32_t base, const PADStatus& status) {
    const auto guestStatus = PadStatusContract::Encode({
        status.button,
        status.stickX,
        status.stickY,
        status.substickX,
        status.substickY,
        status.triggerL,
        status.triggerR,
        status.analogA,
        status.analogB,
        status.err,
    });
    uint8_t* dst = Memory::GetPointer(base, guestStatus.size());
    std::memcpy(dst, guestStatus.data(), guestStatus.size());
}

} // namespace

extern "C" void PAD_HLE_SetRumbleEnabled(bool enabled)
{
    g_rumbleEnabled.store(enabled, std::memory_order_relaxed);
}

extern "C" uint32_t PAD__Init_HLE()
{
#if defined(__WIIU__)
    return ControllerInput::Initialize() ? 1u : 0u;
#else
    return PADInit() ? 1u : 0u;
#endif
}
// Scooby-Doo! Night of 100 Frights (GameCube): PADInit is the game's pad API.
PPC_NATIVE_OVERRIDE(800012CC, PAD__Init_HLE, uint32_t, (), ());

#if defined(__WIIU__)
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <coreinit/time.h>
// Test-run pad script: pad_script.txt in the app folder, one line of
// "startMs:BUTTONS:durationMs,..." (milliseconds since the first PADRead) and BUTTONS
// joins A B X Y Z START UP DOWN LEFT RIGHT SUP SDOWN SLEFT SRIGHT (S* = main stick) with '+'.
// It lets an automated run reach gameplay without anyone touching the emulator window.
namespace {
extern "C" volatile uint32_t g_wiiuScriptButtons;  // the script's buttons as on a Wii U controller (WiiUGameButtons)
struct PadScriptEvent { uint32_t start, end; uint16_t buttons; int8_t sx, sy; uint32_t wiiu, point; };
extern "C" volatile uint32_t g_wiiuScriptPointer;
struct PadScript { PadScriptEvent ev[64]; uint32_t n = 0; bool loaded = false; };
PadScript& LoadPadScript() {
    static PadScript script;
    if (script.loaded) return script;
    script.loaded = true;
    std::FILE* f = std::fopen("/vol/external01/wiiu/apps/scooby_refrightened_wiiu/pad_script.txt", "rb");
    if (!f) return script;
    char text[2048]{};
    const size_t len = std::fread(text, 1, sizeof(text) - 1, f);
    std::fclose(f);
    text[len] = 0;
    char* save = nullptr;
    for (char* item = strtok_r(text, ",\r\n", &save); item && script.n < 64; item = strtok_r(nullptr, ",\r\n", &save)) {
        char* c1 = std::strchr(item, ':');
        if (!c1) continue;
        *c1 = 0;
        char* c2 = std::strchr(c1 + 1, ':');
        if (c2) *c2 = 0;
        PadScriptEvent e{};
        e.start = static_cast<uint32_t>(std::strtoul(item, nullptr, 10));
        e.end = e.start + (c2 ? static_cast<uint32_t>(std::strtoul(c2 + 1, nullptr, 10)) : 150u);
        char* bsave = nullptr;
        for (char* b = strtok_r(c1 + 1, "+", &bsave); b; b = strtok_r(nullptr, "+", &bsave)) {
            using namespace ControllerInput;
            static const struct { const char* name; uint32_t bits; } kWiiU[] = {{"A", BUTTON_A}, {"B", BUTTON_B},
                {"X", BUTTON_X}, {"Y", BUTTON_Y}, {"L", BUTTON_L}, {"R", BUTTON_R}, {"ZL", BUTTON_Z | BUTTON_ZL}, {"ZR", BUTTON_Z | BUTTON_ZR},
                {"UP", BUTTON_UP}, {"DOWN", BUTTON_DOWN}, {"LEFT", BUTTON_LEFT}, {"RIGHT", BUTTON_RIGHT}};
            for (const auto& w : kWiiU) if (!std::strcmp(b, w.name)) e.wiiu |= w.bits;
            if (b[0] == 'P' && b[1] >= '0' && b[1] <= '9') e.point = static_cast<uint32_t>(std::strtoul(b + 1, nullptr, 10));  // P160080: point at x 160, y 80
            if (!std::strcmp(b, "A")) e.buttons |= PAD_BUTTON_A;
            else if (!std::strcmp(b, "B")) e.buttons |= PAD_BUTTON_B;
            else if (!std::strcmp(b, "X")) e.buttons |= PAD_BUTTON_X;
            else if (!std::strcmp(b, "Y")) e.buttons |= PAD_BUTTON_Y;
            else if (!std::strcmp(b, "Z")) e.buttons |= PAD_TRIGGER_Z;
            else if (!std::strcmp(b, "START")) e.buttons |= PAD_BUTTON_START;
            else if (!std::strcmp(b, "UP")) e.buttons |= PAD_BUTTON_UP;
            else if (!std::strcmp(b, "DOWN")) e.buttons |= PAD_BUTTON_DOWN;
            else if (!std::strcmp(b, "LEFT")) e.buttons |= PAD_BUTTON_LEFT;
            else if (!std::strcmp(b, "RIGHT")) e.buttons |= PAD_BUTTON_RIGHT;
            else if (!std::strcmp(b, "SUP")) e.sy = 100;
            else if (!std::strcmp(b, "SDOWN")) e.sy = -100;
            else if (!std::strcmp(b, "SLEFT")) e.sx = -100;
            else if (!std::strcmp(b, "SRIGHT")) e.sx = 100;
        }
        script.ev[script.n++] = e;
    }
    RT_LOGF(RT_TAG_OS, "[pad] pad_script.txt: %u event(s)\n", script.n);
    return script;
}
void ApplyPadScript(PADStatus& status) {
    // Milliseconds since the first PADRead, so the timing does not depend on frame rate.
    static OSTime first = 0;
    if (first == 0) first = OSGetTime();
    const uint32_t now = static_cast<uint32_t>(OSTicksToMilliseconds(OSGetTime() - first));
    const PadScript& script = LoadPadScript();
    uint32_t wiiu = 0, point = 0;
    for (uint32_t i = 0; i < script.n; ++i) {
        const PadScriptEvent& e = script.ev[i];
        if (now < e.start || now >= e.end) continue;
        status.err = PAD_ERR_NONE;
        status.button |= e.buttons;
        wiiu |= e.wiiu;
        if (e.point) point = e.point;
        if (e.sx) status.stickX = e.sx;
        if (e.sy) status.stickY = e.sy;
    }
    g_wiiuScriptButtons = wiiu;
    g_wiiuScriptPointer = point;
}

extern "C" bool WiiUWaitForController();  // controller_input.cpp
// The text boxes' "PRESS (A) TO CONTINUE" (mnu4.HIP, in memory all the time). With the Wii U layout the game's A is
// on B, but A turns the page too (WiiUTextBoxPress), and A is what started the conversation: name the game's X
// there, which is shown as A. Every other layout gets the game's own text back.
extern "C" volatile uint32_t g_wiiuIconLayout;
void UpdateContinueText() {
    constexpr uint32_t kWords[4] = {0x50524553u, 0x53202444u, 0x23244320u, 0x544F2043u};  // "PRESS $D#$C TO C"
    constexpr uint32_t kWithX = 0x7E244320u, kFrom = 0x80300000u, kTo = 0x81700000u;
    static uint32_t text = 0, searchedScene = 0;
    const auto matches = [&](const uint32_t* w) {
        return w[0] == kWords[0] && w[1] == kWords[1] && (w[2] == kWords[2] || w[2] == kWithX) && w[3] == kWords[3];
    };
    const auto* ram = reinterpret_cast<const uint32_t*>(Memory::GetPointer(kFrom, kTo - kFrom));
    if (ram == nullptr) return;
    if (text != 0 && !matches(ram + (text - kFrom) / 4u)) text = 0;
    if (text == 0) {
        const uint32_t scene = Memory::Read32(0x80245CF4u);  // look once per level
        if (g_wiiuIconLayout != 2u || scene == searchedScene) return;
        searchedScene = scene;
        for (uint32_t i = 0; i + 4u <= (kTo - kFrom) / 4u && text == 0; ++i)
            if (ram[i] == kWords[0] && matches(ram + i)) text = kFrom + i * 4u;
        RT_LOGF(RT_TAG_OS, "[pad] continue text at %08X\n", text);
        if (text == 0) return;
    }
    const uint32_t want = g_wiiuIconLayout == 2u ? kWithX : kWords[2];
    if (Memory::Read32(text + 8u) != want) Memory::Write32(text + 8u, want);
}
} // namespace
#endif

// PADRead: gathers every GameCube pad source for the frame and writes the statuses to guest memory.
extern "C" uint32_t PAD__Read_HLE(uint32_t statusPtr)
{
    if (statusPtr == 0) {
        return 0;
    }

    PADStatus statuses[PAD_CHANMAX]{};
#if defined(__WIIU__)
    if (g_wiiuDiag) ++g_wiiuDiag[5];
    if (OS_HLE_ServiceAsyncInterrupts) OS_HLE_ServiceAsyncInterrupts();
    uint32_t rumbleMask = WiiUControllerInput_ReadPad(statuses);
    if (WiiUWaitForController()) { for (auto& s : statuses) { const int8_t err = s.err; s = {}; s.err = err; } }
    ApplyPadScript(statuses[0]);
    UpdateContinueText();
#else
    // Keep looking for a Bluetooth Wii Remote that dropped out (or was turned on late).
    WiiRemoteInput::Poll();
    uint32_t rumbleMask = PADRead(statuses);
    // Wii Remotes reach the game through KPAD, not as GameCube pads. This also
    // applies while input is blocked (overlay open) so the port does not flip
    // between "connected" and "no controller" every time the overlay toggles.
    WiiRemoteInput::HideRemotesFromPad(statuses, PAD_CHANMAX);

    // On-screen button prompts follow the first connected controller (UserData/button_icons, tools/make-button-icons.py).
    if (static unsigned n = 0; n++ % 30 == 0) {
        int count = 0, style = -1;
        if (SDL_JoystickID* ids = SDL_GetGamepads(&count)) {
            if (count > 0) switch (SDL_GetGamepadTypeForID(ids[0])) {
                case SDL_GAMEPAD_TYPE_UNKNOWN: break;
                case SDL_GAMEPAD_TYPE_PS3: case SDL_GAMEPAD_TYPE_PS4: case SDL_GAMEPAD_TYPE_PS5: style = 1; break;
                case SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_PRO: case SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_LEFT:
                case SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_RIGHT: case SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_PAIR: style = 2; break;
                default: style = 0; break;
            }
            SDL_free(ids);
        }
        aurora_set_button_icon_style(style);
    }
    FillTriggersHeldByButtons(statuses);
    InputBindings::Apply(statuses);
    if (uint16_t scripted = 0; WiiRemoteInput::ScriptedPadButtons(scripted)) {
        statuses[0].err = PAD_ERR_NONE;
        statuses[0].button |= scripted;
        if (scripted) { static int n = 0; if (n++ < 5) RT_LOGF(RT_TAG_OS, "[pad] PADRead scripted buttons 0x%04X\n", scripted); }
    }

#endif

    try {
        for (uint32_t i = 0; i < PAD_CHANMAX; ++i) {
            WritePadStatus(statusPtr + static_cast<uint32_t>(i * PadStatusContract::kGuestStatusSize),
                           statuses[i]);
        }
    } catch (const Memory::AccessViolation&) {
        return 0;
    }

    return rumbleMask;
}
// Scooby-Doo! Night of 100 Frights (GameCube): PADRead is the game's pad API.
PPC_NATIVE_OVERRIDE(8010CEE0, PAD__Read_HLE, uint32_t, (uint32_t statusPtr), (statusPtr));

extern "C" uint32_t PAD__Reset_HLE(uint32_t mask)
{
#if defined(__WIIU__)
    (void)mask;
    return 1u;
#else
    return PADReset(mask) ? 1u : 0u;
#endif
}
// Scooby-Doo! Night of 100 Frights (GameCube): PADReset is the game's pad API.
PPC_NATIVE_OVERRIDE(8010CACC, PAD__Reset_HLE, uint32_t, (uint32_t mask), (mask));

extern "C" uint32_t PAD__Recalibrate_HLE(uint32_t mask)
{
#if defined(__WIIU__)
    (void)mask;
    return 1u;
#else
    return PADRecalibrate(mask) ? 1u : 0u;
#endif
}
// Scooby-Doo! Night of 100 Frights (GameCube): PADRecalibrate is the game's pad API.
PPC_NATIVE_OVERRIDE(8010CBCC, PAD__Recalibrate_HLE, uint32_t, (uint32_t mask), (mask));

extern "C" void PAD__ControlMotor_HLE(int32_t chan, uint32_t command)
{
    if (command == PAD_MOTOR_RUMBLE && !g_rumbleEnabled.load(std::memory_order_relaxed)) {
        command = PAD_MOTOR_STOP;
    }
#if defined(__WIIU__)
    WiiUControllerInput_ControlMotor(chan, command);
#else
    PADControlMotor(chan, command);
#endif
}
// Scooby-Doo! Night of 100 Frights (GameCube): PADControlMotor is the game's pad API.
PPC_NATIVE_OVERRIDE_VOID(8010D28C, PAD__ControlMotor_HLE, (int32_t chan, uint32_t command), (chan, command));

