extern void WiiUNativeLog(const char* format, ...) __attribute__((weak));
extern bool WiiUDebugFlag(const char* name) __attribute__((weak));
#include "controller_input.h"
#include "player_one.h"
#include "runtime_pad_bridge.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>

#include <nn/hpad.h>
#include <coreinit/thread.h>
#include <padscore/kpad.h>
#include <padscore/wpad.h>
#include <vpad/input.h>
#include <coreinit/time.h>

extern "C" void WiiUScreenTouch(bool pressed, unsigned validity, unsigned x, unsigned y) __attribute__((weak));

namespace ControllerInput
{
namespace
{
std::array<PadState, kPortCount> g_ports{};
PlayerOne g_player;
bool g_initialized = false;
bool g_hpadInitialized = false;
bool g_gamePadRumble = false;
constexpr std::uint32_t kMotorStop = 0;
constexpr std::uint32_t kMotorRumble = 1;
constexpr std::uint32_t kMotorStopHard = 2;
std::uint8_t kGamePadRumblePattern[15] = {
    0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
    0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
    0xFF, 0xFF, 0xFF, 0xFF, 0xFF
};

void SetButton(PadState &out, Button button, bool pressed)
{
    if (pressed) {
        out.buttons |= static_cast<std::uint32_t>(button);
    }
}

float ClampStick(float value)
{
    return std::clamp(value, -1.0f, 1.0f);
}

void MapCoreRemoteButtons(std::uint32_t hold, PadState &out)
{
    // A Wii Remote has fewer face buttons than a GameCube pad. Keep the
    // physical A/B buttons intuitive and use 1/2 as the remaining face pair.
    SetButton(out, BUTTON_A, (hold & WPAD_BUTTON_A) != 0);
    SetButton(out, BUTTON_B, (hold & WPAD_BUTTON_B) != 0);
    SetButton(out, BUTTON_X, (hold & WPAD_BUTTON_1) != 0);
    SetButton(out, BUTTON_Y, (hold & WPAD_BUTTON_2) != 0);
    SetButton(out, BUTTON_START, (hold & WPAD_BUTTON_PLUS) != 0);
    SetButton(out, BUTTON_UP, (hold & WPAD_BUTTON_UP) != 0);
    SetButton(out, BUTTON_DOWN, (hold & WPAD_BUTTON_DOWN) != 0);
    SetButton(out, BUTTON_LEFT, (hold & WPAD_BUTTON_LEFT) != 0);
    SetButton(out, BUTTON_RIGHT, (hold & WPAD_BUTTON_RIGHT) != 0);
}

// Menu pointer (pointer_wiiu.cpp, gx2_renderer.cpp).
extern "C" volatile std::uint32_t g_wiiuPointerOn, g_wiiuScriptPointer;
extern "C" volatile float g_wiiuPointerX, g_wiiuPointerY;
volatile std::uint32_t g_wiiuPointerOn = 0, g_wiiuScriptPointer = 0;
volatile float g_wiiuPointerX = 320.0f, g_wiiuPointerY = 240.0f;

void MapVpad(const VPADStatus &status, PadState &out)
{
    out = {};
    out.connected = true;
    out.source = Source::GamePad;
    out.sourceChannel = 0;

    const std::uint32_t hold = status.hold;
    SetButton(out, BUTTON_A, (hold & VPAD_BUTTON_A) != 0);
    SetButton(out, BUTTON_B, (hold & VPAD_BUTTON_B) != 0);
    SetButton(out, BUTTON_X, (hold & VPAD_BUTTON_X) != 0);
    SetButton(out, BUTTON_Y, (hold & VPAD_BUTTON_Y) != 0);
    SetButton(out, BUTTON_START, (hold & VPAD_BUTTON_PLUS) != 0);
    SetButton(out, BUTTON_UP, (hold & VPAD_BUTTON_UP) != 0);
    SetButton(out, BUTTON_DOWN, (hold & VPAD_BUTTON_DOWN) != 0);
    SetButton(out, BUTTON_LEFT, (hold & VPAD_BUTTON_LEFT) != 0);
    SetButton(out, BUTTON_RIGHT, (hold & VPAD_BUTTON_RIGHT) != 0);
    SetButton(out, BUTTON_L, (hold & VPAD_BUTTON_L) != 0);
    SetButton(out, BUTTON_R, (hold & VPAD_BUTTON_R) != 0);
    SetButton(out, BUTTON_Z, (hold & (VPAD_BUTTON_ZL | VPAD_BUTTON_ZR)) != 0);
    SetButton(out, BUTTON_ZL, (hold & VPAD_BUTTON_ZL) != 0);
    SetButton(out, BUTTON_ZR, (hold & VPAD_BUTTON_ZR) != 0);

    out.stickX = ClampStick(status.leftStick.x);
    out.stickY = ClampStick(status.leftStick.y);
    out.substickX = ClampStick(status.rightStick.x);
    out.substickY = ClampStick(status.rightStick.y);
    out.triggerL = (hold & VPAD_BUTTON_L) ? 1.0f : 0.0f;
    out.triggerR = (hold & VPAD_BUTTON_R) ? 1.0f : 0.0f;
}

void MapKpad(const KPADStatus &status, std::uint8_t channel, PadState &out)
{
    out = {};
    out.connected = true;
    out.sourceChannel = channel;

    switch (status.extensionType) {
    case WPAD_EXT_PRO_CONTROLLER: {
        out.source = Source::ProControllerOrHIDVirtual;
        const std::uint32_t hold = status.pro.hold;
        SetButton(out, BUTTON_A, (hold & WPAD_PRO_BUTTON_A) != 0);
        SetButton(out, BUTTON_B, (hold & WPAD_PRO_BUTTON_B) != 0);
        SetButton(out, BUTTON_X, (hold & WPAD_PRO_BUTTON_X) != 0);
        SetButton(out, BUTTON_Y, (hold & WPAD_PRO_BUTTON_Y) != 0);
        SetButton(out, BUTTON_START, (hold & WPAD_PRO_BUTTON_PLUS) != 0);
        SetButton(out, BUTTON_UP, (hold & WPAD_PRO_BUTTON_UP) != 0);
        SetButton(out, BUTTON_DOWN, (hold & WPAD_PRO_BUTTON_DOWN) != 0);
        SetButton(out, BUTTON_LEFT, (hold & WPAD_PRO_BUTTON_LEFT) != 0);
        SetButton(out, BUTTON_RIGHT, (hold & WPAD_PRO_BUTTON_RIGHT) != 0);
        SetButton(out, BUTTON_L, (hold & WPAD_PRO_BUTTON_L) != 0);
        SetButton(out, BUTTON_R, (hold & WPAD_PRO_BUTTON_R) != 0);
        SetButton(out, BUTTON_Z, (hold & (WPAD_PRO_BUTTON_ZL | WPAD_PRO_BUTTON_ZR)) != 0);
        SetButton(out, BUTTON_ZL, (hold & WPAD_PRO_BUTTON_ZL) != 0);
        SetButton(out, BUTTON_ZR, (hold & WPAD_PRO_BUTTON_ZR) != 0);
        out.stickX = ClampStick(status.pro.leftStick.x);
        out.stickY = ClampStick(status.pro.leftStick.y);
        out.substickX = ClampStick(status.pro.rightStick.x);
        out.substickY = ClampStick(status.pro.rightStick.y);
        out.triggerL = (hold & WPAD_PRO_BUTTON_L) ? 1.0f : 0.0f;
        out.triggerR = (hold & WPAD_PRO_BUTTON_R) ? 1.0f : 0.0f;
        break;
    }
    case WPAD_EXT_MPLUS_CLASSIC:
    case WPAD_EXT_CLASSIC: {
        out.source = Source::ClassicController;
        const std::uint32_t hold = status.classic.hold;
        SetButton(out, BUTTON_A, (hold & WPAD_CLASSIC_BUTTON_A) != 0);
        SetButton(out, BUTTON_B, (hold & WPAD_CLASSIC_BUTTON_B) != 0);
        SetButton(out, BUTTON_X, (hold & WPAD_CLASSIC_BUTTON_X) != 0);
        SetButton(out, BUTTON_Y, (hold & WPAD_CLASSIC_BUTTON_Y) != 0);
        SetButton(out, BUTTON_START, (hold & WPAD_CLASSIC_BUTTON_PLUS) != 0);
        SetButton(out, BUTTON_UP, (hold & WPAD_CLASSIC_BUTTON_UP) != 0);
        SetButton(out, BUTTON_DOWN, (hold & WPAD_CLASSIC_BUTTON_DOWN) != 0);
        SetButton(out, BUTTON_LEFT, (hold & WPAD_CLASSIC_BUTTON_LEFT) != 0);
        SetButton(out, BUTTON_RIGHT, (hold & WPAD_CLASSIC_BUTTON_RIGHT) != 0);
        SetButton(out, BUTTON_L, (hold & WPAD_CLASSIC_BUTTON_L) != 0);
        SetButton(out, BUTTON_R, (hold & WPAD_CLASSIC_BUTTON_R) != 0);
        SetButton(out, BUTTON_Z, (hold & (WPAD_CLASSIC_BUTTON_ZL | WPAD_CLASSIC_BUTTON_ZR)) != 0);
        SetButton(out, BUTTON_ZL, (hold & WPAD_CLASSIC_BUTTON_ZL) != 0);
        SetButton(out, BUTTON_ZR, (hold & WPAD_CLASSIC_BUTTON_ZR) != 0);
        out.stickX = ClampStick(status.classic.leftStick.x);
        out.stickY = ClampStick(status.classic.leftStick.y);
        out.substickX = ClampStick(status.classic.rightStick.x);
        out.substickY = ClampStick(status.classic.rightStick.y);
        out.triggerL = std::max(status.classic.leftTrigger / 255.0f,
                                (hold & WPAD_CLASSIC_BUTTON_L) ? 1.0f : 0.0f);
        out.triggerR = std::max(status.classic.rightTrigger / 255.0f,
                                (hold & WPAD_CLASSIC_BUTTON_R) ? 1.0f : 0.0f);
        break;
    }
    case WPAD_EXT_MPLUS_NUNCHUK:
    case WPAD_EXT_NUNCHUK: {
        out.source = Source::Nunchuk;
        MapCoreRemoteButtons(status.hold, out);
        const std::uint32_t hold = status.nunchuk.hold;
        SetButton(out, BUTTON_L, (hold & WPAD_NUNCHUK_BUTTON_C) != 0);
        // For menus; while playing WiiUGameButtons decides what they do.
        SetButton(out, BUTTON_R, (hold & WPAD_NUNCHUK_BUTTON_Z) != 0);
        SetButton(out, BUTTON_Z, (status.hold & WPAD_BUTTON_MINUS) != 0);
        out.stickX = ClampStick(status.nunchuk.stick.x);
        out.stickY = ClampStick(status.nunchuk.stick.y);
        out.triggerL = (hold & WPAD_NUNCHUK_BUTTON_C) ? 1.0f : 0.0f;
        out.triggerR = (hold & WPAD_NUNCHUK_BUTTON_Z) ? 1.0f : 0.0f;
        break;
    }
    case WPAD_EXT_CORE:
    default:
        out.source = Source::WiiRemote;
        MapCoreRemoteButtons(status.hold, out);
        break;
    }
}

void MapPointer(const KPADStatus &status, PadState &out)
{
    if (out.source != Source::WiiRemote && out.source != Source::Nunchuk) return;
    out.pointing = status.posValid > 0 && std::fabs(status.pos.x) < 1.1f && std::fabs(status.pos.y) < 1.1f;
    out.pointX = status.pos.x;
    out.pointY = status.pos.y;
}

bool MapHpad(const HPADStatus &status, std::uint8_t channel, PadState &out)
{
    if (status.error != 0) {
        return false;
    }

    out = {};
    out.connected = true;
    out.source = Source::GameCubeAdapter;
    out.sourceChannel = channel;

    const std::uint32_t hold = static_cast<std::uint32_t>(status.hold);
    SetButton(out, BUTTON_A, (hold & HPAD_BUTTON_A) != 0);
    SetButton(out, BUTTON_B, (hold & HPAD_BUTTON_B) != 0);
    SetButton(out, BUTTON_X, (hold & HPAD_BUTTON_X) != 0);
    SetButton(out, BUTTON_Y, (hold & HPAD_BUTTON_Y) != 0);
    SetButton(out, BUTTON_START, (hold & HPAD_BUTTON_START) != 0);
    SetButton(out, BUTTON_UP, (hold & HPAD_BUTTON_UP) != 0);
    SetButton(out, BUTTON_DOWN, (hold & HPAD_BUTTON_DOWN) != 0);
    SetButton(out, BUTTON_LEFT, (hold & HPAD_BUTTON_LEFT) != 0);
    SetButton(out, BUTTON_RIGHT, (hold & HPAD_BUTTON_RIGHT) != 0);
    SetButton(out, BUTTON_Z, (hold & HPAD_TRIGGER_Z) != 0);
    SetButton(out, BUTTON_L, (hold & HPAD_TRIGGER_L) != 0);
    SetButton(out, BUTTON_R, (hold & HPAD_TRIGGER_R) != 0);

    out.stickX = ClampStick(static_cast<float>(status.stickX) /
                            static_cast<float>(HPAD_STICK_AXIS_MAX));
    out.stickY = ClampStick(static_cast<float>(status.stickY) /
                            static_cast<float>(HPAD_STICK_AXIS_MAX));
    out.substickX = ClampStick(static_cast<float>(status.substickX) /
                               static_cast<float>(HPAD_SUBSTICK_AXIS_MAX));
    out.substickY = ClampStick(static_cast<float>(status.substickY) /
                               static_cast<float>(HPAD_SUBSTICK_AXIS_MAX));
    out.triggerL = ClampStick(static_cast<float>(status.triggerL) /
                              static_cast<float>(HPAD_TRIGGER_MAX));
    out.triggerR = ClampStick(static_cast<float>(status.triggerR) /
                              static_cast<float>(HPAD_TRIGGER_MAX));
    return true;
}

bool ReadHpadChannel(std::uint8_t channel, PadState &out)
{
    // The adapter has a new sample only now and then. In between the pad keeps its last state, as the others do
    // in Poll(): without that a held button was let go and pressed again many times a second.
    static PadState last[kPortCount]{};
    static OSTime seen[kPortCount]{};
    HPADStatus samples[16]{};
    const auto count = std::min<std::int32_t>(HPADRead(static_cast<HPADChan>(channel), samples, 16), 16);
    for (std::int32_t i = 0; i < count; ++i) {
        if (!MapHpad(samples[i], channel, out)) continue;
        last[channel] = out;
        seen[channel] = OSGetSystemTime();
        return true;
    }
    if (seen[channel] == 0 || OSGetSystemTime() - seen[channel] > static_cast<OSTime>(OSMillisecondsToTicks(250))) return false;
    out = last[channel];
    return true;
}

// The system opens the HOME menu itself (native_game_main.cpp). home_test.flag leaves by this.
extern "C" volatile uint32_t g_wiiuHomeRequested;
volatile uint32_t g_wiiuHomeRequested = 0;
bool IsActive(const PadState &state)
{
    constexpr float kActivityDeadzone = 0.18f;
    return state.buttons != 0 ||
           std::fabs(state.stickX) > kActivityDeadzone ||
           std::fabs(state.stickY) > kActivityDeadzone ||
           std::fabs(state.substickX) > kActivityDeadzone ||
           std::fabs(state.substickY) > kActivityDeadzone;
}

int FirstFreePort()
{
    for (unsigned i = 0; i < g_ports.size(); ++i) {
        if (!g_ports[i].connected) return static_cast<int>(i);
    }
    return -1;
}

// Player 1's Wii Remote on the game's 640x480 picture, which is in the middle of a wide screen. A little
// smoothing for unsteady hands; the pointer stays for a moment when the sensor bar is lost.
void UpdatePointer(const PadState &pad)
{
    static OSTime lastSeen = 0;
    const OSTime now = OSGetSystemTime();
    if (g_wiiuScriptPointer != 0u) {  // test runs: x * 1000 + y
        g_wiiuPointerX = static_cast<float>(g_wiiuScriptPointer / 1000u);
        g_wiiuPointerY = static_cast<float>(g_wiiuScriptPointer % 1000u);
        g_wiiuPointerOn = 1;
        return;
    }
    if (pad.connected && pad.pointing) {
        static const bool narrow = WiiUDebugFlag && WiiUDebugFlag("aspect_4x3");
        const float x = 320.0f + pad.pointX * (narrow ? 320.0f : 426.7f), y = 240.0f + pad.pointY * 240.0f;
        const float k = g_wiiuPointerOn != 0u ? 0.35f : 1.0f;
        g_wiiuPointerX = g_wiiuPointerX + (x - g_wiiuPointerX) * k;
        g_wiiuPointerY = g_wiiuPointerY + (y - g_wiiuPointerY) * k;
        if (g_wiiuPointerOn == 0u) {
            static bool logged = false;
            if (!logged && WiiUNativeLog) WiiUNativeLog("pointer: the Wii Remote sees the sensor bar (%.2f, %.2f)", pad.pointX, pad.pointY);
            logged = true;
        }
        g_wiiuPointerOn = 1;
        lastSeen = now;
    } else if (g_wiiuPointerOn != 0u && (!pad.connected || now - lastSeen > static_cast<OSTime>(OSMillisecondsToTicks(200)))) {
        g_wiiuPointerOn = 0;
    }
}
} // namespace

bool Initialize()
{
    if (g_initialized) return true;

    // VPADInit is a no-op on current Cafe OS releases, but keeps the app
    // compatible with older system versions. KPAD handles remotes and
    // extensions; URCC explicitly enables Wii U Pro Controller support.
    VPADInit();
    KPADInit();
    for (unsigned channel = 0; channel < kPortCount; ++channel) KPADEnableDPD(static_cast<KPADChan>(channel));
    WPADEnableURCC(true);
    g_hpadInitialized = (HPADInit() == 0);
    g_initialized = true;
    return true;
}

void Shutdown()
{
    if (g_initialized) {
        g_gamePadRumble = false;
        VPADStopMotor(VPAD_CHAN_0);
        for (unsigned channel = 0; channel < kPortCount; ++channel) {
            WPADControlMotor(static_cast<WPADChan>(channel), FALSE);
            if (g_hpadInitialized) {
                HPADControlMotor(static_cast<HPADChan>(channel), HPAD_MOTOR_COMMAND_STOP_HARD);
            }
        }
        if (g_hpadInitialized) {
            HPADShutdown();
            g_hpadInitialized = false;
        }
        WPADEnableURCC(false);
        KPADShutdown();
        VPADShutdown();
        g_initialized = false;
    }
}

bool ControlMotor(unsigned port, std::uint32_t command)
{
    if (port >= g_ports.size()) {
        return false;
    }

    const bool rumble = command == kMotorRumble;
    const PadState &state = g_ports[port];

    switch (state.source) {
    case Source::GameCubeAdapter:
        if (!g_hpadInitialized) return false;
        if (command == kMotorRumble) {
            return HPADControlMotor(static_cast<HPADChan>(state.sourceChannel),
                                    HPAD_MOTOR_COMMAND_RUMBLE) == 0;
        }
        if (command == kMotorStopHard) {
            return HPADControlMotor(static_cast<HPADChan>(state.sourceChannel),
                                    HPAD_MOTOR_COMMAND_STOP_HARD) == 0;
        }
        return HPADControlMotor(static_cast<HPADChan>(state.sourceChannel),
                                HPAD_MOTOR_COMMAND_STOP) == 0;

    case Source::ProControllerOrHIDVirtual:
    case Source::WiiRemote:
    case Source::Nunchuk:
    case Source::ClassicController:
        WPADControlMotor(static_cast<WPADChan>(state.sourceChannel), rumble ? TRUE : FALSE);
        return true;

    case Source::GamePad:
        if (rumble) {
            g_gamePadRumble = true;
            return VPADControlMotor(VPAD_CHAN_0, kGamePadRumblePattern, 120) >= 0;
        }
        g_gamePadRumble = false;
        VPADStopMotor(VPAD_CHAN_0);
        return true;

    case Source::None:
    default:
        return command == kMotorStop || command == kMotorStopHard;
    }
}

namespace
{
int DeviceOf(const PadState &p)
{
    if (!p.connected) return -1;
    switch (p.source) {
    case Source::GamePad: return 0;
    case Source::ProControllerOrHIDVirtual: return 5 + p.sourceChannel;
    case Source::GameCubeAdapter: return 9 + p.sourceChannel;
    default: return 1 + p.sourceChannel;  // a Wii Remote stays the same when something is plugged in or out
    }
}

// Player 1's controller goes to port 0 (player_one.h has the rules); the others move to the later ports.
void ChoosePlayerOne()
{
    static PadState last{};  // player 1's controller, as last seen
    PlayerOne::Device devices[PlayerOne::kDevices]{};
    for (const PadState &p : g_ports) {
        const int i = DeviceOf(p);
        if (i < 0 || i >= PlayerOne::kDevices) continue;
        devices[i].connected = true;
        devices[i].bare = p.source == Source::WiiRemote;
        devices[i].active = IsActive(p);
        devices[i].buttons = p.buttons;
    }
    const bool wasLost = g_player.lost;
    const int before = g_player.owner;
    const bool changed = g_player.Update(devices, static_cast<std::uint32_t>(OSTicksToMilliseconds(OSGetSystemTime())));
    if (!wasLost && g_player.lost && WiiUNativeLog) WiiUNativeLog("pad: player 1's %s is gone, the game waits", SourceName(last.source));
    if (g_player.owner < 0) return;
    int at = -1;
    for (unsigned i = 0; i < g_ports.size(); ++i) if (DeviceOf(g_ports[i]) == g_player.owner) at = static_cast<int>(i);
    if (changed) {
        if (before >= 0 && before != g_player.owner) {  // don't leave the old one rumbling
            const PadState first = g_ports[0];
            g_ports[0] = last;
            ControlMotor(0, kMotorStopHard);
            g_ports[0] = first;
        }
        if (WiiUNativeLog && at >= 0) WiiUNativeLog("pad: player 1 is now %s (channel %u)", SourceName(g_ports[at].source), g_ports[at].sourceChannel);
    }
    PadState mine{};
    if (at >= 0) {
        mine = g_ports[at];
        last = mine;
        mine.buttons &= ~g_player.swallow;
        if (g_player.swallow & BUTTON_L) mine.triggerL = 0.0f;
        if (g_player.swallow & BUTTON_R) mine.triggerR = 0.0f;
    }
    if (at < 0 || g_player.lost) {  // gone: the game sees it lying still until another is chosen
        const PadState still = at >= 0 ? mine : last;
        mine = {};
        mine.connected = true;
        mine.source = still.source;
        mine.sourceChannel = still.sourceChannel;
        if (at < 0) at = static_cast<int>(g_ports.size()) - 1;
    }
    for (int i = at; i > 0; --i) g_ports[static_cast<unsigned>(i)] = g_ports[static_cast<unsigned>(i - 1)];
    g_ports[0] = mine;
}

// pad_test.flag: the rules, then two made-up controllers. The Pro takes over at 76 s, drops out at 80 s, and the
// GamePad goes on at 90 s.
void TestPads()
{
    static const OSTime boot = OSGetSystemTime();
    const auto t = static_cast<std::uint32_t>(OSTicksToMilliseconds(OSGetSystemTime() - boot));
    static bool tested = false;
    if (!tested && WiiUNativeLog) WiiUNativeLog("pad: test of the player 1 rules: %d (0 is good)", TestPlayerOne());
    tested = true;
    for (PadState &p : g_ports) p = {};
    g_ports[0].connected = true;
    g_ports[0].source = Source::GamePad;
    if ((t > 3000u && t < 3100u) || (t > 90000u && t < 90300u)) g_ports[0].buttons = BUTTON_B;
    if (t < 60000u || t >= 80000u) return;
    g_ports[1].connected = true;
    g_ports[1].source = Source::ProControllerOrHIDVirtual;
    if (t > 76000u && t < 76300u) g_ports[1].buttons = BUTTON_B;
}
} // namespace

void Poll()
{
    static const bool testPads = WiiUDebugFlag && WiiUDebugFlag("pad_test");
    // The game polls the pads thousands of times a second. On the console VPAD and KPAD deliver a
    // new sample only every ~5 ms and report "no samples" in between, which read as a pad being
    // unplugged and plugged in again all the time (Cemu always returns a sample). Keep the last
    // result for 4 ms, and keep the GamePad's last state when VPAD has no new sample.
    static OSTime lastPoll = 0;
    const OSTime now = OSGetTime();
    if (g_initialized && lastPoll != 0 && now - lastPoll < OSMillisecondsToTicks(4)) return;
    lastPoll = now;

    for (auto &port : g_ports) {
        port = {};
    }

    if (!g_initialized) return;

    // VPAD rumble patterns last up to one second. Re-submit a full-strength
    // one-second pattern while the GameCube PAD motor request remains active.
    if (g_gamePadRumble) {
        VPADControlMotor(VPAD_CHAN_0, kGamePadRumblePattern, 120);
    }

    // Native GameCube Adapter access through CafeOS nn_hpad. Unlike the
    // Pro Controller emulation path, HPAD preserves the adapter's analog
    // L/R trigger values and gives us the four physical adapter channels.
    if (g_hpadInitialized) {
        for (unsigned channel = 0; channel < kPortCount; ++channel) {
            PadState adapterState{};
            if (ReadHpadChannel(static_cast<std::uint8_t>(channel), adapterState)) {
                g_ports[channel] = adapterState;
            }
        }
    }

    // First poll all WPAD/KPAD channels. These include real Wii Remotes and
    // Pro Controllers, and virtual Pro Controllers supplied by HID-to-VPAD.
    for (unsigned channel = 0; channel < kPortCount; ++channel) {
        KPADStatus sample{};
        KPADError error = KPAD_ERROR_UNINITIALIZED;
        const auto chan = static_cast<KPADChan>(channel);
        static KPADStatus lastSample[kPortCount]{};
        static bool haveSample[kPortCount]{};
        std::uint32_t count = KPADReadEx(chan, &sample, 1, &error);
        if (count > 0 && error == KPAD_ERROR_OK && sample.error == WPAD_ERROR_NONE) {
            lastSample[channel] = sample;
            haveSample[channel] = true;
        } else if (count == 0 && error == KPAD_ERROR_NO_SAMPLES && haveSample[channel]) {
            sample = lastSample[channel];  // no new sample yet (console): keep the last one
            count = 1;
            error = KPAD_ERROR_OK;
        } else {
            haveSample[channel] = false;
        }
        if (count == 0 || error != KPAD_ERROR_OK ||
            sample.error != WPAD_ERROR_NONE) {
            continue;
        }
        const int slot = FirstFreePort();
        if (slot >= 0) {
            MapKpad(sample, static_cast<std::uint8_t>(channel),
                    g_ports[static_cast<unsigned>(slot)]);
            MapPointer(sample, g_ports[static_cast<unsigned>(slot)]);
        }
    }

    // The Wii U GamePad is polled through VPAD. Give it the first free logical
    // GameCube port so it can coexist with remote/pro/adapter channels.
    static VPADStatus lastGamePad{};
    static bool haveGamePad = false;
    VPADStatus gamePad{};
    VPADReadError vpadError = VPAD_READ_UNINITIALIZED;
    const int32_t vpadCount = VPADRead(VPAD_CHAN_0, &gamePad, 1, &vpadError);
    if (vpadCount > 0 && vpadError == VPAD_READ_SUCCESS && gamePad.error == 0) {
        lastGamePad = gamePad;
        haveGamePad = true;
    } else if (vpadError == VPAD_READ_NO_SAMPLES && haveGamePad) {
        gamePad = lastGamePad;
        vpadError = VPAD_READ_SUCCESS;
    } else {
        haveGamePad = false;
    }
    if ((vpadCount > 0 || vpadError == VPAD_READ_SUCCESS) && vpadError == VPAD_READ_SUCCESS && gamePad.error == 0) {
        if (WiiUScreenTouch) {
            WiiUScreenTouch(gamePad.tpNormal.touched != 0, gamePad.tpNormal.validity,
                            gamePad.tpNormal.x, gamePad.tpNormal.y);
        }
        PadState gamePadState{};
        MapVpad(gamePad, gamePadState);
        const int slot = FirstFreePort();
        if (slot >= 0) g_ports[static_cast<unsigned>(slot)] = gamePadState;
    }

    if (testPads) TestPads();
    ChoosePlayerOne();
    UpdatePointer(g_ports[0]);
}

const PadState &GetPort(unsigned port)
{
    static const PadState empty{};
    return port < g_ports.size() ? g_ports[port] : empty;
}

const char *SourceName(Source source)
{
    switch (source) {
    case Source::GamePad: return "Wii U GamePad";
    case Source::WiiRemote: return "Wii Remote";
    case Source::Nunchuk: return "Wii Remote + Nunchuk";
    case Source::ClassicController: return "Classic Controller";
    case Source::ProControllerOrHIDVirtual: return "Pro Controller / HID virtual";
    case Source::GameCubeAdapter: return "GameCube Adapter (HPAD)";
    case Source::None:
    default: return "None";
    }
}
 
bool IsNativeAdapterBackendAvailable()
{
    return g_hpadInitialized;
}

GameCubePadStatus ToGameCubePadStatus(const PadState &state)
{
    GameCubePadStatus out{};
    if (!state.connected) {
        out.err = GC_PAD_ERR_NO_CONTROLLER;
        return out;
    }

    if (state.buttons & BUTTON_LEFT)  out.button |= GC_PAD_BUTTON_LEFT;
    if (state.buttons & BUTTON_RIGHT) out.button |= GC_PAD_BUTTON_RIGHT;
    if (state.buttons & BUTTON_DOWN)  out.button |= GC_PAD_BUTTON_DOWN;
    if (state.buttons & BUTTON_UP)    out.button |= GC_PAD_BUTTON_UP;
    if (state.buttons & BUTTON_Z)     out.button |= GC_PAD_TRIGGER_Z;
    if (state.buttons & BUTTON_R)     out.button |= GC_PAD_TRIGGER_R;
    if (state.buttons & BUTTON_L)     out.button |= GC_PAD_TRIGGER_L;
    if (state.buttons & BUTTON_A)     out.button |= GC_PAD_BUTTON_A;
    if (state.buttons & BUTTON_B)     out.button |= GC_PAD_BUTTON_B;
    if (state.buttons & BUTTON_X)     out.button |= GC_PAD_BUTTON_X;
    if (state.buttons & BUTTON_Y)     out.button |= GC_PAD_BUTTON_Y;
    if (state.buttons & BUTTON_START) out.button |= GC_PAD_BUTTON_START;

    const auto axisToS8 = [](float value) -> std::int8_t {
        const float scaled = std::clamp(value, -1.0f, 1.0f) * 127.0f;
        return static_cast<std::int8_t>(std::lround(scaled));
    };
    const auto triggerToU8 = [](float value) -> std::uint8_t {
        const float scaled = std::clamp(value, 0.0f, 1.0f) * 255.0f;
        return static_cast<std::uint8_t>(std::lround(scaled));
    };

    out.stickX = axisToS8(state.stickX);
    out.stickY = axisToS8(state.stickY);
    out.substickX = axisToS8(state.substickX);
    out.substickY = axisToS8(state.substickY);
    out.triggerLeft = triggerToU8(state.triggerL);
    out.triggerRight = triggerToU8(state.triggerR);
    out.analogA = 0;
    out.analogB = 0;
    out.err = GC_PAD_ERR_NONE;
    return out;
}

void CopyToGameCubePadStatuses(GameCubePadStatus *destination, std::size_t count)
{
    if (destination == nullptr) {
        return;
    }

    for (std::size_t port = 0; port < count; ++port) {
        if (port < g_ports.size()) {
            destination[port] = ToGameCubePadStatus(g_ports[port]);
        } else {
            GameCubePadStatus empty{};
            empty.err = GC_PAD_ERR_NO_CONTROLLER;
            destination[port] = empty;
        }
    }
}

bool RunSmokeTests()
{
    VPADStatus gamePad{};
    gamePad.hold = VPAD_BUTTON_A | VPAD_BUTTON_ZL | VPAD_BUTTON_PLUS;
    gamePad.leftStick.x = 0.75f;
    gamePad.leftStick.y = -0.5f;
    gamePad.rightStick.x = -0.25f;
    PadState mapped{};
    MapVpad(gamePad, mapped);
    if (!mapped.connected || mapped.source != Source::GamePad ||
        !(mapped.buttons & BUTTON_A) || !(mapped.buttons & BUTTON_Z) ||
        !(mapped.buttons & BUTTON_START) || mapped.stickX != 0.75f ||
        mapped.stickY != -0.5f || mapped.substickX != -0.25f) {
        return false;
    }

    KPADStatus pro{};
    pro.error = WPAD_ERROR_NONE;
    pro.extensionType = WPAD_EXT_PRO_CONTROLLER;
    pro.pro.hold = WPAD_PRO_BUTTON_A | WPAD_PRO_BUTTON_ZR |
                   WPAD_PRO_BUTTON_PLUS | WPAD_PRO_BUTTON_R;
    pro.pro.leftStick.x = -0.8f;
    pro.pro.rightStick.y = 0.6f;
    MapKpad(pro, 2, mapped);
    if (!mapped.connected || mapped.source != Source::ProControllerOrHIDVirtual ||
        mapped.sourceChannel != 2 || !(mapped.buttons & BUTTON_A) ||
        !(mapped.buttons & BUTTON_Z) || !(mapped.buttons & BUTTON_START) ||
        !(mapped.buttons & BUTTON_R) || mapped.stickX != -0.8f ||
        mapped.substickY != 0.6f) {
        return false;
    }

    KPADStatus nunchuk{};
    nunchuk.error = WPAD_ERROR_NONE;
    nunchuk.extensionType = WPAD_EXT_NUNCHUK;
    nunchuk.hold = WPAD_BUTTON_B | WPAD_BUTTON_2;
    nunchuk.nunchuk.hold = WPAD_NUNCHUK_BUTTON_Z | WPAD_NUNCHUK_BUTTON_C;
    nunchuk.nunchuk.stick.x = 0.4f;
    nunchuk.nunchuk.stick.y = 0.9f;
    MapKpad(nunchuk, 1, mapped);
    if (!mapped.connected || mapped.source != Source::Nunchuk ||
        !(mapped.buttons & BUTTON_B) || !(mapped.buttons & BUTTON_Y) ||
        !(mapped.buttons & BUTTON_L) || !(mapped.buttons & BUTTON_R) ||
        mapped.stickX != 0.4f || mapped.stickY != 0.9f) {
        return false;
    }

    HPADStatus hpad{};
    hpad.error = 0;
    hpad.hold = HPAD_BUTTON_A | HPAD_BUTTON_B | HPAD_TRIGGER_Z |
                HPAD_TRIGGER_L | HPAD_TRIGGER_R;
    hpad.stickX = HPAD_STICK_AXIS_MAX;
    hpad.stickY = -HPAD_STICK_AXIS_MAX;
    hpad.substickX = HPAD_SUBSTICK_AXIS_MAX / 2;
    hpad.substickY = -HPAD_SUBSTICK_AXIS_MAX;
    hpad.triggerL = HPAD_TRIGGER_MAX / 2;
    hpad.triggerR = HPAD_TRIGGER_MAX;
    PadState adapter{};
    if (!MapHpad(hpad, 3, adapter) ||
        !adapter.connected || adapter.source != Source::GameCubeAdapter ||
        adapter.sourceChannel != 3 ||
        !(adapter.buttons & BUTTON_A) || !(adapter.buttons & BUTTON_B) ||
        !(adapter.buttons & BUTTON_Z) || !(adapter.buttons & BUTTON_L) ||
        !(adapter.buttons & BUTTON_R) ||
        adapter.stickX != 1.0f || adapter.stickY != -1.0f ||
        adapter.substickX < 0.49f || adapter.substickX > 0.51f ||
        adapter.substickY != -1.0f ||
        adapter.triggerL < 0.49f || adapter.triggerL > 0.51f ||
        adapter.triggerR != 1.0f) {
        return false;
    }
    hpad.error = -1;
    if (MapHpad(hpad, 0, adapter)) {
        return false;
    }

    PadState gcState{};
    gcState.connected = true;
    gcState.buttons = BUTTON_A | BUTTON_R | BUTTON_Z | BUTTON_START;
    gcState.stickX = 1.0f;
    gcState.stickY = -0.5f;
    gcState.triggerL = 0.25f;
    gcState.triggerR = 1.0f;
    const GameCubePadStatus padStatus = ToGameCubePadStatus(gcState);
    if (padStatus.err != GC_PAD_ERR_NONE ||
        (padStatus.button & (GC_PAD_BUTTON_A | GC_PAD_BUTTON_START |
                             GC_PAD_TRIGGER_R | GC_PAD_TRIGGER_Z)) !=
            (GC_PAD_BUTTON_A | GC_PAD_BUTTON_START | GC_PAD_TRIGGER_R | GC_PAD_TRIGGER_Z) ||
        padStatus.stickX != 127 || padStatus.stickY != -64 ||
        padStatus.triggerLeft != 64 || padStatus.triggerRight != 255) {
        return false;
    }

    PadState disconnected{};
    if (ToGameCubePadStatus(disconnected).err != GC_PAD_ERR_NO_CONTROLLER) {
        return false;
    }

    const auto savedPort0 = g_ports[0];
    const auto savedPort1 = g_ports[1];
    g_ports[0] = gcState;
    g_ports[1] = {};
    GameCubePadStatus pads[5]{};
    CopyToGameCubePadStatuses(pads, 5);
    g_ports[0] = savedPort0;
    g_ports[1] = savedPort1;
    if (pads[0].err != GC_PAD_ERR_NONE ||
        pads[0].button != padStatus.button ||
        pads[0].stickX != padStatus.stickX ||
        pads[1].err != GC_PAD_ERR_NO_CONTROLLER ||
        pads[4].err != GC_PAD_ERR_NO_CONTROLLER) {
        return false;
    }

    return true;
}
} // namespace ControllerInput

// Button pictures to show: 0 = GameCube, 1 = Wii U (menus), 2 = Wii U with the layout below, 3 = Wii Remote (menus), 4 = Wii Remote while playing.
extern "C" volatile std::uint32_t g_wiiuIconLayout;
volatile std::uint32_t g_wiiuIconLayout = 0;
extern "C" volatile std::uint32_t g_wiiuScriptButtons;  // test runs only (pad_script.txt, pad.cpp)
volatile std::uint32_t g_wiiuScriptButtons = 0;

static bool g_wiiuUseLayout[ControllerInput::kPortCount]{};

// Called where the game stores a pad's button word (fn_8000F5E8, patch_no100f_shards.sh). While
// playing, a GamePad, Pro or Classic Controller uses the Xbox version's layout by position:
//   B jump, Y head smash, A interact, X show display, ZL gum, ZR run, L soap bubble, R sneak.
// A Wii Remote with a Nunchuk: A jump, B head smash, Z run, C sneak, and the D-pad (the stick walks): up interact,
// down show display, left gum, right soap bubble; 1 and 2 are interact and show display too.
// Menus keep the buttons by name (A selects), and so do GameCube pads everywhere.
extern "C" std::uint32_t WiiUGameButtons(std::uint32_t port, std::uint32_t word, std::uint32_t mode, std::uint32_t scene)
{
    using namespace ControllerInput;
    constexpr std::uint32_t kGameA = 0x10000u, kGameX = 0x20000u, kGameY = 0x40000u, kGameB = 0x80000u;
    constexpr std::uint32_t kGameL = 0x100u, kGameZL = 0x200u, kGameR = 0x1000u, kGameZR = 0x2000u, kGameZ = 0x100000u;
    constexpr std::uint32_t kSwapped = kGameA | kGameB | kGameX | kGameY | kGameL | kGameZL | kGameR | kGameZR | kGameZ;
    constexpr std::uint32_t kGameDpad = 0xF0u;  // walks
    constexpr std::uint32_t kPhysical = BUTTON_A | BUTTON_B | BUTTON_X | BUTTON_Y | BUTTON_L | BUTTON_R | BUTTON_Z;
    constexpr std::uint32_t kDpad = BUTTON_UP | BUTTON_DOWN | BUTTON_LEFT | BUTTON_RIGHT;
    constexpr std::uint32_t kModePlaying = 11u;
    constexpr std::uint32_t kSceneGallery = 0x48303033u;  // "H003", the monster gallery: a menu inside the game
    if (port >= kPortCount) return word;
    const PadState &state = g_ports[port];
    const bool wiiU = state.source == Source::GamePad || state.source == Source::ProControllerOrHIDVirtual ||
                      state.source == Source::ClassicController;
    static const bool testRemote = WiiUDebugFlag && WiiUDebugFlag("icons_wii"), testCube = WiiUDebugFlag && WiiUDebugFlag("icons_gcn");
    const bool nunchuk = state.source == Source::Nunchuk || (port == 0 && testRemote);
    const std::uint32_t held = state.buttons | (port == 0 ? g_wiiuScriptButtons : 0u);
    const bool playing = mode == kModePlaying && scene != kSceneGallery;
    // A button held while the game goes between menu and play must not turn into another button:
    // change layout only when all of them are up.
    bool (&useLayout)[kPortCount] = g_wiiuUseLayout;
    if (!wiiU && !nunchuk) useLayout[port] = false;
    else if ((held & (nunchuk ? kPhysical | kDpad : kPhysical)) == 0) useLayout[port] = playing;
    if (port == 0) {
        const bool remote = state.source == Source::WiiRemote || state.source == Source::Nunchuk;
        g_wiiuIconLayout = remote || testRemote ? (playing ? 4u : 3u) : !wiiU || testCube ? 0u : playing ? 2u : 1u;
        static std::uint32_t lastMode = 0xFFFFFFFFu, lastScene = 0;
        if ((mode != lastMode || scene != lastScene) && WiiUNativeLog) {
            WiiUNativeLog("pad: game mode %u scene %c%c%c%c, layout %u", mode, scene ? scene >> 24 : '-',
                          scene ? (scene >> 16) & 255 : '-', scene ? (scene >> 8) & 255 : '-',
                          scene ? scene & 255 : '-', g_wiiuIconLayout);
        }
        lastMode = mode; lastScene = scene;
    }
    if (!useLayout[port]) return word;
    word &= ~kSwapped;
    if (nunchuk) {
        word &= ~kGameDpad;
        if (held & BUTTON_A) word |= kGameA;
        if (held & BUTTON_B) word |= kGameB;
        if (held & (BUTTON_UP | BUTTON_X)) word |= kGameX;
        if (held & (BUTTON_DOWN | BUTTON_Y)) word |= kGameY;
        if (held & BUTTON_LEFT) word |= kGameL;
        if (held & BUTTON_RIGHT) word |= kGameZL;
        if (held & BUTTON_R) word |= kGameR;   // Z on the Nunchuk
        if (held & BUTTON_L) word |= kGameZR;  // C on the Nunchuk
        return word;
    }
    if (held & BUTTON_B)  word |= kGameA;
    if (held & BUTTON_Y)  word |= kGameB;
    if (held & BUTTON_A)  word |= kGameX;
    if (held & BUTTON_X)  word |= kGameY;
    if (held & BUTTON_ZL) word |= kGameL;
    if (held & BUTTON_ZR) word |= kGameR;
    if (held & BUTTON_L)  word |= kGameZL;
    if (held & BUTTON_R)  word |= kGameZR;
    return word;
}

// Text boxes (fn_800D3EA0 and fn_800D4B08, patch_no100f_shards.sh). With the layout above, A starts a
// conversation (the game's X) but the boxes only listen to the game's A, which is on B. Let the game's X
// turn the page too, so A works all the way; B still does. No text box in the levels uses X itself.
// Called every frame for every live box: the press must come when the box has had focus for a moment,
// so the press that opened it doesn't also close it.
extern "C" void WiiUPointerMenu(std::uint32_t box, std::uint32_t pressed);  // pointer_wiiu.cpp
extern "C" void WiiUSettingsPress(std::uint32_t box, std::uint32_t pressed);  // settings_wiiu.cpp
extern "C" std::uint32_t WiiUTextBoxPress(std::uint32_t box, std::uint32_t flags, std::uint32_t pressed)
{
    constexpr std::uint32_t kGameA = 0x10000u, kGameX = 0x20000u;
    constexpr std::uint32_t kReadyMs = 200u, kGapMs = 500u;
    struct Seen { std::uint32_t box, first, last; };
    static Seen seen[8]{};
    if ((flags & 8u) == 0 || (flags & 3u) == 0) return 0;  // the game's own test: no focus
    WiiUPointerMenu(box, pressed);
    WiiUSettingsPress(box, pressed);
    const std::uint32_t now = static_cast<std::uint32_t>(OSTicksToMilliseconds(OSGetSystemTime()));
    Seen *entry = nullptr, *oldest = &seen[0];
    for (Seen &s : seen) {
        if (s.box == box) { entry = &s; break; }
        if (now - s.last > now - oldest->last) oldest = &s;
    }
    if (!entry || now - entry->last > kGapMs) {
        if (!entry) entry = oldest;
        entry->box = box;
        entry->first = now;
    }
    entry->last = now;
    if (!g_wiiuUseLayout[0] || (pressed & kGameX) == 0 || (pressed & kGameA) != 0) return 0;
    const bool ready = now - entry->first >= kReadyMs;
    if (WiiUNativeLog) WiiUNativeLog("pad: A in text box %08X, open %u ms: %s", box, now - entry->first, ready ? "next" : "ignored");
    return ready ? kGameA : 0u;
}

extern "C" volatile std::uint32_t g_wiiuPhase[8], g_wiiuPhaseCount[8];  // live state report
// The game stands still behind a box (notice_wiiu.cpp) when player 1's controller has dropped out, until a button is
// pressed on one, and when it is a Wii Remote without a Nunchuk, until that is connected or another controller is used.
// The box is drawn with the game's menus, so a few frames go through (with no buttons held) before the game thread
// waits here; again after a visit to the HOME menu. While no menus are drawn (movies, loading) nothing is stopped.
extern "C" volatile std::uint32_t g_wiiuNotice, g_wiiuNoticeDrawn, g_wiiuNoticeShown;  // notice_wiiu.cpp, gx2_renderer.cpp
extern "C" volatile std::uint32_t g_wiiuInBackground, g_wiiuQuitting;
void WiiUHoldGame(bool hold);  // native_game_main.cpp
extern "C" bool WiiUWaitForController()
{
    using namespace ControllerInput;
    static const bool test = WiiUDebugFlag && WiiUDebugFlag("nunchuk_test");  // asks at 64 s, connected at 72 s
    static const OSTime boot = OSGetSystemTime();
    static OSTime since = 0;
    const auto missing = []() -> std::uint32_t {  // the box to show, or 0
        const OSTime t = OSGetSystemTime() - boot;
        if (test) return t > static_cast<OSTime>(OSSecondsToTicks(64)) && t < static_cast<OSTime>(OSSecondsToTicks(72)) ? 1u : 0u;
        if (g_player.lost) return 2u;
        return g_ports[0].connected && g_ports[0].source == Source::WiiRemote && g_player.owner >= 0 ? 1u : 0u;
    };
    const std::uint32_t wanted = missing();
    if (wanted != 1u) since = 0;
    if (wanted == 0u) {
        if (g_wiiuNotice == 0) return false;
        g_wiiuNotice = 0;
        return true;
    }
    // A Nunchuk takes a moment to report itself when the Wii Remote connects.
    if (wanted == 1u && since == 0) since = OSGetSystemTime();
    if (wanted == 1u && g_wiiuNotice == 0 && OSGetSystemTime() - since < static_cast<OSTime>(OSMillisecondsToTicks(700))) return true;
    if (g_wiiuNotice != wanted) {
        g_wiiuNoticeDrawn = g_wiiuNoticeShown = 0;
        g_wiiuNotice = wanted;
        if (WiiUNativeLog) WiiUNativeLog("pad: %s", wanted == 1u ? "Wii Remote without a Nunchuk, the game waits" : "the game waits for a controller");
    }
    if (g_wiiuNoticeShown < 3u) return true;
    ControlMotor(0, kMotorStopHard);
    WiiUHoldGame(true);
    while (missing() == wanted && !g_wiiuInBackground && !g_wiiuQuitting) {
        OSSleepTicks(OSMillisecondsToTicks(16));
        Poll();
    }
    while (g_wiiuInBackground && !g_wiiuQuitting) OSSleepTicks(OSMillisecondsToTicks(16));
    WiiUHoldGame(false);
    g_wiiuNoticeDrawn = g_wiiuNoticeShown = 0;
    if (missing() == 0u) {
        g_wiiuNotice = 0;
        if (WiiUNativeLog) WiiUNativeLog("pad: the game goes on with %s", SourceName(g_ports[0].source));
    }
    return true;
}

extern "C" std::uint32_t WiiUControllerInput_ReadPad(PADStatus *statuses)
{
    if (statuses == nullptr) {
        return 0;
    }

    // NO100F's PADInit is translated guest code (its HLE override sits on a parked address), so the native
    // controller backend is brought up on the first PADRead instead.
    {
        static bool backendStarted = false;
        if (!backendStarted) {
            backendStarted = true;
            const bool ok = ControllerInput::Initialize();  // returns at once if already initialized
            if (WiiUNativeLog) WiiUNativeLog("pad: controller backend initialized on first PADRead ok=%d", ok ? 1 : 0);
        }
    }
    ++g_wiiuPhaseCount[3]; g_wiiuPhase[3] = 1;
    ControllerInput::Poll();
    g_wiiuPhase[3] = 0;
    std::uint32_t rumbleMask = 0;
    for (unsigned port = 0; port < ControllerInput::kPortCount; ++port) {
        const auto &source = ControllerInput::GetPort(port);
        const auto converted = ControllerInput::ToGameCubePadStatus(source);
        statuses[port].button = converted.button;
        statuses[port].stickX = converted.stickX;
        statuses[port].stickY = converted.stickY;
        statuses[port].substickX = converted.substickX;
        statuses[port].substickY = converted.substickY;
        statuses[port].triggerLeft = converted.triggerLeft;
        statuses[port].triggerRight = converted.triggerRight;
        statuses[port].analogA = converted.analogA;
        statuses[port].analogB = converted.analogB;
        statuses[port].err = converted.err;
        {
            static bool wasConnected[ControllerInput::kPortCount]{};
            static std::uint16_t lastButtons[ControllerInput::kPortCount]{};
            static unsigned buttonLogs = 0;
            if (WiiUNativeLog && wasConnected[port] != source.connected) {
                WiiUNativeLog("pad: port %u %s err=%d", port, source.connected ? "connected" : "disconnected",
                              static_cast<int>(converted.err));
            }
            if (WiiUNativeLog && converted.button != lastButtons[port] && buttonLogs < 64) {
                ++buttonLogs;
                WiiUNativeLog("pad: port %u buttons=%04X stick=%d,%d", port, converted.button,
                              static_cast<int>(converted.stickX), static_cast<int>(converted.stickY));
            }
            wasConnected[port] = source.connected;
            lastButtons[port] = converted.button;
        }
        if (source.connected) {
            // PADRead uses the GameCube SDK's high-bit channel mask.
            rumbleMask |= (PAD_CHAN0_BIT >> port);
        }
    }
    return rumbleMask;
}

extern "C" void WiiUControllerInput_ControlMotor(std::int32_t channel,
                                                   std::uint32_t command)
{
    if (channel < 0 || channel >= static_cast<std::int32_t>(ControllerInput::kPortCount)) {
        return;
    }
    ControllerInput::ControlMotor(static_cast<unsigned>(channel), command);
}


