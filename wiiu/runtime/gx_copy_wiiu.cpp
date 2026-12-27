// Wii U replacement for the game's GXCopyDisp present boundary.
// The native GX2 renderer targets the TV surface directly; this intentionally
// does not route through Aurora's PC EFB/XFB copy implementation.
#include <cstdio>
#include "hle_stubs.h"
#include "gx2_presentation.h"
#include "hle/gx/gx_queue.h"
extern "C" uint64_t g_wiiuGxBusyTicks, g_wiiuGxDrainTicks;
extern "C" uint32_t g_wiiuGxDrains;
extern "C" uint64_t g_wiiuGxSite[4][2];
extern "C" uint32_t g_wiiuMemoStats[4];
extern "C" uint64_t g_wiiuFlipWaitTicks = 0;
extern "C" uint32_t g_wiiuDrawSyncLr[8][3];
extern "C" uint64_t g_wiiuGxRecTicks[3], g_wiiuGxFnTicks[64];
extern "C" uint32_t g_wiiuGxRecCount[3], g_wiiuGxFnKey[64], g_wiiuGxFnCount[64];
#include "native_log.h"
#include "wiiu/gx2_texture_cache.h"
#include "gx2_renderer.h"

#include <cstdint>
#include <coreinit/time.h>

// Frame profile, logged every 120 frames: [0] renderer Draw, [1] GXLoadTexObj, [2] VIWaitForRetrace,
// [3] GXCopyDisp/present. Counts: [0] draws, [1] vertices.
extern "C" uint64_t g_wiiuProfTicks[5] = {};
extern "C" uint32_t g_wiiuProfCounts[2] = {};
extern "C" uint64_t g_wiiuProfDl[8] = {};
extern "C" uint64_t g_wiiuProfX[8] = {};
extern "C" uint64_t g_wiiuProfFine[12] = {};
extern "C" uint32_t g_wiiuGpuDraws = 0;
extern "C" uint64_t g_wiiuProfStatePart[4] = {};
extern "C" uint64_t g_wiiuProfMissState = 0, g_wiiuProfMissData = 0, g_wiiuProfMissBoth = 0, g_wiiuProfMissSame = 0;
extern "C" uint32_t g_wiiuBpWrites[256], g_wiiuBpLast[256];
extern "C" uint32_t g_wiiuXfRegWrites[0x60], g_wiiuXfRegLast[0x60], g_wiiuXfMemWrites[8];
extern "C" uint64_t g_wiiuProfDlLoop = 0;
extern "C" uint64_t g_wiiuProfDlFastVerts = 0;
extern "C" uint64_t g_wiiuProfDlRawLoop = 0, g_wiiuProfDlRawVerts = 0;
extern "C" uint32_t g_wiiuRawReject[4] = {};  // lit, colour texgen, xf, off
// Profiling switch read from prof_mode.txt each prof window, so one run can compare costs:
// 1 = drop vertices after lighting (EmitVertex body), 2 = skip position transforms,
// 4 = parse display-list vertices without calling the sink.
extern "C" volatile uint32_t g_wiiuProfMode = 0;
extern "C" uint64_t g_wiiuProfRec[6] = {};
extern "C" uint32_t WiiURecordStateBytes();
extern "C" uint32_t g_wiiuInDlDraw = 0;
// skip_draws.txt "<first> <last>": drop those draw indices of every frame (bisecting glitches).
extern "C" uint32_t g_wiiuSkipDrawFirst = 0xFFFFFFFFu, g_wiiuSkipDrawLast = 0, g_wiiuFrameDrawIndex = 0, g_wiiuDumpDraw = 0xFFFFFFFFu;

extern "C" void WiiUGetGXViewport(float out[6]);
extern "C" uint32_t WiiUBpTextureLoads();
extern "C" volatile uint32_t g_wiiuDrawLogWindow = 0;
// NO100F draws a blob-shadow map between two GXCopyTex calls inside the visible picture
// (save the corner, draw the shadow there, copy it, draw the saved corner back). Without a
// working copy that pass only scribbles over the picture, so its draws are dropped: the first
// copy of a pair turns suppression on, the next copy (or the frame's end) turns it off.
extern "C" volatile uint32_t g_wiiuSuppressDraws = 0;

namespace {
struct WiiUGxCopyState {
    uint16_t dispLeft = 0;
    uint16_t dispTop = 0;
    uint16_t dispWidth = 640;
    uint16_t dispHeight = 480;
    uint16_t dispDestWidth = 640;
    uint16_t dispDestHeight = 480;
    uint16_t texLeft = 0;
    uint16_t texTop = 0;
    uint16_t texWidth = 0;
    uint16_t texHeight = 0;
    uint16_t texDestWidth = 0;
    uint16_t texDestHeight = 0;
    uint32_t texFormat = 0;
    bool texMipmap = false;
    uint32_t gamma = 0;
};

WiiUGxCopyState g_copyState;
uint32_t g_texCopiesLogged = 0;
bool g_colorUpdate = true;
bool g_dither = false;
bool g_depthCompare = false;
bool g_depthUpdate = true;
uint32_t g_depthFunction = 0;
uint32_t g_dstAlpha = 0;

void WiiUGXSetDispCopySrc(uint32_t left, uint32_t top, uint32_t width, uint32_t height) {
    g_copyState.dispLeft = static_cast<uint16_t>(left);
    g_copyState.dispTop = static_cast<uint16_t>(top);
    g_copyState.dispWidth = static_cast<uint16_t>(width);
    g_copyState.dispHeight = static_cast<uint16_t>(height);
}

void WiiUGXSetDispCopyDst(uint32_t width, uint32_t height) {
    g_copyState.dispDestWidth = static_cast<uint16_t>(width);
    g_copyState.dispDestHeight = static_cast<uint16_t>(height);
}

void WiiUGXSetTexCopySrc(uint32_t left, uint32_t top, uint32_t width, uint32_t height) {
    g_copyState.texLeft = static_cast<uint16_t>(left);
    g_copyState.texTop = static_cast<uint16_t>(top);
    g_copyState.texWidth = static_cast<uint16_t>(width);
    g_copyState.texHeight = static_cast<uint16_t>(height);
}

void WiiUGXSetTexCopyDst(uint32_t width, uint32_t height, uint32_t format, uint32_t mipmap) {
    g_copyState.texDestWidth = static_cast<uint16_t>(width);
    g_copyState.texDestHeight = static_cast<uint16_t>(height);
    g_copyState.texFormat = format;
    g_copyState.texMipmap = mipmap != 0;
}

void WiiUGXSetCopyFilter(uint32_t, uint32_t, uint32_t, uint32_t) {}
void WiiUGXSetDispCopyGamma(uint32_t gamma) { g_copyState.gamma = gamma; }
extern uint16_t g_gameDispHeight, g_gameDispDestHeight;
uint32_t WiiUGXSetDispCopyYScale(float scale) {
    if (scale <= 0.0f) {
        return g_gameDispDestHeight;
    }
    const float scaled = static_cast<float>(g_gameDispHeight) * scale;
    return static_cast<uint32_t>(scaled + 0.5f);
}

void WiiUGXCopyTex(uint32_t destination, uint32_t clear) {
    // The trace-mode renderer is intentionally disabled, but keep all copy
    // state and the ABI boundary valid so CPU-side startup can continue.
    static const bool realCopies = WiiUDebugFlag && WiiUDebugFlag("efb_copy_draw");
    if (realCopies) {
        WiiU::GX2Renderer::CopyEfbToTexture(destination, g_copyState.texLeft, g_copyState.texTop,
                                            g_copyState.texWidth, g_copyState.texHeight);
    } else {
        WiiU::GX2::RegisterNativeEfbCopy(destination);
        g_wiiuSuppressDraws = g_wiiuSuppressDraws ? 0u : 1u;
    }
    // The offscreen pass that fed this copy was drawn into the visible picture (there is no
    // separate EFB here). Wipe it so the scene starts clean, as the hardware copy-clear would.
    static const bool clearAfter = WiiUDebugFlag && WiiUDebugFlag("clear_after_copy");
    if (clearAfter) WiiU::GX2Renderer::QueueClear(0.0f, 0.0f, 0.0f, 1.0f);
    uint32_t& logged = g_texCopiesLogged;
    // Log every draw of the rest of the frame once, starting at the 21st copy.
    if (logged == 20) g_wiiuDrawLogWindow = 1;
    if (logged < 40) {
        ++logged;
        WiiUNativeLog("gx: GXCopyTex #%u src %u,%u %ux%u -> dst %ux%u fmt=%u mip=%d at %08X clear=%u frame=%u",
                      logged, g_copyState.texLeft, g_copyState.texTop, g_copyState.texWidth,
                      g_copyState.texHeight, g_copyState.texDestWidth, g_copyState.texDestHeight,
                      g_copyState.texFormat, g_copyState.texMipmap ? 1 : 0, destination, clear,
                      WiiU::GX2Presentation::PresentedFrames());
        float vp[6]{};
        WiiUGetGXViewport(vp);
        const auto& st = WiiU::GX2::g_nativeTextureStats;
        WiiUNativeLog("gx:   at copy: draws so far tex=%u untex=%u viewport %.0f,%.0f %.0fx%.0f",
                      st.drawsTextured, st.drawsUntextured, vp[0], vp[1], vp[2], vp[3]);
    }
}

void WiiUGXPokeColorUpdate(uint32_t enabled) { g_colorUpdate = enabled != 0; }
void WiiUGXPokeDstAlpha(uint32_t enabled, uint32_t alpha) {
    g_dstAlpha = enabled != 0 ? (alpha & 0xFFu) : 0;
}
void WiiUGXPokeDither(uint32_t enabled) { g_dither = enabled != 0; }
void WiiUGXPokeZMode(uint32_t compareEnabled, uint32_t function, uint32_t updateEnabled) {
    g_depthCompare = compareEnabled != 0;
    g_depthFunction = function;
    g_depthUpdate = updateEnabled != 0;
}

extern "C" void OS_HLE_ServiceAsyncInterrupts() __attribute__((weak));
extern "C" uint64_t g_wiiuRenderBusyTicks, g_wiiuRenderWaitTicks;  // gx2_renderer.cpp
extern "C" volatile uint32_t g_wiiuDiag[8] __attribute__((weak));

void WiiUGXCopyDispGx(uint32_t xfbAddress, uint32_t clear);
// Game-thread frame intervals (CopyDisp to CopyDisp): frames that took 2 retraces (<42 ms),
// 3 (<58 ms) or more, and the longest one. Logged with the prof lines ("prof: frames ...").
static volatile uint32_t g_frameHist[3];
static volatile uint32_t g_frameMaxUs;
void WiiUGXCopyDisp(uint32_t xfbAddress, uint32_t clear)
{
    {
        static OSTime last = 0;
        const OSTime now = OSGetTime();
        if (last != 0) {
            const uint32_t us = static_cast<uint32_t>(OSTicksToMicroseconds(now - last));
            ++g_frameHist[us < 42000u ? 0 : (us < 58000u ? 1 : 2)];
            if (us > g_frameMaxUs) g_frameMaxUs = us;
        }
        last = now;
    }
    if (g_wiiuDiag) ++g_wiiuDiag[4];
    if (OS_HLE_ServiceAsyncInterrupts) OS_HLE_ServiceAsyncInterrupts();
    GxQueue::Deferred<&WiiUGXCopyDispGx>::Call(xfbAddress, clear);
}
void WiiUGXCopyDispGx(uint32_t xfbAddress, uint32_t clear)
{
    // GX2 draws are already submitted to the active TV frame. The guest XFB
    // address and EFB clear request have no backing surface in this direct path.
    (void)clear;
    const OSTime presentStart = OSGetTime();
    const bool presented = WiiU::GX2Presentation::AdvanceTVFrame();
    ++WiiU::GX2::g_nativeTexMemoClock;
    g_wiiuProfTicks[3] += static_cast<uint64_t>(OSGetTime() - presentStart);
    {
        static OSTime windowStart = 0;
        static uint32_t windowFrames = 0;
        const OSTime now = OSGetTime();
        if (windowStart == 0) windowStart = now;
        if (++windowFrames == 120) {
            const auto ms = [](uint64_t ticks) {
                return static_cast<double>(OSTicksToMicroseconds(ticks)) / 1000.0 / 120.0;
            };
            WiiUNativeLog("prof: per frame %.1f ms | draw %.1f ms (%u draws, %u verts) | texload %.1f ms | "
                          "vi wait %.1f ms | present %.1f ms | begin..end %.1f ms",
                          ms(static_cast<uint64_t>(now - windowStart)), ms(g_wiiuProfTicks[0]),
                          g_wiiuProfCounts[0] / 120u, g_wiiuProfCounts[1] / 120u, ms(g_wiiuProfTicks[1]),
                          ms(g_wiiuProfTicks[2]), ms(g_wiiuProfTicks[3]), ms(g_wiiuProfTicks[4]));
            WiiUNativeLog("prof: frames 2-retrace %u 3-retrace %u longer %u | longest %.1f ms",
                          g_frameHist[0], g_frameHist[1], g_frameHist[2], g_frameMaxUs / 1000.0);
            g_frameHist[0] = g_frameHist[1] = g_frameHist[2] = 0;
            g_frameMaxUs = 0;
            WiiUNativeLog("prof: dl draws %.1f ms (%u verts, %u fast, %u cached), decode loop %.1f ms | emitVertex ~%.1f ms (%u verts) | fifo packets %.1f ms (%u verts)",
                          ms(g_wiiuProfDl[0]), static_cast<unsigned>(g_wiiuProfDl[1] / 120u), static_cast<unsigned>(g_wiiuProfDlFastVerts / 120u), static_cast<unsigned>(g_wiiuProfDl[4] / 120u), ms(g_wiiuProfDlLoop),
                          ms(g_wiiuProfDl[2]), static_cast<unsigned>(g_wiiuProfDl[3] / 120u), ms(g_wiiuProfDl[6]), static_cast<unsigned>(g_wiiuProfDl[7] / 120u));
            WiiUNativeLog("prof: dl split (ms): capture %.1f plans %.1f statehash %.1f missbook %.1f begin %.1f end %.1f restore %.1f | %u draws | packet end %.1f (%u packets) | GXEnd store %.1f draw %.1f",
                          ms(g_wiiuProfFine[0]), ms(g_wiiuProfFine[1]), ms(g_wiiuProfFine[2]), ms(g_wiiuProfFine[3]),
                          ms(g_wiiuProfFine[4]), ms(g_wiiuProfFine[5]), ms(g_wiiuProfFine[6]),
                          static_cast<unsigned>(g_wiiuProfFine[7] / 120u), ms(g_wiiuProfFine[9]),
                          static_cast<unsigned>(g_wiiuProfFine[10] / 120u), ms(g_wiiuProfFine[8]), ms(g_wiiuProfFine[11]));
            for (auto& v : g_wiiuProfFine) v = 0;
            WiiUNativeLog("prof: record (ms/frame): images %.1f state %.1f verts %.1f push %.1f | %u draws, %u KB verts, state %u B each",
                          ms(g_wiiuProfRec[0]), ms(g_wiiuProfRec[1]), ms(g_wiiuProfRec[2]), ms(g_wiiuProfRec[3]),
                          static_cast<unsigned>(g_wiiuProfRec[5] / 120u), static_cast<unsigned>(g_wiiuProfRec[4] / 120u / 1024u),
                          WiiURecordStateBytes());
            for (auto& v : g_wiiuProfRec) v = 0;
            WiiUNativeLog("prof: dl decode raw %.1f ms (%u verts), lit/cpu %.1f ms (%u verts) | raw rejects/frame: lit %u colortexgen %u xf %u",
                          ms(g_wiiuProfDlRawLoop), static_cast<unsigned>(g_wiiuProfDlRawVerts / 120u),
                          ms(g_wiiuProfDlLoop - g_wiiuProfDlRawLoop), static_cast<unsigned>((g_wiiuProfDlFastVerts - g_wiiuProfDlRawVerts) / 120u),
                          g_wiiuRawReject[0] / 120u, g_wiiuRawReject[1] / 120u, g_wiiuRawReject[2] / 120u);
            g_wiiuProfDlRawLoop = g_wiiuProfDlRawVerts = 0;
            for (auto& v : g_wiiuRawReject) v = 0;
            WiiUNativeLog("prof: cache hash %.1f ms, hits %.1f ms | verts/frame: miss-stored %u, no plan %u, mtxidx %u, lit %u, badidx %u | fifo cached %u | gpu draws %u",
                          ms(g_wiiuProfX[0]), ms(g_wiiuProfX[1]), static_cast<unsigned>(g_wiiuProfX[2] / 120u),
                          static_cast<unsigned>(g_wiiuProfX[3] / 120u), static_cast<unsigned>(g_wiiuProfX[4] / 120u),
                          static_cast<unsigned>(g_wiiuProfX[5] / 120u), static_cast<unsigned>(g_wiiuProfX[6] / 120u), static_cast<unsigned>(g_wiiuProfX[7] / 120u), g_wiiuGpuDraws / 120u);
            g_wiiuGpuDraws = 0;
            WiiUNativeLog("prof: vertex memo hits %u digests %u stale %u entries %u (per frame)",
                          g_wiiuMemoStats[0] / 120u, g_wiiuMemoStats[1] / 120u, g_wiiuMemoStats[2], g_wiiuMemoStats[3]);
            g_wiiuMemoStats[0] = g_wiiuMemoStats[1] = 0;
            {
                auto& ts = WiiU::GX2::g_nativeTexMemoStats;
                WiiUNativeLog("prof: texture memo hits %u hashes %u (per frame) stale %u", ts[0] / 120u, ts[1] / 120u, ts[2]);
                ts[0] = ts[1] = 0;
            }
            WiiUNativeLog("prof: render thread busy %.1f ms (flip wait %.1f ms) | game waited for it %.1f ms",
                          ms(g_wiiuRenderBusyTicks), ms(g_wiiuFlipWaitTicks), ms(g_wiiuRenderWaitTicks));
            g_wiiuFlipWaitTicks = 0;
            g_wiiuRenderBusyTicks = g_wiiuRenderWaitTicks = 0;
            WiiUNativeLog("prof: gx thread %s busy %.1f ms | game waited for it %.1f ms (%u drains)",
                          GxQueue::g_running ? "on core 0" : "off", ms(g_wiiuGxBusyTicks), ms(g_wiiuGxDrainTicks),
                          static_cast<unsigned>(g_wiiuGxDrains / 120u));
            WiiUNativeLog("prof: gx waits/frame: init %u %.1f ms | breakpt %u %.1f ms | drawsync %u %.1f ms | drawdone %u %.1f ms",
                          unsigned(g_wiiuGxSite[0][0] / 120u), ms(g_wiiuGxSite[0][1]), unsigned(g_wiiuGxSite[1][0] / 120u), ms(g_wiiuGxSite[1][1]),
                          unsigned(g_wiiuGxSite[2][0] / 120u), ms(g_wiiuGxSite[2][1]), unsigned(g_wiiuGxSite[3][0] / 120u), ms(g_wiiuGxSite[3][1]));
            for (auto& site : g_wiiuGxSite) site[0] = site[1] = 0;
            for (auto& e : g_wiiuDrawSyncLr) {
                if (e[0] != 0) WiiUNativeLog("prof: drawsync caller %08X x%u %.2f ms", e[0], e[1] / 120u, ms(e[2]));
                e[0] = e[1] = e[2] = 0;
            }
            WiiUNativeLog("prof: gx records/frame: fifo words %u | bursts %u %.1f ms | calls %u %.1f ms",
                          g_wiiuGxRecCount[0] / 120u, g_wiiuGxRecCount[1] / 120u, ms(g_wiiuGxRecTicks[1]),
                          g_wiiuGxRecCount[2] / 120u, ms(g_wiiuGxRecTicks[2]));
            for (uint32_t k = 0; k < 3u; ++k) g_wiiuGxRecCount[k] = 0, g_wiiuGxRecTicks[k] = 0;
            for (uint32_t k = 0; k < 64u; ++k) {
                if (g_wiiuGxFnKey[k] != 0 && g_wiiuGxFnTicks[k] > 0)
                    WiiUNativeLog("prof: gx call %08X x%u %.2f ms", g_wiiuGxFnKey[k], g_wiiuGxFnCount[k] / 120u, ms(g_wiiuGxFnTicks[k]));
                g_wiiuGxFnKey[k] = 0; g_wiiuGxFnTicks[k] = 0; g_wiiuGxFnCount[k] = 0;
            }
            g_wiiuGxBusyTicks = g_wiiuGxDrainTicks = 0;
            g_wiiuGxDrains = 0;
            WiiUNativeLog("prof: misses by cause (verts/frame): state %u, data %u, both %u, same-key %u",
                          static_cast<unsigned>(g_wiiuProfMissState / 120u), static_cast<unsigned>(g_wiiuProfMissData / 120u),
                          static_cast<unsigned>(g_wiiuProfMissBoth / 120u), static_cast<unsigned>(g_wiiuProfMissSame / 120u));
            WiiUNativeLog("prof: state changes since an earlier frame (verts/frame): channels %u, texgen %u, texmtx %u, posttex %u",
                          static_cast<unsigned>(g_wiiuProfStatePart[0] / 120u), static_cast<unsigned>(g_wiiuProfStatePart[1] / 120u),
                          static_cast<unsigned>(g_wiiuProfStatePart[2] / 120u), static_cast<unsigned>(g_wiiuProfStatePart[3] / 120u));
            for (auto& v : g_wiiuProfStatePart) v = 0;
            g_wiiuProfMissState = g_wiiuProfMissData = g_wiiuProfMissBoth = g_wiiuProfMissSame = 0;
            for (auto& v : g_wiiuProfX) v = 0;
            g_wiiuProfDlLoop = 0;
            g_wiiuProfDlFastVerts = 0;
            {
                uint32_t mode = 0;
                // No SD access during play unless gx_debug.flag is set (SD I/O mid-game can stall the console).
                static const bool gxDebug = WiiUDebugFlag && WiiUDebugFlag("gx_debug");
                if (std::FILE* f = gxDebug ? std::fopen("/vol/external01/wiiu/apps/scooby_refrightened_wiiu/prof_mode.txt", "rb") : nullptr) {
                    char buf[8]{};
                    std::fread(buf, 1, sizeof(buf) - 1, f);
                    std::fclose(f);
                    mode = static_cast<uint32_t>(std::strtoul(buf, nullptr, 10));
                }
                // prof_cycle.flag: rotate 0 (normal), 1 (no EmitVertex), 4 (parse only) per window, so
                // one run measures the parse, the GX calls and the vertex build. Geometry vanishes in 1/4.
                static const bool cycle = WiiUDebugFlag && WiiUDebugFlag("prof_cycle");
                static uint32_t cycleWindow = 0;
                if (cycle) { static const uint32_t modes[3] = {0u, 1u, 4u}; mode = modes[cycleWindow++ % 3u]; }
                if (mode != g_wiiuProfMode) WiiUNativeLog("prof: mode %u -> %u", g_wiiuProfMode, mode);
                g_wiiuProfMode = mode;
            }
            for (auto& t : g_wiiuProfDl) t = 0;
            for (auto& t : g_wiiuProfTicks) t = 0;
            for (auto& c : g_wiiuProfCounts) c = 0;
            windowFrames = 0;
            windowStart = now;
        }
    }
    static uint32_t copies = 0;
    ++copies;
    if (g_wiiuSuppressDraws) {
        g_wiiuSuppressDraws = 0;
        static uint32_t unpaired = 0;
        if (++unpaired <= 4) WiiUNativeLog("gx: GXCopyTex without a partner before CopyDisp (#%u)", unpaired);
    }
    g_wiiuFrameDrawIndex = 0;
    {
        // Register audit: every BP/XF register the game has written, with count and last value.
        static uint32_t auditFrames = 0;
        if (++auditFrames == 900u || auditFrames == 2400u) {
            char line[512];
            size_t len = 0;
            for (uint32_t r = 0; r < 256u; ++r) {
                if (!g_wiiuBpWrites[r]) continue;
                len += std::snprintf(line + len, sizeof(line) - len, " %02X:%u=%06X", r, g_wiiuBpWrites[r], g_wiiuBpLast[r]);
                if (len > 420) { WiiUNativeLog("audit bp%s", line); len = 0; }
            }
            if (len) WiiUNativeLog("audit bp%s", line);
            len = 0;
            for (uint32_t r = 0; r < 0x60u; ++r) {
                if (!g_wiiuXfRegWrites[r]) continue;
                len += std::snprintf(line + len, sizeof(line) - len, " %04X:%u=%08X", 0x1000u + r, g_wiiuXfRegWrites[r], g_wiiuXfRegLast[r]);
                if (len > 420) { WiiUNativeLog("audit xf%s", line); len = 0; }
            }
            if (len) WiiUNativeLog("audit xf%s", line);
            WiiUNativeLog("audit xfmem words: 000=%u 100=%u 200=%u 300=%u 400=%u 500=%u 600=%u 700=%u",
                          g_wiiuXfMemWrites[0], g_wiiuXfMemWrites[1], g_wiiuXfMemWrites[2], g_wiiuXfMemWrites[3],
                          g_wiiuXfMemWrites[4], g_wiiuXfMemWrites[5], g_wiiuXfMemWrites[6], g_wiiuXfMemWrites[7]);
        }
    }
    {
        static uint32_t skipPolls = 0;
        static const bool gxDebug = WiiUDebugFlag && WiiUDebugFlag("gx_debug");  // test files polled from SD
        if (gxDebug && ++skipPolls % 30u == 0u) {
            g_wiiuSkipDrawFirst = 0xFFFFFFFFu; g_wiiuSkipDrawLast = 0;
            if (std::FILE* f = std::fopen("/vol/external01/wiiu/apps/scooby_refrightened_wiiu/skip_draws.txt", "r")) {
                unsigned a = 0, b = 0;
                if (std::fscanf(f, "%u %u", &a, &b) == 2) { g_wiiuSkipDrawFirst = a; g_wiiuSkipDrawLast = b; }
                std::fclose(f);
            }
            if (std::FILE* f = std::fopen("/vol/external01/wiiu/apps/scooby_refrightened_wiiu/dump_draw.txt", "r")) {
                unsigned a = 0;
                if (std::fscanf(f, "%u", &a) == 1) g_wiiuDumpDraw = a;
                std::fclose(f);
                std::remove("/vol/external01/wiiu/apps/scooby_refrightened_wiiu/dump_draw.txt");
            }
        }
    }
    // draw_log_now.flag (created by hand while the game runs): log every draw of one frame.
    {
        static uint32_t polls = 0;
        static const bool gxDebug = WiiUDebugFlag && WiiUDebugFlag("gx_debug");
        if (gxDebug && g_wiiuDrawLogWindow == 0 && ++polls % 60u == 0u && WiiUDebugFlag("draw_log_now")) {
            std::remove("/vol/external01/wiiu/apps/scooby_refrightened_wiiu/draw_log_now.flag");
            g_wiiuDrawLogWindow = 1;
        }
    }
    // Draw log window: 1 = armed by GXCopyTex, 2 = logging this whole frame.
    if (g_wiiuDrawLogWindow == 2) {
        g_wiiuDrawLogWindow = 0;
        WiiUNativeLog("gx: draw log window closed at CopyDisp");
    } else if (g_wiiuDrawLogWindow == 1) {
        g_wiiuDrawLogWindow = 2;
        WiiUNativeLog("gx: draw log window opened at CopyDisp");
    }
    if (g_texCopiesLogged > 0 && g_texCopiesLogged < 40) {
        const auto& st = WiiU::GX2::g_nativeTextureStats;
        WiiUNativeLog("gx: CopyDisp #%u clear=%u draws so far tex=%u untex=%u", copies, clear,
                      st.drawsTextured, st.drawsUntextured);
    }
    if (copies <= 3 || copies % 600 == 0) {
        const auto& st = WiiU::GX2::g_nativeTextureStats;
        WiiUNativeLog("gx: GXCopyDisp #%u xfb=%08X presented=%d frames=%u tex stored=%u (bp %u) cached=%u rejected=%u "
                      "invalidates=%u draws textured=%u untextured=%u", copies, xfbAddress,
                      presented ? 1 : 0, WiiU::GX2Presentation::PresentedFrames(), st.stored, WiiUBpTextureLoads(), st.cacheHits, st.rejected,
                      st.invalidates, st.drawsTextured, st.drawsUntextured);
    }
}

uint16_t g_gameDispHeight = 480, g_gameDispDestHeight = 480;  // game-thread view of g_copyState
void WiiUGXSetDispCopySrc_GxQ(uint32_t l, uint32_t t, uint32_t w, uint32_t h) {
    g_gameDispHeight = static_cast<uint16_t>(h);
    GxQueue::Deferred<&WiiUGXSetDispCopySrc>::Call(l, t, w, h);
}
void WiiUGXSetDispCopyDst_GxQ(uint32_t w, uint32_t h) {
    g_gameDispDestHeight = static_cast<uint16_t>(h);
    GxQueue::Deferred<&WiiUGXSetDispCopyDst>::Call(w, h);
}
PPC_NATIVE_OVERRIDE_VOID(800FE5E4, WiiUGXSetDispCopySrc_GxQ,
                         (uint32_t l, uint32_t t, uint32_t w, uint32_t h),
                         (l, t, w, h));
PPC_NATIVE_OVERRIDE_VOID(800FE764, WiiUGXSetDispCopyDst_GxQ,
                         (uint32_t w, uint32_t h), (w, h));
static void WiiUGXSetTexCopySrc_GxQ(uint32_t l, uint32_t t, uint32_t w, uint32_t h) { GxQueue::Deferred<&WiiUGXSetTexCopySrc>::Call(l, t, w, h); }
PPC_NATIVE_OVERRIDE_VOID(800FE6A4, WiiUGXSetTexCopySrc_GxQ, (uint32_t l, uint32_t t, uint32_t w, uint32_t h), (l, t, w, h));
static void WiiUGXSetTexCopyDst_GxQ(uint32_t w, uint32_t h, uint32_t f, uint32_t m) { GxQueue::Deferred<&WiiUGXSetTexCopyDst>::Call(w, h, f, m); }
PPC_NATIVE_OVERRIDE_VOID(800FE7A8, WiiUGXSetTexCopyDst_GxQ, (uint32_t w, uint32_t h, uint32_t f, uint32_t m), (w, h, f, m));
static void WiiUGXSetCopyFilter_GxQ(uint32_t aa, uint32_t sp, uint32_t vf, uint32_t vfp) { GxQueue::Deferred<&WiiUGXSetCopyFilter>::Call(aa, sp, vf, vfp); }
PPC_NATIVE_OVERRIDE_VOID(800FEAFC, WiiUGXSetCopyFilter_GxQ, (uint32_t aa, uint32_t sp, uint32_t vf, uint32_t vfp), (aa, sp, vf, vfp));
static void WiiUGXSetDispCopyGamma_GxQ(uint32_t gamma) { GxQueue::Deferred<&WiiUGXSetDispCopyGamma>::Call(gamma); }
PPC_NATIVE_OVERRIDE_VOID(800FED24, WiiUGXSetDispCopyGamma_GxQ, (uint32_t gamma), (gamma));
PPC_NATIVE_OVERRIDE(800FE9C0, WiiUGXSetDispCopyYScale, uint32_t,
                    (float scale), (scale));
static void WiiUGXCopyTex_GxQ(uint32_t destination, uint32_t clear) { GxQueue::Deferred<&WiiUGXCopyTex>::Call(destination, clear); }
PPC_NATIVE_OVERRIDE_VOID(800FEEB0, WiiUGXCopyTex_GxQ, (uint32_t destination, uint32_t clear), (destination, clear));
static void WiiUGXPokeColorUpdate_GxQ(uint32_t enabled) { GxQueue::Deferred<&WiiUGXPokeColorUpdate>::Call(enabled); }
PPC_NATIVE_OVERRIDE_VOID(800FE004, WiiUGXPokeColorUpdate_GxQ, (uint32_t enabled), (enabled));
static void WiiUGXPokeDstAlpha_GxQ(uint32_t enabled, uint32_t alpha) { GxQueue::Deferred<&WiiUGXPokeDstAlpha>::Call(enabled, alpha); }
PPC_NATIVE_OVERRIDE_VOID(800FE020, WiiUGXPokeDstAlpha_GxQ, (uint32_t enabled, uint32_t alpha), (enabled, alpha));
static void WiiUGXPokeDither_GxQ(uint32_t enabled) { GxQueue::Deferred<&WiiUGXPokeDither>::Call(enabled); }
PPC_NATIVE_OVERRIDE_VOID(800FE034, WiiUGXPokeDither_GxQ, (uint32_t enabled), (enabled));
static void WiiUGXPokeZMode_GxQ(uint32_t compareEnabled, uint32_t function, uint32_t updateEnabled) { GxQueue::Deferred<&WiiUGXPokeZMode>::Call(compareEnabled, function, updateEnabled); }
PPC_NATIVE_OVERRIDE_VOID(800FE050, WiiUGXPokeZMode_GxQ, (uint32_t compareEnabled, uint32_t function, uint32_t updateEnabled), (compareEnabled, function, updateEnabled));
}

// Night of 100 Frights GIHE78 GXCopyDisp entry, matching gx_copy.cpp's HLE.
PPC_NATIVE_OVERRIDE_VOID(800FED40, WiiUGXCopyDisp,
                         (uint32_t xfbAddress, uint32_t clear),
                         (xfbAddress, clear));


// ============================================================================
// GX queue / GX thread (see hle/gx/gx_queue.h).
// ============================================================================
#include <coreinit/event.h>
#include <coreinit/thread.h>
extern "C" void WiiUStopAtExit(OSThread* thread);  // native_game_main.cpp
#include <coreinit/time.h>
#include <atomic>
#include <malloc.h>

extern "C" uint32_t g_gxDiagState;
extern "C" volatile uint32_t g_gxPhase;
extern "C" uint64_t g_wiiuGxRecTicks[3] = {}, g_wiiuGxFnTicks[64] = {};
extern "C" uint32_t g_wiiuGxRecCount[3] = {}, g_wiiuGxFnKey[64] = {}, g_wiiuGxFnCount[64] = {};
extern "C" uint64_t g_wiiuGxBusyTicks = 0, g_wiiuGxDrainTicks = 0;
extern "C" uint32_t g_wiiuGxDrains = 0;
extern "C" uint64_t g_wiiuGxSite[4][2] = {};
extern "C" void GxQueueExecFifo(uint32_t val, uint32_t sizeBytes);           // gx_fifo.cpp
extern "C" void GxQueueExecBurst(const uint8_t* data, uint32_t sizeBytes);   // gx_fifo.cpp
extern "C" void GxQueueExecFifoRun(const uint32_t* values, uint32_t count);  // gx_fifo.cpp

namespace GxQueue {
uintptr_t g_gxStackLo = 0, g_gxStackHi = 0;
bool g_running = false;
}

namespace {
constexpr uint32_t kRingWords = 1u << 20;  // 4 MB
constexpr uint32_t kRingMask = kRingWords - 1u;
constexpr uint32_t kMaxBurstBytes = 256u * 1024u;
enum : uint32_t { kRecFifo = 1, kRecBurst = 2, kRecCall = 3, kRecRun = 4, kRecWrap = 0xFF };
constexpr uint32_t kMaxRunWords = 256;

uint32_t* g_ring = nullptr;
std::atomic<uint32_t> g_write{0};   // producer: next free word (free-running)
std::atomic<uint32_t> g_read{0};    // consumer: first unexecuted word
uint32_t g_reserve = 0;             // producer-local copy of g_write
std::atomic<bool> g_consumerWaiting{false};
std::atomic<bool> g_drainWaiting{false};
OSEvent g_workEvent, g_idleEvent;
OSThread* g_gxThread = nullptr;

// Reserve `words` contiguous words; returns a pointer into the ring at the reserved place.
uint32_t* Reserve(uint32_t words) {
    for (;;) {
        uint32_t pos = g_reserve & kRingMask;
        uint32_t need = words;
        const bool wrap = pos + words > kRingWords;
        if (wrap) need += kRingWords - pos;
        if (kRingWords - (g_reserve - g_read.load(std::memory_order_acquire)) > need) {
            if (wrap) {
                g_ring[pos] = kRecWrap << 24;
                g_reserve += kRingWords - pos;
            }
            return g_ring + (g_reserve & kRingMask);
        }
        if (g_consumerWaiting.load()) OSSignalEvent(&g_workEvent);
        OSSleepTicks(OSMicrosecondsToTicks(50));
    }
}
void Publish(uint32_t words) {
    g_reserve += words;
    g_write.store(g_reserve, std::memory_order_seq_cst);
    if (g_consumerWaiting.load(std::memory_order_seq_cst)) OSSignalEvent(&g_workEvent);
}

int GxThreadMain(int, void*) {
    for (;;) {
        uint32_t r = g_read.load(std::memory_order_relaxed);
        if (r == g_write.load(std::memory_order_acquire)) {
            if (g_drainWaiting.load()) OSSignalEvent(&g_idleEvent);
            g_consumerWaiting.store(true, std::memory_order_seq_cst);
            g_gxDiagState = 1;
            g_gxPhase = 0;
            if (r == g_write.load(std::memory_order_seq_cst)) OSWaitEvent(&g_workEvent);
            g_gxDiagState = 2;
            g_consumerWaiting.store(false, std::memory_order_seq_cst);
            continue;
        }
        const OSTime start = OSGetTime();
        // Run everything available before publishing progress once.
        const uint32_t end = g_write.load(std::memory_order_acquire);
        while (r != end) {
            const uint32_t* rec = g_ring + (r & kRingMask);
            const uint32_t header = rec[0];
            const uint32_t type = header >> 24, len = header & 0xFFFFFFu;
            switch (type) {
            case kRecWrap: r += kRingWords - (r & kRingMask); continue;
            case kRecFifo: g_gxPhase = 1; GxQueueExecFifo(rec[1], len); ++g_wiiuGxRecCount[0]; r += 2; break;
            case kRecRun: g_gxPhase = 1; GxQueueExecFifoRun(rec + 1, len); g_wiiuGxRecCount[0] += len; r += 1 + len; break;
            case kRecBurst: {
                g_gxPhase = 2;
                const OSTime t0 = OSGetTime();
                GxQueueExecBurst(reinterpret_cast<const uint8_t*>(rec + 1), len);
                g_wiiuGxRecTicks[1] += static_cast<uint64_t>(OSGetTime() - t0);
                ++g_wiiuGxRecCount[1];
                r += 1 + (len + 3u) / 4u;
                break;
            }
            case kRecCall: {
                auto fn = reinterpret_cast<void (*)(const uint32_t*)>(static_cast<uintptr_t>(rec[1]));
                g_gxPhase = 3;
                const OSTime t0 = OSGetTime();
                fn(rec + 2);
                const uint64_t dt = static_cast<uint64_t>(OSGetTime() - t0);
                g_wiiuGxRecTicks[2] += dt;
                ++g_wiiuGxRecCount[2];
                // Per-function totals, to name the expensive deferred calls.
                const uint32_t key = rec[1];
                uint32_t slot = (key >> 2) & 63u;
                for (uint32_t probe = 0; probe < 64u; ++probe, slot = (slot + 1u) & 63u) {
                    if (g_wiiuGxFnKey[slot] == key || g_wiiuGxFnKey[slot] == 0) { g_wiiuGxFnKey[slot] = key; g_wiiuGxFnTicks[slot] += dt; ++g_wiiuGxFnCount[slot]; break; }
                }
                r += 2 + len;
                break;
            }
            default: WiiUNativeLog("gx thread: bad record %08X at %u", header, r); r = end; break;
            }
            // Free space progressively so a large frame never stalls the producer for long.
            g_read.store(r, std::memory_order_release);
        }
        g_wiiuGxBusyTicks += static_cast<uint64_t>(OSGetTime() - start);
    }
    return 0;
}
} // namespace

extern "C" void WiiURenderDiag(uint32_t* out);
extern "C" uint32_t g_gxDiagState = 0;  // 1 waiting for work, 2 executing
extern "C" void WiiUGxQueueDiag() {
    uint32_t rd[4] = {};
    WiiURenderDiag(rd);
    WiiUNativeLog("gxq: running=%d read=%u write=%u reserve=%u consumerWaiting=%d drainWaiting=%d state=%u busyTicks=%llu render ready %u/%u free %u/%u",
                  GxQueue::g_running ? 1 : 0, g_read.load(), g_write.load(), g_reserve, g_consumerWaiting.load() ? 1 : 0,
                  g_drainWaiting.load() ? 1 : 0, g_gxDiagState, (unsigned long long)g_wiiuGxBusyTicks,
                  rd[0], rd[1], rd[2], rd[3]);
}
namespace {
// Consecutive 4-byte FIFO stores (vertex data, mostly) go into one run record, published when
// anything else is pushed, at a drain or swap point, or after kMaxRunWords. The word after a BP
// load byte (0x61) never joins a run: tokens and finish interrupts must reach the GX thread now.
uint32_t* g_run = nullptr;   // open run: header slot in the ring, words follow
uint32_t g_runWords = 0;
bool g_afterBpByte = false;
inline void CloseRun() {
    if (g_run == nullptr) return;
    g_run[0] = (kRecRun << 24) | g_runWords;
    g_run = nullptr;
    Publish(1 + g_runWords);
}
} // namespace
namespace GxQueue {
// Everything but "one more word into the open run". Kept out of line so the common case below
// is a few instructions: the game thread pushes ~17k words a frame, and the full version paid a
// static-guard isync and a five-register prologue for each one.
__attribute__((noinline)) static void PushFifoSlow(uint32_t value, uint32_t sizeBytes);
void PushFifo(uint32_t value, uint32_t sizeBytes) {
    // An open run implies no pending BP byte (a run is only opened without one, and one is only
    // set after closing the run); gx_no_runs never opens one.
    if (__builtin_expect(sizeBytes == 4 && g_run != nullptr && g_runWords + 1u < kMaxRunWords, 1)) {
        g_run[1 + g_runWords] = value;
        ++g_runWords;
        return;
    }
    PushFifoSlow(value, sizeBytes);
}
static void PushFifoSlow(uint32_t value, uint32_t sizeBytes) {
    static const bool noRuns = WiiUDebugFlag && WiiUDebugFlag("gx_no_runs");
    if (sizeBytes == 4 && !g_afterBpByte && !noRuns) {
        if (g_run == nullptr) { g_run = Reserve(1 + kMaxRunWords); g_runWords = 0; }
        g_run[1 + g_runWords] = value;
        if (++g_runWords == kMaxRunWords) CloseRun();
        return;
    }
    CloseRun();
    g_afterBpByte = sizeBytes == 1 && (value & 0xFFu) == 0x61u;
    uint32_t* p = Reserve(2);
    p[0] = (kRecFifo << 24) | sizeBytes;
    p[1] = value;
    Publish(2);
}
void PushBurst(const uint8_t* data, uint32_t sizeBytes) {
    // One word (a vertex colour, stored byte by byte by the game): part of the run like any other
    // word. As its own record it split every immediate-mode vertex into three published records.
    if (sizeBytes == 4u && !g_afterBpByte) {
        uint32_t word;
        std::memcpy(&word, data, 4);  // host order is big-endian
        PushFifo(word, 4u);
        return;
    }
    CloseRun();
    g_afterBpByte = false;
    while (sizeBytes > 0) {
        const uint32_t chunk = sizeBytes > kMaxBurstBytes ? kMaxBurstBytes : sizeBytes;
        const uint32_t words = 1u + (chunk + 3u) / 4u;
        uint32_t* p = Reserve(words);
        p[0] = (kRecBurst << 24) | chunk;
        std::memcpy(p + 1, data, chunk);
        Publish(words);
        data += chunk;
        sizeBytes -= chunk;
    }
}
// Vertices of an immediate-mode draw (RwIm3D: 36-byte vertices with position at 0, colour at 24 and
// texture coordinate at 28), written straight into the open run. `indices` may be null.
bool PushIm3dVertices(const uint8_t* vertices, const uint16_t* indices, uint32_t count, bool textured) {
    static const bool noRuns = WiiUDebugFlag && WiiUDebugFlag("gx_no_runs");
    if (g_afterBpByte || noRuns) return false;
    const uint32_t size = textured ? 6u : 4u;
    while (count != 0) {
        if (g_run != nullptr && g_runWords + size > kMaxRunWords) CloseRun();
        if (g_run == nullptr) { g_run = Reserve(1 + kMaxRunWords); g_runWords = 0; }
        uint32_t n = (kMaxRunWords - g_runWords) / size;
        if (n > count) n = count;
        uint32_t* out = g_run + 1 + g_runWords;
        for (uint32_t i = 0; i < n; ++i, out += size) {
            const uint32_t* v = reinterpret_cast<const uint32_t*>(indices ? vertices + *indices++ * 36u : vertices);
            if (!indices) vertices += 36u;
            out[0] = v[0]; out[1] = v[1]; out[2] = v[2]; out[3] = v[6];
            if (textured) { out[4] = v[7]; out[5] = v[8]; }
        }
        g_runWords += n * size;
        count -= n;
        if (g_runWords == kMaxRunWords) CloseRun();
    }
    return true;
}
void PushCall(void (*invoke)(const uint32_t*), const uint32_t* words, uint32_t count) {
    CloseRun();
    uint32_t* p = Reserve(2 + count);
    p[0] = (kRecCall << 24) | count;
    p[1] = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(invoke));
    if (count) std::memcpy(p + 2, words, count * 4u);
    Publish(2 + count);
}
void Drain(int site) {
    if (!Deferring()) return;
    CloseRun();
    ++g_wiiuGxDrains;
    ++g_wiiuGxSite[site & 3][0];
    if (g_read.load(std::memory_order_acquire) == g_write.load(std::memory_order_acquire)) return;
    const OSTime start = OSGetTime();
    g_drainWaiting.store(true, std::memory_order_seq_cst);
    while (g_read.load(std::memory_order_acquire) != g_write.load(std::memory_order_seq_cst)) {
        if (g_consumerWaiting.load()) OSSignalEvent(&g_workEvent);
        OSWaitEventWithTimeout(&g_idleEvent, OSMicrosecondsToTicks(500));
    }
    g_drainWaiting.store(false, std::memory_order_seq_cst);
    g_wiiuGxDrainTicks += static_cast<uint64_t>(OSGetTime() - start);
    g_wiiuGxSite[site & 3][1] += static_cast<uint64_t>(OSGetTime() - start);
}
void WaitUntil(bool (*done)(uint32_t), uint32_t arg, int site) {
    if (!Deferring()) return;
    CloseRun();
    ++g_wiiuGxDrains;
    ++g_wiiuGxSite[site & 3][0];
    if (done(arg)) return;
    const OSTime start = OSGetTime();
    while (!done(arg) && g_read.load(std::memory_order_acquire) != g_write.load(std::memory_order_seq_cst)) {
        if (g_consumerWaiting.load()) OSSignalEvent(&g_workEvent);
        OSSleepTicks(OSMicrosecondsToTicks(20));
    }
    g_wiiuGxDrainTicks += static_cast<uint64_t>(OSGetTime() - start);
    g_wiiuGxSite[site & 3][1] += static_cast<uint64_t>(OSGetTime() - start);
}
void SwapPoint() {
    static const bool fullSync = WiiUDebugFlag && WiiUDebugFlag("gx_sync_swap");
    if (!Deferring()) return;
    CloseRun();
    if (fullSync) { Drain(1); return; }
    static uint32_t s_prevMark = 0;
    static bool s_havePrev = false;
    ++g_wiiuGxSite[1][0];
    if (s_havePrev && static_cast<int32_t>(g_read.load(std::memory_order_acquire) - s_prevMark) < 0) {
        const OSTime start = OSGetTime();
        g_drainWaiting.store(true, std::memory_order_seq_cst);
        while (static_cast<int32_t>(g_read.load(std::memory_order_acquire) - s_prevMark) < 0) {
            if (g_consumerWaiting.load()) OSSignalEvent(&g_workEvent);
            OSWaitEventWithTimeout(&g_idleEvent, OSMicrosecondsToTicks(200));
        }
        g_drainWaiting.store(false, std::memory_order_seq_cst);
        const uint64_t waited = static_cast<uint64_t>(OSGetTime() - start);
        g_wiiuGxDrainTicks += waited;
        g_wiiuGxSite[1][1] += waited;
    }
    s_prevMark = g_reserve;
    s_havePrev = true;
}
void Start() {
    if (WiiUDebugFlag && WiiUDebugFlag("gx_thread_off")) {
        WiiUNativeLog("boot: gx thread off (gx_thread_off.flag)");
        return;
    }
    constexpr uint32_t kStackSize = 512u * 1024u;
    g_ring = static_cast<uint32_t*>(memalign(64, kRingWords * 4u));
    auto* stack = static_cast<uint8_t*>(memalign(16, kStackSize));
    g_gxThread = static_cast<OSThread*>(memalign(16, sizeof(OSThread)));
    if (!g_ring || !stack || !g_gxThread) {
        WiiUNativeLog("boot: gx thread could not allocate; running GX on the game thread");
        return;
    }
    OSInitEvent(&g_workEvent, FALSE, OS_EVENT_MODE_AUTO);
    OSInitEvent(&g_idleEvent, FALSE, OS_EVENT_MODE_AUTO);
    if (!OSCreateThread(g_gxThread, GxThreadMain, 0, nullptr, stack + kStackSize, kStackSize, 15,
                        (WiiUDebugFlag && WiiUDebugFlag("gx_core2")) ? OS_THREAD_ATTRIB_AFFINITY_CPU2 : OS_THREAD_ATTRIB_AFFINITY_CPU0)) {
        WiiUNativeLog("boot: gx thread create failed; running GX on the game thread");
        return;
    }
    OSSetThreadName(g_gxThread, "GX");
    g_gxStackLo = reinterpret_cast<uintptr_t>(stack);
    g_gxStackHi = reinterpret_cast<uintptr_t>(stack + kStackSize);
    g_running = true;
    WiiUStopAtExit(g_gxThread);
    OSResumeThread(g_gxThread);
    WiiUNativeLog("boot: gx thread on core %d", (WiiUDebugFlag && WiiUDebugFlag("gx_core2")) ? 2 : 0);
}
} // namespace GxQueue

// Native bodies for two NO100F loops (hooks: wiiu/tools/patch_no100f_shards.sh). Both return false
// to fall back to the translated code.
void* GuestToHostPtr(uint32_t addr, size_t len);
extern "C" bool WiiUGxFifoQueued();  // gx_fifo.cpp

// fn_80189758, the RwIm3D render node: its per-vertex loops after GXBegin. type is RenderWare's
// primitive type (1 line list, 2 polyline, 3 triangle list, 4 strip, 5 fan). im3d_native_off.flag.
extern "C" bool WiiUIm3dVertices(uint32_t vertices, uint32_t indices, uint32_t count, uint32_t type, uint32_t textured) {
    static const bool off = WiiUDebugFlag && WiiUDebugFlag("im3d_native_off");
    if (off || type < 1u || type > 5u || count == 0u || count > 0xFFFFu || !WiiUGxFifoQueued()) return false;
    if (type == 3u) count -= count % 3u;
    else if (type == 1u) count &= ~1u;
    if (count == 0u) return true;
    const uint16_t* idx = nullptr;
    uint32_t last = count - 1u;
    if (indices != 0u) {
        idx = static_cast<const uint16_t*>(GuestToHostPtr(indices, count * 2u));
        if (idx == nullptr || (indices & 1u) != 0u) return false;
        last = 0u;
        for (uint32_t i = 0; i < count; ++i) if (idx[i] > last) last = idx[i];
    }
    if ((vertices & 3u) != 0u) return false;
    const auto* v = static_cast<const uint8_t*>(GuestToHostPtr(vertices, (last + 1u) * 36u));
    return v != nullptr && GxQueue::PushIm3dVertices(v, idx, count, textured != 0u);
}

// fn_80016958 fills the largest free heap block with 0xDEADBEEF. The menus do that every frame, for
// several megabytes: 40% of their frame on the console. Fill it all when the block is new or was
// not seen for a second, then keep only its start and a rolling sixteenth up to date per call.
// heapfill_full.flag: always the original loop.
extern "C" bool WiiUFillFreeBlock(uint32_t block, uint32_t size) {
    static const bool off = WiiUDebugFlag && WiiUDebugFlag("heapfill_full");
    const uint32_t bytes = size & ~3u;
    if (off || bytes == 0u || (block & 3u) != 0u) return false;
    const uint32_t start = block + 24u;
    auto* host = static_cast<uint32_t*>(GuestToHostPtr(start, bytes));
    if (host == nullptr) return false;
    static uint32_t s_start = 0, s_end = 0, s_step = 0, s_logged = 0;
    static OSTime s_last = 0;
    const OSTime now = OSGetTime();
    const uint32_t end = start + bytes, words = bytes / 4u;
    const bool known = start >= s_start && end <= s_end && now - s_last < static_cast<OSTime>(OSSecondsToTicks(1));
    s_last = now;
    const auto fill = [host, words](uint32_t from, uint32_t to) {
        if (to > words) to = words;
        for (uint32_t i = from; i < to; ++i) host[i] = 0xDEADBEEFu;
    };
    if (!known) {
        s_start = start; s_end = end; s_step = 0;
        fill(0, words);
        if (s_logged < 10u) { ++s_logged; WiiUNativeLog("heapfill: block %08X, %u KB filled", block, bytes / 1024u); }
        return true;
    }
    fill(0, 16384u);
    const uint32_t part = words / 16u + 1u;
    fill(s_step * part, (s_step + 1u) * part);
    s_step = (s_step + 1u) & 15u;
    return true;
}
