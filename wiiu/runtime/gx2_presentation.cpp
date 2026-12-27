#include <string>
#include "game_data_path.h"
#include "gx2_presentation.h"
#include "gx2_renderer.h"

#include <whb/gfx.h>
#include <gx2/swap.h>
#include <gx2/state.h>
#include <gx2/display.h>
#include <gx2/shaders.h>
#include <sndcore2/core.h>
#include <sndcore2/device.h>

bool WiiUDebugFlag(const char* name) __attribute__((weak));
void WiiUNativeLog(const char* format, ...);

#include <coreinit/time.h>
#include <coreinit/cache.h>
#include <gx2/surface.h>
#include <gx2/mem.h>
#include <gx2/event.h>
#include <malloc.h>
#include <cstdio>
#include <cstdlib>
#include <vector>
#include <proc_ui/procui.h>
#include <gx2/registers.h>
#include <cstring>
namespace WiiU::GX2Presentation {
namespace {
bool g_initialized = false;
bool g_tvFrameOpen = false;
uint32_t g_presentedFrames = 0;  // frames the game has submitted
uint32_t g_renderedFrames = 0;   // frames the render thread has presented

// Screen choice (as in the Hit and Run port): the game is shown on one screen only. The other says how to
// move it there (screens.bin beside the game): the GamePad all the time, the TV for ten seconds, as a still
// picture can burn into it, and is then switched off. Without the file it is off at once. TV by default; a tap on the GamePad touch screen moves the
// picture (and the sound) to the GamePad, the next tap back to the TV. The first touch only
// counts after the screen has been seen released, so a finger resting at launch does nothing.
volatile bool g_requestGamePad = false;
bool g_touchArmed = false;
bool g_touchHeld = false;
int g_shownOn = -1;  // 0 TV, 1 GamePad, -1 not set yet
}

// Debug (tv_dump.flag): write the TV colour buffer of a few frames to the SD card as PPM files
// (tv_dump_<frame>.ppm, half size), to see on the console whether the game draws anything.
namespace {
void DumpTvBuffer(uint32_t frame)
{
    GX2ColorBuffer* tv = WHBGfxGetTVColourBuffer();
    if (tv == nullptr) return;
    GX2Surface lin{};
    lin.dim = GX2_SURFACE_DIM_TEXTURE_2D;
    lin.width = tv->surface.width;
    lin.height = tv->surface.height;
    lin.depth = 1;
    lin.mipLevels = 1;
    lin.format = tv->surface.format;
    lin.aa = GX2_AA_MODE1X;
    lin.use = GX2_SURFACE_USE_TEXTURE;
    lin.tileMode = GX2_TILE_MODE_LINEAR_ALIGNED;
    GX2CalcSurfaceSizeAndAlignment(&lin);
    void* mem = memalign(lin.alignment, lin.imageSize);
    if (mem == nullptr) { WiiUNativeLog("tv_dump: no memory"); return; }
    lin.image = mem;
    DCFlushRange(mem, lin.imageSize);
    GX2DrawDone();
    GX2CopySurface(&tv->surface, 0, 0, &lin, 0, 0);
    GX2DrawDone();
    DCInvalidateRange(mem, lin.imageSize);
    char path[160];
    std::snprintf(path, sizeof(path), "/vol/external01/wiiu/apps/scooby_refrightened_wiiu/tv_dump_%u.ppm", frame);
    if (std::FILE* f = std::fopen(path, "wb")) {
        const uint32_t w = lin.width / 2, h = lin.height / 2;
        std::fprintf(f, "P6\n%u %u\n255\n", w, h);
        static uint8_t row[2048 * 3];
        const uint8_t* src = static_cast<const uint8_t*>(mem);
        for (uint32_t y = 0; y < h; ++y) {
            const uint8_t* line = src + size_t(y * 2) * lin.pitch * 4u;
            for (uint32_t x = 0; x < w && x < 2048; ++x) std::memcpy(row + x * 3, line + x * 8, 3);
            std::fwrite(row, 3, w, f);
        }
        std::fclose(f);
        WiiUNativeLog("tv_dump: wrote %s (format %d, pitch %u, %ux%u)", path, int(lin.format), unsigned(lin.pitch), unsigned(lin.width), unsigned(lin.height));
    }
    free(mem);
}
}

// tv_luma.flag: read the finished TV picture back for frames 100-700 and log its brightness, to
// tell a black rendered frame from one that only turns black on the way to the screen.
void LogTvLuma(uint32_t frame)
{
    GX2ColorBuffer* tv = WHBGfxGetTVColourBuffer();
    if (tv == nullptr) return;
    static GX2Surface lin{};
    static void* mem = nullptr;
    if (mem == nullptr) {
        lin.dim = GX2_SURFACE_DIM_TEXTURE_2D;
        lin.width = tv->surface.width;
        lin.height = tv->surface.height;
        lin.depth = 1;
        lin.mipLevels = 1;
        lin.format = tv->surface.format;
        lin.aa = GX2_AA_MODE1X;
        lin.use = GX2_SURFACE_USE_TEXTURE;
        lin.tileMode = GX2_TILE_MODE_LINEAR_ALIGNED;
        GX2CalcSurfaceSizeAndAlignment(&lin);
        mem = memalign(lin.alignment, lin.imageSize);
        if (mem == nullptr) return;
        lin.image = mem;
    }
    DCFlushRange(mem, lin.imageSize);
    GX2DrawDone();
    GX2CopySurface(&tv->surface, 0, 0, &lin, 0, 0);
    GX2DrawDone();
    DCInvalidateRange(mem, lin.imageSize);
    const uint8_t* src = static_cast<const uint8_t*>(mem);
    uint64_t sum = 0;
    uint32_t n = 0;
    for (uint32_t y = 8; y < lin.height; y += 16)
        for (uint32_t x = 8; x < lin.width; x += 16) {
            const uint8_t* px = src + (size_t(y) * lin.pitch + x) * 4u;
            sum += px[0] + px[1] + px[2];
            ++n;
        }
    const uint32_t avg = n ? uint32_t(sum / n) : 0u;
    static uint32_t blackDumps = 0;
    WiiUNativeLog("luma: f=%u avg=%u", frame, avg);
    if (avg < 6u && blackDumps < 2u) { ++blackDumps; DumpTvBuffer(frame); }
}

// Three scan buffers instead of WHB's two. With two, the render thread must wait after every frame
// until the TV has shown it (and so until the GPU has drawn it); the game then waits for the render
// thread. With three, one finished picture may wait for the TV while the next is being drawn: one
// on screen, one queued, one drawn. swap_double.flag keeps the two buffers and the old wait.
// WHB sets its own two buffers again after the HOME menu, so AcquireForeground calls this again.
extern "C" void* GfxHeapAllocForeground(uint32_t size, uint32_t align);
namespace {
uint32_t g_swapsAllowedPending = 0;

// kept: a buffer that did not fit in the foreground memory lives in MEM2 and survives the HOME menu.
void* AllocateScanBuffer(uint32_t size, const char** where, void** kept)
{
    if (*kept != nullptr) { *where = "MEM2, kept"; return *kept; }
    *where = "foreground";
    void* mem = GfxHeapAllocForeground(size, GX2_SCAN_BUFFER_ALIGNMENT);
    if (mem == nullptr) { *where = "MEM2"; mem = *kept = memalign(GX2_SCAN_BUFFER_ALIGNMENT, size); }
    if (mem != nullptr) {
        std::memset(mem, 0, size);
        GX2Invalidate(GX2_INVALIDATE_MODE_CPU, mem, size);
    }
    return mem;
}

void SetTripleBuffering()
{
    if (WiiUDebugFlag && WiiUDebugFlag("swap_double")) {
        WiiUNativeLog("gfx: two scan buffers (swap_double.flag)");
        return;
    }
    const GX2ColorBuffer* tv = WHBGfxGetTVColourBuffer();
    if (tv == nullptr) return;
    const uint32_t width = tv->surface.width;
    const GX2TVRenderMode tvMode = width >= 1920u ? GX2_TV_RENDER_MODE_WIDE_1080P
        : width >= 1280u ? GX2_TV_RENDER_MODE_WIDE_720P
        : width > 640u ? GX2_TV_RENDER_MODE_WIDE_480P : GX2_TV_RENDER_MODE_STANDARD_480P;
    const GX2DrcRenderMode drcMode = GX2GetSystemDRCMode();
    const GX2SurfaceFormat format = GX2_SURFACE_FORMAT_UNORM_R8_G8_B8_A8;
    uint32_t tvSize = 0, drcSize = 0, unused = 0;
    GX2CalcTVSize(tvMode, format, GX2_BUFFERING_MODE_TRIPLE, &tvSize, &unused);
    GX2CalcDRCSize(drcMode, format, GX2_BUFFERING_MODE_TRIPLE, &drcSize, &unused);
    const char* tvWhere = "";
    const char* drcWhere = "";
    static void* keptTv = nullptr;
    static void* keptDrc = nullptr;
    void* tvMem = AllocateScanBuffer(tvSize, &tvWhere, &keptTv);
    void* drcMem = tvMem != nullptr ? AllocateScanBuffer(drcSize, &drcWhere, &keptDrc) : nullptr;
    if (tvMem == nullptr || drcMem == nullptr) {
        WiiUNativeLog("gfx: no memory for three scan buffers (%u + %u bytes); keeping two", tvSize, drcSize);
        return;
    }
    GX2DrawDone();
    GX2SetTVBuffer(tvMem, tvSize, tvMode, format, GX2_BUFFERING_MODE_TRIPLE);
    GX2SetDRCBuffer(drcMem, drcSize, drcMode, format, GX2_BUFFERING_MODE_TRIPLE);
    g_swapsAllowedPending = 1;
    WiiUNativeLog("gfx: three scan buffers, TV %u bytes (%s), GamePad %u bytes (%s), swap interval %u",
                  tvSize, tvWhere, drcSize, drcWhere, GX2GetSwapInterval());
}

// WHBGfxBeginRender with a queue: returns when at most g_swapsAllowedPending swaps are not shown.
void WaitForFreeScanBuffer()
{
    for (uint32_t tries = 0; tries < 12u; ++tries) {
        uint32_t swaps = 0, flips = 0;
        OSTime lastFlip = 0, lastVsync = 0;
        GX2GetSwapStatus(&swaps, &flips, &lastFlip, &lastVsync);
        if (static_cast<int32_t>(swaps - flips) <= static_cast<int32_t>(g_swapsAllowedPending)) return;
        GX2WaitForVsync();
    }
    static uint32_t logged = 0;
    if (logged++ < 8u) WiiUNativeLog("gfx: no flip for 12 vsyncs; GPU slow or stopped");
}
}

// Movies decode in 20 to 50 ms a picture, 33 on average. Shown at once, a late picture stays too short
// after a too long one. With two vsyncs between flips a late picture moves the queue once, and the ones
// after it wait their turn, so the next late one is not seen. no_movie_pace.flag: as before.
void PaceMovie(bool movie)
{
    static const bool off = WiiUDebugFlag && WiiUDebugFlag("no_movie_pace");
    static uint32_t inRow = 0, lastFlips = 0, shown[4] = {}, total = 0;
    static OSTime lastFlip = 0;
    inRow = movie ? inRow + 1u : 0u;
    if (inRow == 8u && !off) GX2SetSwapInterval(2);
    if (inRow == 0u && GX2GetSwapInterval() != 1u) GX2SetSwapInterval(1);
    uint32_t swaps = 0, flips = 0;
    OSTime flip = 0, vsync = 0;
    GX2GetSwapStatus(&swaps, &flips, &flip, &vsync);
    if (inRow > 12u && flips != lastFlips && lastFlip != 0) {
        // How long the pictures really stayed: 1, 2, 3 or more vsyncs.
        const uint32_t n = flips - lastFlips;
        const uint32_t vs = static_cast<uint32_t>((OSTicksToMicroseconds(flip - lastFlip) / n + 8341) / 16683);
        shown[vs <= 1u ? 0 : vs >= 4u ? 3 : vs - 1u] += n;
        total += n;
    }
    lastFlips = flips;
    lastFlip = flip;
    if (total >= 300u || (inRow == 0u && total >= 30u)) {
        WiiUNativeLog("movie: pictures shown for 1 vsync %u, 2 vsyncs %u, 3 vsyncs %u, longer %u", shown[0], shown[1], shown[2], shown[3]);
        shown[0] = shown[1] = shown[2] = shown[3] = total = 0;
    }
}

extern "C" void WiiUScreenTouch(bool pressed, unsigned, unsigned, unsigned)
{
    if (!pressed) g_touchArmed = true;
    if (g_touchArmed && pressed && !g_touchHeld) g_requestGamePad = !g_requestGamePad;
    g_touchHeld = pressed;
}

// WHB would free and rebuild its screen buffers from the thread that talks to the system, while the
// render thread may be drawing into them. Its two callbacks are kept here instead of registered, and
// the render thread runs them itself.
namespace {
bool g_catchCallbacks = false;
ProcUICallback g_whbAcquired = nullptr, g_whbReleased = nullptr;
}
extern "C" void __real_ProcUIRegisterCallback(ProcUICallbackType type, ProcUICallback callback, void* param, uint32_t priority);
extern "C" void __wrap_ProcUIRegisterCallback(ProcUICallbackType type, ProcUICallback callback, void* param, uint32_t priority)
{
    if (g_catchCallbacks && type == PROCUI_CALLBACK_ACQUIRE) g_whbAcquired = callback;
    else if (g_catchCallbacks && type == PROCUI_CALLBACK_RELEASE) g_whbReleased = callback;
    else __real_ProcUIRegisterCallback(type, callback, param, priority);
}

void ReleaseForeground()
{
    if (!g_initialized || g_whbReleased == nullptr) return;
    GX2SetTVEnable(TRUE);  // the menu is shown on both screens
    GX2SetDRCEnable(TRUE);
    GX2DrawDone();
    // No picture may still wait for the TV: its memory is about to go.
    for (uint32_t tries = 0; tries < 12u; ++tries) {
        uint32_t swaps = 0, flips = 0;
        OSTime lastFlip = 0, lastVsync = 0;
        GX2GetSwapStatus(&swaps, &flips, &lastFlip, &lastVsync);
        if (static_cast<int32_t>(swaps - flips) <= 0) break;
        GX2WaitForVsync();
    }
    g_whbReleased(nullptr);
}

void AcquireForeground()
{
    if (!g_initialized || g_whbAcquired == nullptr) return;
    if (g_whbAcquired(nullptr) != 0) WiiUNativeLog("home: could not get the screen memory back");
    g_swapsAllowedPending = 0;
    SetTripleBuffering();
    g_shownOn = -1;  // the next picture chooses the screen and its sound again
    if (!g_tvFrameOpen) return;
    // The frame that was open goes on in the new buffers, from black.
    WHBGfxBeginRenderTV();
    GX2SetColorBuffer(WHBGfxGetTVColourBuffer(), GX2_RENDER_TARGET_0);
    GX2SetDepthBuffer(WHBGfxGetTVDepthBuffer());
    WHBGfxClearColor(0.0f, 0.0f, 0.0f, 1.0f);
    GX2SetShaderMode(GX2_SHADER_MODE_UNIFORM_BLOCK);
}

bool Initialize()
{
    if (g_initialized) {
        return true;
    }
    g_catchCallbacks = true;
    g_initialized = WHBGfxInit() != FALSE;
    g_catchCallbacks = false;
    if (g_initialized) {
        if (GX2ColorBuffer* tv = WHBGfxGetTVColourBuffer())
            WiiUNativeLog("gfx: TV buffer %ux%u, scan mode %d", tv->surface.width, tv->surface.height, int(GX2GetSystemTVScanMode()));
        SetTripleBuffering();
    }
    return g_initialized;
}

void Shutdown()
{
    if (!g_initialized) {
        return;
    }
    if (g_tvFrameOpen) {
        WHBGfxFinishRenderTV();
        g_tvFrameOpen = false;
    }
    WHBGfxShutdown();
    g_initialized = false;
}

extern "C" uint64_t g_wiiuFlipWaitTicks;
bool BeginTVFrame()
{
    if (!g_initialized || g_tvFrameOpen) {
        return false;
    }
    // WHBGfxBeginRender waits for the previous swap; WHBGfxFinishRender below
    // is what actually swaps the scan buffers and shows the frame.
    const OSTime flipStart = OSGetTime();
    if (g_swapsAllowedPending == 0) WHBGfxBeginRender();
    else WaitForFreeScanBuffer();
    g_wiiuFlipWaitTicks += static_cast<uint64_t>(OSGetTime() - flipStart);
    WHBGfxBeginRenderTV();
    // WHBGfxBeginRenderTV loads the TV context state, which was saved before the renderer chose
    // uniform-block shaders. On the console that state brings back the uniform-register mode, so the
    // shaders read zeros for their matrices and nothing is drawn (Cemu does not restore it). Set the
    // mode again every frame.
    GX2SetShaderMode(GX2_SHADER_MODE_UNIFORM_BLOCK);
    // Debug (gfx_probe.flag): fill the TV picture with magenta before the game draws.
    static const bool probe = WiiUDebugFlag && WiiUDebugFlag("gfx_probe");
    if (probe) {
        WHBGfxClearColor(1.0f, 0.0f, 1.0f, 1.0f);
        GX2SetShaderMode(GX2_SHADER_MODE_UNIFORM_BLOCK);
    }
    g_tvFrameOpen = true;
    return true;
}

void RestoreTVState()
{
    if (!g_initialized || !g_tvFrameOpen) return;
    WHBGfxBeginRenderTV();  // reloads the TV context state (render target, viewport); does not clear
    GX2SetShaderMode(GX2_SHADER_MODE_UNIFORM_BLOCK);
}

void ClearTV(float red, float green, float blue, float alpha)
{
    static const bool probe = WiiUDebugFlag && WiiUDebugFlag("gfx_probe");
    if (probe) { red = 1.0f; green = 0.0f; blue = 1.0f; alpha = 1.0f; }
    if (g_initialized && g_tvFrameOpen) {
        WHBGfxClearColor(red, green, blue, alpha);
        GX2SetShaderMode(GX2_SHADER_MODE_UNIFORM_BLOCK);  // the clear reloads the context state
    }
}

namespace {
constexpr char kScreensName[] = "/screens.bin";
constexpr uint32_t kTvMessageMs = 10000;
GX2ColorBuffer g_messages[2]{};  // for the GamePad, for the TV; ready made at the first picture
bool g_messagesReady = false;
uint32_t g_messageCopies = 0;  // scan buffers that still need it
OSTime g_messageSince = 0;

// screens.bin: "SCR1", width, height, 256 RGB colours, two sizes, two packed pictures {count - 1, colour}.
void MakeMessages()
{
    static bool tried = false;
    if (tried) return;
    tried = true;
    const GX2ColorBuffer* tv = WHBGfxGetTVColourBuffer();
    std::FILE* in = std::fopen((std::string(WiiUDataFolder()) + kScreensName).c_str(), "rb");
    if (in == nullptr || tv == nullptr) {
        if (in != nullptr) std::fclose(in);
        WiiUNativeLog("screen: no screens.bin, the other screen stays off");
        return;
    }
    std::vector<uint8_t> file(1024u * 1024u);
    file.resize(std::fread(file.data(), 1, file.size(), in));
    std::fclose(in);
    const auto word = [&](size_t at) { return uint32_t(file[at]) << 24 | uint32_t(file[at + 1]) << 16 | uint32_t(file[at + 2]) << 8 | file[at + 3]; };
    constexpr size_t kHead = 12 + 768 + 8;
    if (file.size() < kHead || std::memcmp(file.data(), "SCR1", 4) != 0 || uint64_t(word(780)) + word(784) + kHead != file.size() ||
        word(4) == 0u || word(4) > 1280u || word(8) == 0u || word(8) > 720u) { WiiUNativeLog("screen: screens.bin is damaged"); return; }

    GX2Texture sources[2]{};
    bool ok = true;
    size_t at = kHead;
    for (uint32_t which = 0; which < 2u && ok; ++which) {
        GX2Surface& from = sources[which].surface;
        from.dim = GX2_SURFACE_DIM_TEXTURE_2D;
        from.width = word(4);
        from.height = word(8);
        from.depth = 1;
        from.mipLevels = 1;
        from.format = GX2_SURFACE_FORMAT_UNORM_R8_G8_B8_A8;
        from.aa = GX2_AA_MODE1X;
        from.use = GX2_SURFACE_USE_TEXTURE;
        from.tileMode = GX2_TILE_MODE_LINEAR_ALIGNED;
        GX2CalcSurfaceSizeAndAlignment(&from);
        from.image = memalign(from.alignment, from.imageSize);
        GX2Surface& to = g_messages[which].surface;  // as large as the TV picture, whose depth buffer is in place
        to = from;
        to.width = tv->surface.width;
        to.height = tv->surface.height;
        to.use = GX2_SURFACE_USE_TEXTURE_COLOR_BUFFER_TV;
        to.tileMode = GX2_TILE_MODE_DEFAULT;
        GX2CalcSurfaceSizeAndAlignment(&to);
        to.image = memalign(to.alignment, to.imageSize);
        if (from.image == nullptr || to.image == nullptr) { ok = false; break; }
        const size_t end = at + word(780 + 4 * which);
        auto* out = static_cast<uint8_t*>(from.image);
        uint32_t x = 0, y = 0;
        for (; at + 1 < end; at += 2) {
            const uint8_t* c = file.data() + 12 + 3u * file[at + 1];
            for (uint32_t n = 0; n <= file[at] && y < from.height; ++n) {
                uint8_t* p = out + (y * from.pitch + x) * 4u;
                p[0] = c[0]; p[1] = c[1]; p[2] = c[2]; p[3] = 255;
                if (++x == from.width) { x = 0; ++y; }
            }
        }
        at = end;
        sources[which].viewNumMips = 1;
        sources[which].viewNumSlices = 1;
        sources[which].compMap = 0x00010203u;
        GX2InitTextureRegs(&sources[which]);
        g_messages[which].viewNumSlices = 1;
        GX2InitColorBufferRegs(&g_messages[which]);
        GX2Invalidate(GX2_INVALIDATE_MODE_CPU_TEXTURE, from.image, from.imageSize);
        GX2Invalidate(GX2_INVALIDATE_MODE_CPU | GX2_INVALIDATE_MODE_COLOR_BUFFER, to.image, to.imageSize);
        ok = GX2Renderer::DrawWholePicture(sources[which], g_messages[which]);
        GX2Invalidate(GX2_INVALIDATE_MODE_COLOR_BUFFER, to.image, to.imageSize);
    }
    GX2SetColorBuffer(WHBGfxGetTVColourBuffer(), GX2_RENDER_TARGET_0);
    GX2DrawDone();
    for (GX2Texture& t : sources) std::free(t.surface.image);
    if (!ok) for (GX2ColorBuffer& b : g_messages) { std::free(b.surface.image); b.surface.image = nullptr; }
    g_messagesReady = ok;
    WiiUNativeLog("screen: messages %s", ok ? "ready" : "FAILED");
}
}  // namespace

bool PresentTVFrame()
{
    if (!g_initialized || !g_tvFrameOpen) {
        return false;
    }
    // The game is drawn into the TV colour buffer either way; on the GamePad that picture is
    // scaled into the GamePad's scan buffer (GX2CopyColorBufferToScanBuffer converts the size).
    static const bool testGamePad = WiiUDebugFlag && WiiUDebugFlag("gamepad_test");  // the game on the GamePad from 20 s to 45 s
    static const OSTime firstFrame = OSGetTime();
    if (testGamePad) {
        const OSTime t = OSGetTime() - firstFrame;
        g_requestGamePad = t > static_cast<OSTime>(OSSecondsToTicks(20)) && t < static_cast<OSTime>(OSSecondsToTicks(45));
    }
    const bool onGamePad = g_requestGamePad;
    const bool changed = g_shownOn != (onGamePad ? 1 : 0);
    static const bool tvDump = WiiUDebugFlag && WiiUDebugFlag("tv_dump");
    if (tvDump && (g_renderedFrames == 150 || g_renderedFrames == 600 || g_renderedFrames == 1500 || g_renderedFrames == 3000)) {
        DumpTvBuffer(g_renderedFrames);
    }
    static const bool tvLuma = WiiUDebugFlag && WiiUDebugFlag("tv_luma");
    if (tvLuma && g_renderedFrames >= 100u && g_renderedFrames <= 700u) LogTvLuma(g_renderedFrames);
    MakeMessages();
    if (changed && g_messagesReady) {
        g_messageCopies = 4;  // each of the three scan buffers, which then keep it
        g_messageSince = OSGetTime();
    }
    if (onGamePad) {
        GX2CopyColorBufferToScanBuffer(WHBGfxGetTVColourBuffer(), GX2_SCAN_TARGET_DRC);
    } else {
        WHBGfxFinishRenderTV();
    }
    if (g_messageCopies != 0u) {
        --g_messageCopies;
        GX2CopyColorBufferToScanBuffer(&g_messages[onGamePad ? 1 : 0], onGamePad ? GX2_SCAN_TARGET_TV : GX2_SCAN_TARGET_DRC);
    }
    // WHBGfxFinishRender also calls GX2DrawDone, which stalls the CPU until the GPU has drawn the
    // whole frame. WHBGfxBeginRender already keeps the CPU at most one swap ahead, and queued
    // resources live for two presented frames, so swap and flush without waiting.
    static const bool waitForGpu = WiiUDebugFlag && WiiUDebugFlag("whb_drawdone");
    if (waitForGpu) {
        WHBGfxFinishRender();
    } else {
        GX2SwapScanBuffers();
        GX2Flush();
    }
    const int shownOn = onGamePad ? 1 : 0;
    if (shownOn != g_shownOn) {
        GX2SetTVEnable(!onGamePad || g_messagesReady ? TRUE : FALSE);
        GX2SetDRCEnable(onGamePad || g_messagesReady ? TRUE : FALSE);
        if (AXIsInit()) {
            AXSetDeviceVolume(AX_DEVICE_TYPE_TV, 0, onGamePad ? 0 : 0x8000);
            AXSetDeviceVolume(AX_DEVICE_TYPE_DRC, 0, onGamePad ? 0x8000 : 0);
        }
        WiiUNativeLog("screen: game shown on %s", onGamePad ? "GamePad" : "TV");
        g_shownOn = shownOn;
    }
    if (onGamePad && g_messageSince != 0 && OSGetTime() - g_messageSince > static_cast<OSTime>(OSMillisecondsToTicks(kTvMessageMs))) {
        g_messageSince = 0;
        GX2SetTVEnable(FALSE);
        WiiUNativeLog("screen: TV off");
    }
    g_tvFrameOpen = false;
    ++g_renderedFrames;
    return true;
}

uint32_t PresentedFrames()
{
    return g_presentedFrames;
}

uint32_t RenderedFrames()
{
    return g_renderedFrames;
}

bool AdvanceTVFrame()
{
    ++g_presentedFrames;
    return WiiU::GX2Renderer::SubmitFrame();
}

} // namespace WiiU::GX2Presentation

