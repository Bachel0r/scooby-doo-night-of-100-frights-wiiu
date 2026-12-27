// Wii U closure for guest functions whose desktop HLE lives in a source file
// that the native product does not link.
//
// The translator skips every address that a PPC_NATIVE_OVERRIDE claims, so a
// desktop-only override leaves no translated body behind: on Wii U the call
// ends in "Missing guest target". These targets were found by diffing every
// InvokeDirectCpu<> target in the GIHE78 shards plus every desktop override
// address against the linked .map (2026-12-19). Each replacement here is
// Cafe-safe: no std::filesystem, no desktop streams, no Aurora host backends.
#include "hle_stubs.h"
#include "memory.h"
#include "native_log.h"
#include "ppc_runtime.h"
#include "system_bridge.h"

#include <cstdint>
#include <cstdio>
#include <cstring>

namespace {

void LogOnce(bool& logged, const char* message)
{
    if (!logged) {
        logged = true;
        WiiUNativeLog("%s", message);
    }
}

void ReadGuestString(uint32_t address, char* out, size_t size)
{
    if (size == 0) {
        return;
    }
    out[0] = '\0';
    if (address < 0x80000000u || address >= 0x81800000u) {
        return;
    }
    try {
        size_t i = 0;
        for (; i + 1 < size; ++i) {
            const uint8_t c = Memory::Read8(address + static_cast<uint32_t>(i));
            if (c == 0) {
                break;
            }
            out[i] = (c >= 0x20 && c < 0x7F) ? static_cast<char>(c) : '?';
        }
        out[i] = '\0';
    } catch (const Memory::AccessViolation&) {
        std::snprintf(out, size, "<invalid %08X>", static_cast<unsigned>(address));
    }
}

[[noreturn]] void GuestFatal(const char* category, const char* details)
{
    SetRuntimeExitCode(1);
    MarkFatalErrorReported();
    ShowRuntimeFatalPopup(category, details);
    for (;;) {
    }
}

} // namespace

// ---------------------------------------------------------------------------
// GX CPU-to-EFB poke modes (desktop: hle/gx/gx_nsmbw.cpp). The other four poke
// setters are already in gx_copy_wiiu.cpp. Nothing reads EFB through the CPU on
// this port, so the modes are accepted and dropped. GXPokeAlphaUpdate is the
// first one GXInit reaches (guest-entry sequence 319 in the 2026-11-19 trace).
// ---------------------------------------------------------------------------
extern "C" void WiiUGXPokeAlphaMode(uint32_t, uint32_t)
{
    static bool logged = false;
    LogOnce(logged, "gx: GXPokeAlphaMode accepted (CPU EFB pokes not emulated)");
}
extern "C" void WiiUGXPokeAlphaRead(uint32_t)
{
    static bool logged = false;
    LogOnce(logged, "gx: GXPokeAlphaRead accepted (CPU EFB pokes not emulated)");
}
extern "C" void WiiUGXPokeAlphaUpdate(uint32_t)
{
    static bool logged = false;
    LogOnce(logged, "gx: GXPokeAlphaUpdate accepted (CPU EFB pokes not emulated)");
}
extern "C" void WiiUGXPokeBlendMode(uint32_t, uint32_t, uint32_t, uint32_t)
{
    static bool logged = false;
    LogOnce(logged, "gx: GXPokeBlendMode accepted (CPU EFB pokes not emulated)");
}
PPC_NATIVE_OVERRIDE_VOID(800FDF38, WiiUGXPokeAlphaMode, (uint32_t func, uint32_t threshold), (func, threshold));
PPC_NATIVE_OVERRIDE_VOID(800FDF4C, WiiUGXPokeAlphaRead, (uint32_t mode), (mode));
PPC_NATIVE_OVERRIDE_VOID(800FDF60, WiiUGXPokeAlphaUpdate, (uint32_t enable), (enable));
PPC_NATIVE_OVERRIDE_VOID(800FDF7C, WiiUGXPokeBlendMode,
                         (uint32_t type, uint32_t src, uint32_t dst, uint32_t op), (type, src, dst, op));

// ---------------------------------------------------------------------------
// OS fatal/exit paths (desktop: hle/os/os_reset.cpp). Desktop versions use
// stderr, std::thread and std::exit; on Cafe the run ends through the native
// fatal screen so the message and last log lines stay visible.
// ---------------------------------------------------------------------------
extern "C" void WiiUPPCHalt()
{
    GuestFatal("the guest operating system halted the console",
               "Night of 100 Frights executed PPCHalt (only reached after an unrecoverable error).");
}
PPC_NATIVE_OVERRIDE_VOID(800F8C20, WiiUPPCHalt, (), ());

extern "C" void WiiUOSPanic(CpuContext* ctx)
{
    char file[96]{};
    char format[160]{};
    ReadGuestString(ctx != nullptr ? ctx->gpr[3] : 0, file, sizeof(file));
    ReadGuestString(ctx != nullptr ? ctx->gpr[5] : 0, format, sizeof(format));
    char details[320]{};
    std::snprintf(details, sizeof(details), "OSPanic at %s:%d: %s", file[0] ? file : "<null>",
                  ctx != nullptr ? static_cast<int>(ctx->gpr[4]) : 0, format);
    GuestFatal("the guest operating system reported a panic", details);
}
PPC_NATIVE_OVERRIDE_VOID(80105834, WiiUOSPanic, (CpuContext* ctx), (ctx));

extern "C" uint32_t WiiUOSResetSystem()
{
    GuestFatal("the game requested a console reset",
               "OSResetSystem was called; soft reset is not implemented on Wii U yet.");
}
PPC_NATIVE_OVERRIDE(80106AF0, WiiUOSResetSystem, uint32_t, (), ());

extern "C" uint32_t WiiUGuestExit(int status)
{
    char details[96]{};
    std::snprintf(details, sizeof(details), "The game called exit(%d).", status);
    GuestFatal("the game exited", details);
}
PPC_NATIVE_OVERRIDE(800E60DC, WiiUGuestExit, uint32_t, (int status), (status));

// ---------------------------------------------------------------------------
// Console writes and audio shutdown (desktop: hle/c_stdio.cpp, hle/audio/audio.cpp).
// ---------------------------------------------------------------------------
extern "C" uint32_t WiiUWriteConsole(uint32_t, uint32_t bufferAddr, uint32_t lengthPtr, uint32_t)
{
    // Report the whole buffer as written. The first lines go to the SD log;
    // later ones are dropped so a chatty game cannot stall on SD writes.
    static int lines = 0;
    try {
        const uint32_t length = Memory::Read32(lengthPtr);
        if (lines < 64 && length != 0) {
            ++lines;
            char text[160]{};
            const uint32_t n = length < sizeof(text) - 1 ? length : sizeof(text) - 1;
            for (uint32_t i = 0; i < n; ++i) {
                const uint8_t c = Memory::Read8(bufferAddr + i);
                text[i] = (c >= 0x20 && c < 0x7F) ? static_cast<char>(c) : ' ';
            }
            WiiUNativeLog("guest console: %s", text);
        }
    } catch (const Memory::AccessViolation&) {
        return 1;
    }
    return 0;
}
PPC_NATIVE_OVERRIDE(800F00B8, WiiUWriteConsole, uint32_t,
                    (uint32_t handle, uint32_t bufferAddr, uint32_t lengthPtr, uint32_t refCon),
                    (handle, bufferAddr, lengthPtr, refCon));

// __OSStopAudioSystem (0x80104B64): hle/audio/audio.cpp.

// OSGetFontEncode (desktop: hle/os/os_font.cpp): GIHE78 is an NTSC-U disc.
extern "C" uint32_t WiiUOSGetFontEncode()
{
    return 0;  // OS_FONT_ENCODE_ANSI
}
PPC_NATIVE_OVERRIDE(80105B7C, WiiUOSGetFontEncode, uint32_t, (), ());

// ---------------------------------------------------------------------------
// RenderWare overrides from the desktop port (hle/no100f_camera.cpp and
// hle/no100f_im3d_probe.cpp). Both replace the whole guest body, so the Wii U
// product needs the same bodies. Widescreen view-window widening is left out
// until the Wii U renderer has a picture-mode setting; this keeps the original
// 4:3 behaviour.
// ---------------------------------------------------------------------------
extern "C" void func_8016A300(CpuContext* ctx);  // RwFrameUpdateObjects

namespace {
float ReadF32(uint32_t a)
{
    const uint32_t w = Memory::Read32(a);
    float f;
    std::memcpy(&f, &w, 4);
    return f;
}
void WriteF32(uint32_t a, float f)
{
    uint32_t w;
    std::memcpy(&w, &f, 4);
    Memory::Write32(a, w);
}
} // namespace

bool WiiUDebugFlag(const char* name) __attribute__((weak));
extern "C" float g_wiiuPerspSqueeze;
// Diagnostic: cameras seen by SetViewWindow, dumped by WiiUDumpCameras (vi log).
static uint32_t s_cams[6]{};
static uint32_t s_camCalls[6]{};
extern "C" void WiiUDumpCameras()
{
    for (int i = 0; i < 6 && s_cams[i]; ++i) {
        const uint32_t c = s_cams[i];
        char buf[600]; int n = std::snprintf(buf, sizeof buf, "cam %08X calls %u vw %.4f %.4f planes", c, s_camCalls[i], ReadF32(c + 0x68), ReadF32(c + 0x6C));
        for (int k = 0; k < 6 && n < 560; ++k) {
            const uint32_t pl = c + 0x98 + k * 20;
            n += std::snprintf(buf + n, sizeof buf - n, " [%.3f %.3f %.3f %.1f]", ReadF32(pl), ReadF32(pl + 4), ReadF32(pl + 8), ReadF32(pl + 12));
        }
        WiiUNativeLog("%s", buf);
    }
}

extern "C" void WiiUCameraSetViewWindow(CpuContext* ctx)
{
    for (int i = 0; i < 6; ++i) { if (s_cams[i] == ctx->gpr[3] || s_cams[i] == 0) { s_cams[i] = ctx->gpr[3]; ++s_camCalls[i]; break; } }
    const uint32_t camera = ctx->gpr[3];
    const uint32_t viewWindow = ctx->gpr[4];
    float x = ReadF32(viewWindow);
    const float y = ReadF32(viewWindow + 4);
    // 16:9: the game's 4:3 screen cameras (and the wider letterboxed cutscene ones) get a view
    // window 4/3 wider, so the game itself projects and culls for the wide picture. Square or
    // taller views (shadow pass) keep theirs. aspect_4x3.flag keeps the original 4:3 view.
    static const bool wide = !(WiiUDebugFlag && WiiUDebugFlag("aspect_4x3")) &&
                             !(WiiUDebugFlag && WiiUDebugFlag("wide_squeeze"));
    // The game culls small objects (snacks, flowers) by their centre against the view, so they vanish just
    // inside the screen edge. The window is widened a further 30% (culling margin) and the GPU stretches
    // perspective draws back by the same factor (g_wiiuPerspSqueeze, gx_transform.cpp XSqueeze).
    // wide_exact.flag: window exactly 16:9, no margin.
    static const bool exact = WiiUDebugFlag && WiiUDebugFlag("wide_exact");
    constexpr float kCullMargin = 1.3f;
    if (wide && x > 0.0f && y <= 0.7508f * x) {
        x *= exact ? 4.0f / 3.0f : 4.0f / 3.0f * kCullMargin;
        g_wiiuPerspSqueeze = exact ? 1.0f : kCullMargin;
    }
    WriteF32(camera + 0x68, x);
    WriteF32(camera + 0x6C, y);
    WriteF32(camera + 0x70, 1.0f / x);
    WriteF32(camera + 0x74, 1.0f / y);
    if (const uint32_t frame = Memory::Read32(camera + 4)) {
        ctx->gpr[3] = frame;
        func_8016A300(ctx);
    }
    ctx->gpr[3] = camera;
}
PPC_NATIVE_OVERRIDE_VOID(80168FC0, WiiUCameraSetViewWindow, (CpuContext* ctx), (ctx));

extern "C" void WiiUImmInstanceNode(CpuContext* ctx)
{
    // Original three instructions: r0 = *(r4); *(r13 - 0x6B18) = r0; return 1.
    const uint32_t params = ctx->gpr[4];
    const uint32_t block = (params >= 0x80000000u && params < 0x81800000u) ? Memory::Read32(params) : 0;
    Memory::Write32(ctx->gpr[13] - 0x6B18u, block);
    ctx->gpr[3] = 1;
}
PPC_NATIVE_OVERRIDE_VOID(801895E8, WiiUImmInstanceNode, (CpuContext* ctx), (ctx));

// GameCube memory card: hle/storage/card_gc.cpp on wiiu/runtime/card_wiiu.cpp (SD-card GCI folder).
