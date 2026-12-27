#include <cstdio>
#include <limits>
#include "gx_internal.h"
#include "gx_stream_common.h"
#include "gx_cp_decode.h"
#include "isa/big_endian.h"
#include "recomp_mod_loader.h"

#if defined(__WIIU__)
extern "C" void WiiUSetGXTexCoord(uint32_t coord, float s, float t);
#endif

// Opcode constants and the stream helpers this file shares with gx_dl.cpp /
// gx_vertex.cpp; see gx_stream_common.h.
using namespace GxCmd;
using namespace GxStream;

HleGxState g_hleGxState;
// Last PE token (BP 0x48) seen in the gather pipe. Draws are consumed in order, so it is reached at once.
uint16_t g_gxPeToken = 0;
extern "C" uint64_t g_wiiuGxSite[4][2];

// NO100F GXReadDrawSync: reads __peReg[7]; no PE is emulated, so the boot GXInit wait spun forever.
// The token the GX thread has reached, as the PE register reads on hardware: the engine polls it to
// see how far the GPU got, so waiting for the whole queue here would serialise the two threads.
bool WiiUDebugFlag(const char* name) __attribute__((weak));
static uint16_t s_gameToken = 0;
extern "C" uint32_t g_wiiuDrawSyncLr[8][3] = {};
static bool s_gameTokenSet = false;
static uint16_t s_waitIssued = 0;
// func_8017BA70's test: a token is still pending while it lies in (gpu, issued], cyclically.
static bool TokenReached(uint32_t token) {
    const uint16_t gpu = *reinterpret_cast<volatile uint16_t*>(&g_gxPeToken);
    const uint16_t cur = s_waitIssued, t = static_cast<uint16_t>(token);
    const bool pending = cur >= gpu ? (t > gpu && t <= cur) : (t > gpu || t <= cur);
    return !pending;
}
extern "C" uint32_t No100f_GXReadDrawSync() {
    // The engine spins on this at the start of each frame (set a token, wait until it reads back)
    // and its pre-retrace callback checks the previous frame's token before showing it; a token
    // that lags the CPU breaks its XFB state machine (memory card screen hang, 2026-12-21). So
    // reading it waits for the GX thread, as hardware PE reads see a GPU that has caught up.
    static const bool gameToken = WiiUDebugFlag && WiiUDebugFlag("gx_game_token");
    static const bool lagToken = WiiUDebugFlag && WiiUDebugFlag("gx_lag_token");  // test: hangs (see above)
    if (GxQueue::Deferring()) {
        if (gameToken && s_gameTokenSet) return s_gameToken;
        if (!lagToken) {
            // Which callers wait (prof: drawsync callers): caller LR -> count, ticks.
            const CpuContext* cpu = TryGetCpuContext();
            const uint32_t lr = cpu ? cpu->lr : 0u;
            // 0x801456EC asks whether the GPU is done with a buffer and, if not, keeps it for the
            // next frame: a poll, so it gets the GX thread's progress so far instead of a wait.
            static const bool pollDrain = WiiUDebugFlag && WiiUDebugFlag("gx_poll_drain");
            if (lr == 0x801456F0u && !pollDrain) return *reinterpret_cast<volatile uint16_t*>(&g_gxPeToken);
            const uint64_t before = g_wiiuGxSite[2][1];
            // Resource fences: func_8017BA70(token) (r3 still holds the token, LR is its caller's)
            // spins until the token is outside the pending window (gpu, issued]. Wait for the GX
            // thread to pass that token instead of draining the whole queue behind it.
            static const bool tokenDrain = WiiUDebugFlag && WiiUDebugFlag("gx_token_drain");
            static const bool xfbDrain = WiiUDebugFlag && WiiUDebugFlag("gx_xfb_drain");  // 0x80175B24: XFB swap wait
            // 0x801400A4: fn_80140038(obj) waits until obj+24's token is reached (a per-object
            // fence, ~12 per frame in the mansion); it used to drain the whole queue.
            static const bool objDrain = WiiUDebugFlag && WiiUDebugFlag("gx_obj_drain");
            if (!tokenDrain && cpu && (lr == 0x80145338u || lr == 0x8015DD84u || lr == 0x80158888u || (lr == 0x801400A4u && !objDrain) ||
                                       (lr == 0x80175B24u && !xfbDrain))) {
                s_waitIssued = static_cast<uint16_t>(Memory::Read16(cpu->gpr[13] - 31712u));
                GxQueue::WaitUntil(&TokenReached, cpu->gpr[3] & 0xFFFFu, 2);
            } else {
                GxQueue::Drain(2);
            }
            for (uint32_t k = 0; k < 8u; ++k) {
                if (g_wiiuDrawSyncLr[k][0] == lr || g_wiiuDrawSyncLr[k][0] == 0) {
                    g_wiiuDrawSyncLr[k][0] = lr; ++g_wiiuDrawSyncLr[k][1];
                    g_wiiuDrawSyncLr[k][2] += static_cast<uint32_t>(g_wiiuGxSite[2][1] - before);
                    break;
                }
            }
        }
        else ++g_wiiuGxSite[2][0];
    }
    return *reinterpret_cast<volatile uint16_t*>(&g_gxPeToken);
}

// NO100F GXSetDrawSync (0x800FDDD0, translated; patched by wiiu/tools/patch_no100f_shards.sh): the
// engine reads the token back right away (its XFB swap and the memory card screen wait on it) and
// expects the GPU to keep up, as it did when GX ran on the game thread. Record the token as reached
// when it is set; the BP writes still reach the GX thread through the FIFO in order.
extern "C" void WiiUNoteDrawSyncToken(uint32_t token) {
    if (GxQueue::Deferring()) { s_gameToken = static_cast<uint16_t>(token); s_gameTokenSet = true; }
}
PPC_NATIVE_OVERRIDE(800FDE88, No100f_GXReadDrawSync, uint32_t, (), ());

void QueueGuestCallback(uint32_t callbackPtr, uint32_t r3, uint32_t r4);  // hle/storage/dvd.cpp

// The PE interrupts a raw BP write raises on hardware, delivered like __GXTokenInterruptHandler /
// __GXFinishInterruptHandler would (NO100F globals). Draws are consumed in order, so they fire at once.
// The engine's frame swap sleeps until its GXSetDrawSyncCallback callback sees the frame's token.
// NO100F GXEnableBreakPt: the engine's frame swap sets a CP FIFO breakpoint at the write pointer and sleeps until
// GXCPInterruptHandler calls the GXSetBreakPtCallback callback. The FIFO is consumed as it is written, so the
// breakpoint is already reached: deliver the callback (no arguments) at once.
extern "C" void No100f_GXEnableBreakPt(uint32_t breakPt) {
    GxQueue::SwapPoint();  // the frame swap waits for the GPU to reach the breakpoint
    (void)breakPt;
    constexpr uint32_t kBreakPointCallbackAddr = 0x802712A4u;  // BreakPointCB (r13-0x6FDC)
    uint32_t cb = 0;
    if (Memory::TryRead32(kBreakPointCallbackAddr, cb) && cb) QueueGuestCallback(cb, 0, 0);
}
PPC_NATIVE_OVERRIDE_VOID(800FCBDC, No100f_GXEnableBreakPt, (uint32_t breakPt), (breakPt));

// NO100F GXBeginDisplayList / GXEndDisplayList: the engine compiles geometry into display lists at load time.
// The game's own versions point the CPU FIFO at the list buffer, which the hooked GXSetCPUFifo cannot follow, so
// the commands were executed instead of recorded and the size came out as garbage. Record the gather-pipe bytes
// into the guest buffer as hardware does; GXCallDisplayList replays them through this parser.
extern "C" void func_800FE204(CpuContext* ctx);  // __GXSetDirtyState
extern "C" void No100f_GXBeginDisplayList(uint32_t list, uint32_t size) {
    // The SDK's GXBeginDisplayList first flushes pending dirty state (vertex descriptor, XF input
    // spec) into the main FIFO. Recorded into the list instead, those 21 bytes pushed the engine's
    // geometry lists past the size it reserved for them; the vertex arrays it places right after
    // then overwrote the last vertices (long dark "plank"/streak triangles in the hub, 2026-12-21).
    if (CpuContext* cpu = TryGetCpuContext()) {
        uint32_t gx = 0, dirty = 0;
        if (Memory::TryRead32(cpu->gpr[13] - 32184u, gx) && gx != 0 && Memory::TryRead32(gx + 1268u, dirty) && dirty != 0) {
            const uint32_t lr = cpu->lr;
            func_800FE204(cpu);
            cpu->lr = lr;
        }
    }
    try { Memory::Write8(kDlFifoAddr + kDlWrapFlagOffset, 0); } catch (const Memory::AccessViolation&) {}
    BeginDisplayListRecording(list, size);
}
PPC_NATIVE_OVERRIDE_VOID(801022C8, No100f_GXBeginDisplayList, (uint32_t list, uint32_t size), (list, size));

extern "C" uint32_t No100f_GXEndDisplayList() {
    const uint32_t count = g_dlRecordState.count;
    EndDisplayListRecording();
    uint8_t wrapped = 0;
    try { wrapped = Memory::Read8(kDlFifoAddr + kDlWrapFlagOffset); } catch (const Memory::AccessViolation&) {}
    return wrapped ? 0u : count;  // an overflowed list returns 0, as the SDK does
}
PPC_NATIVE_OVERRIDE(80102390, No100f_GXEndDisplayList, uint32_t, (), ());

extern "C" uint32_t g_wiiuPeIrq[4] = {};  // 0x45 seen, 0x45 with irq, 0x47, last callback
void RaisePeInterruptForBp(uint32_t bpWord) {
    if ((bpWord >> 24) == 0x45u) { ++g_wiiuPeIrq[0]; if (bpWord & 2u) ++g_wiiuPeIrq[1]; }
    if ((bpWord >> 24) == 0x47u) ++g_wiiuPeIrq[2];
    constexpr uint32_t kTokenCallbackAddr = 0x802712B0u;     // TokenCB (r13-0x6FD0)
    constexpr uint32_t kDrawDoneCallbackAddr = 0x802712B4u;  // DrawDoneCB (r13-0x6FCC)
    constexpr uint32_t kDrawDoneFlagAddr = 0x802712B8u;      // DrawDone (r13-0x6FC8)
    constexpr uint32_t kFinishQueueAddr = 0x802712BCu;       // FinishQueue (r13-0x6FC4)
    constexpr uint32_t kOSWakeupThread = 0x801087F4u;
    const uint32_t reg = bpWord >> 24;
    if (reg == 0x48u) g_gxPeToken = static_cast<uint16_t>(bpWord);  // PE token, read by GXReadDrawSync
    uint32_t cb = 0;
    if (reg == 0x47u) {  // token + interrupt
        g_gxPeToken = static_cast<uint16_t>(bpWord);
        if (Memory::TryRead32(kTokenCallbackAddr, cb) && cb) QueueGuestCallback(cb, bpWord & 0xFFFFu, 0);
    } else if (reg == 0x45u && (bpWord & 2u)) {  // draw done + interrupt (GXSetDrawDone)
        try { Memory::Write8(kDrawDoneFlagAddr, 1); } catch (const Memory::AccessViolation&) {}
        if (Memory::TryRead32(kDrawDoneCallbackAddr, cb) && cb) QueueGuestCallback(cb, 0, 0);
        QueueGuestCallback(kOSWakeupThread, kFinishQueueAddr, 0);
    }
}

namespace aurora::gx::fifo {
bool submit_raw_draw(GXPrimitive prim, GXVtxFmt fmt, const uint8_t* vertices, uint16_t vtxCount,
                     uint32_t vertexBytes);
}

void HleGxState::ResetVertex() {
    currentAttr = NextEnabledAttr(GX_VA_PNMTXIDX - 1);
    currentComp = 0;
}

GXAttr HleGxState::NextEnabledAttr(int startAttr) {
    for (int i = startAttr + 1; i < 26; ++i) {
        if (vtxDesc[i] != GX_NONE) {
            return static_cast<GXAttr>(i);
        }
    }
    return GX_VA_NULL;
}

int HleGxState::GetExpectedCompCount(GXAttr attr, const VtxAttrFmt& fmt) {
    // Attributes with no component layout (matrix indices, XF arrays, GX_VA_NBT)
    // count as one component here: the incremental parser advances one element
    // per raw stream item for them.
    return static_cast<int>(AttrCompCount(attr, fmt, 1u));
}

static void ApplyAuroraVtxStateForRawBegin(GXVtxFmt fmt) {
    // SPM: never publish the GX_VA_NBT row. It has no VAT of its own, and publishing its default
    // (cnt 1, F32) after GX_VA_NRM turned Aurora's normals into NBT (60-byte vertices) while the
    // stream carried 36-byte ones, so every paper-character draw was dropped as truncated.
    PublishAuroraVtxState(fmt, AuroraVtxPublishOptions{/*includeNbt=*/false,
                                                       /*fmtLoopFirst=*/0,
                                                       /*fmtLoopLast=*/25});
}

// There is deliberately no indexed-aurora path here. Immediate-mode indexed
// draws are parsed incrementally, and aurora's indexed-array upload has to
// precede the draw carrying the max-index bounds, which cannot be known without
// buffering the whole primitive. Indexed attributes are therefore expanded into
// the packed direct stream above (GX_INDEX8/16 -> GX_DIRECT).

static uint32_t GetDirectAttrByteSizeForFifo(GXAttr attr, const VtxAttrFmt& fmt) {
    return DirectAttrByteSize(attr, fmt, /*matrixAttrIsOneByte=*/true, /*fallbackComps=*/1u);
}

static bool TryGetRawDirectFifoVertexSize(GXVtxFmt fmt, uint32_t& vertexSize) {
    vertexSize = 0;
    if (fmt >= GX_MAX_VTXFMT) {
        return false;
    }

    for (int attr = 0; attr < 26; ++attr) {
        const GXAttrType type = g_hleGxState.vtxDesc[attr];
        if (type == GX_NONE) {
            continue;
        }
        if (type != GX_DIRECT) {
            return false;
        }

        const GXAttr gxAttr = static_cast<GXAttr>(attr);
        const uint32_t attrBytes =
            GetDirectAttrByteSizeForFifo(gxAttr, g_hleGxState.vtxAttrFmt[fmt][attr]);
        if (attrBytes == 0) {
            return false;
        }
        vertexSize += attrBytes;
    }

    return vertexSize != 0;
}

#if defined(__WIIU__)
bool WiiUSubmitVertexPacket(GXPrimitive prim, GXVtxFmt vtxfmt, uint16_t vtxCount, const uint8_t* vertices,
                            uint32_t bytes);
#endif
static bool TrySubmitRawDirectFifoDraw(const uint8_t* packet, uint32_t packetBytes, GXPrimitive prim,
                                       GXVtxFmt vtxFmt, uint16_t vtxCount) {
#if defined(__WIIU__)
    // The whole packet is buffered: decode it in one pass (gx_dl.cpp) instead of feeding the
    // per-word state machine, which cost about a fifth of the hub's frame time.
    if (packet == nullptr || packetBytes <= 3u || vtxCount == 0) return false;
    EnsureAuroraFrameActive();
    g_hleGxState.currentVtxFmt = vtxFmt;
    g_hleGxState.currentPrim = prim;
    g_hleGxState.vertsRemaining = 0;
    g_hleGxState.inBegin = false;
    g_hleGxState.auroraBeginCalled = false;
    g_hleGxState.ResetVertex();
    ApplyAuroraVtxStateForRawBegin(vtxFmt);
    EnsureDefaultGxAlphaCompare();
    return WiiUSubmitVertexPacket(prim, vtxFmt, vtxCount, packet + 3, packetBytes - 3u);
#else
    if (packet == nullptr || packetBytes == 0 || vtxCount == 0) {
        return false;
    }

    EnsureAuroraFrameActive();

    g_hleGxState.currentVtxFmt = vtxFmt;
    g_hleGxState.currentPrim = prim;
    g_hleGxState.vertsRemaining = vtxCount;
    g_hleGxState.inBegin = false;
    g_hleGxState.auroraBeginCalled = false;
    g_hleGxState.ResetVertex();

    ApplyAuroraVtxStateForRawBegin(vtxFmt);
    EnsureDefaultGxAlphaCompare();

    if (!aurora::gx::fifo::submit_raw_draw(prim, vtxFmt, packet + 3, vtxCount, packetBytes - 3u)) {
        return false;
    }
    GXMarkFrameWork();
    return true;
#endif
}
static void DecodeColorFromArray(uint32_t addr, GXCompType type, GXCompCnt cnt, GXColor& out) {
    // Gather exactly the bytes the shared decoder consumes. GX_RGBX8 is the one
    // format whose stream footprint (4 bytes) exceeds what is decoded (3), and
    // the pre-dedup code read only those 3 from the guest array - keep it that
    // way so a 3-byte tail at the end of an array cannot start faulting.
    const uint32_t byteCount =
        (type == GX_RGBX8) ? 3u : ColorByteSize(type, cnt);
    uint8_t bytes[4] = {0, 0, 0, 0};
    for (uint32_t i = 0; i < byteCount && i < 4u; ++i) {
        bytes[i] = Memory::Read8(addr + i);
    }
    DecodeColorBytes(bytes, type, cnt, out);
}

// A position index of all ones (0xFF / 0xFFFF) tells the GX hardware to skip the vertex; the
// triangles that use it are not drawn. A NaN position makes the GPU discard them the same way.
void SubmitSkippedPosition() {
    const float nan = std::numeric_limits<float>::quiet_NaN();
    GXPosition3f32(nan, nan, nan);
}

void SubmitIndexedAttribute(GXAttr attr, uint32_t index) {
    const auto& fmt = g_hleGxState.vtxAttrFmt[g_hleGxState.currentVtxFmt][attr];
    const auto& arr = g_hleGxState.vtxArray[attr];
    if (arr.base == 0 || arr.stride == 0) {
        float comps[9]{};
        switch (attr) {
        case GX_VA_CLR0:
        case GX_VA_CLR1:
            if (fmt.cnt == GX_CLR_RGB) {
                GXColor3u8(0, 0, 0);
            } else {
                GXColor4u8(0, 0, 0, 0xFF);
            }
            break;
        case GX_VA_POS:
        case GX_VA_NRM:
        case GX_VA_TEX0:
        case GX_VA_TEX1:
        case GX_VA_TEX2:
        case GX_VA_TEX3:
        case GX_VA_TEX4:
        case GX_VA_TEX5:
        case GX_VA_TEX6:
        case GX_VA_TEX7:
            SubmitAttribute(attr, comps, fmt);
            break;
        default:
            break;
        }
        return;
    }
    const uint32_t baseAddr = arr.base + index * arr.stride;
    float comps[9]{};
    u32 rawComps[9]{};
    switch (attr) {
    case GX_VA_POS: {
        const int count = static_cast<int>(AttrCompCount(GX_VA_POS, fmt, 0u));
        const int step = GetCompSizeBytes(fmt.type);
        uint32_t addr = baseAddr;
        for (int i = 0; i < count; ++i, addr += step) {
            comps[i] = ReadArrayComp(addr, fmt.type, fmt.frac);
            rawComps[i] = ReadArrayRawComp(addr, fmt.type);
        }
        SubmitAttribute(attr, comps, fmt, rawComps);
        break;
    }
    case GX_VA_NRM: {
        const int count = static_cast<int>(AttrCompCount(GX_VA_NRM, fmt, 0u));
        const int step = GetCompSizeBytes(fmt.type);
        uint32_t addr = baseAddr;
        for (int i = 0; i < count; ++i, addr += step) {
            comps[i] = ReadArrayComp(addr, fmt.type, fmt.frac);
            rawComps[i] = ReadArrayRawComp(addr, fmt.type);
        }
        SubmitAttribute(attr, comps, fmt, rawComps);
        break;
    }
    case GX_VA_CLR0:
    case GX_VA_CLR1: {
        GXColor color{};
        DecodeColorFromArray(baseAddr, fmt.type, fmt.cnt, color);
        if (fmt.cnt == GX_CLR_RGB) {
            GXColor3u8(color.r, color.g, color.b);
        } else {
            GXColor4u8(color.r, color.g, color.b, color.a);
        }
        break;
    }
    case GX_VA_TEX0: case GX_VA_TEX1: case GX_VA_TEX2: case GX_VA_TEX3:
    case GX_VA_TEX4: case GX_VA_TEX5: case GX_VA_TEX6: case GX_VA_TEX7: {
        // Every GX_VA_TEXn shares one component layout, so the constant here is
        // exact for whichever of them `attr` is.
        const int count = static_cast<int>(AttrCompCount(GX_VA_TEX0, fmt, 0u));
        const int step = GetCompSizeBytes(fmt.type);
        uint32_t addr = baseAddr;
        for (int i = 0; i < count; ++i, addr += step) {
            comps[i] = ReadArrayComp(addr, fmt.type, fmt.frac);
            rawComps[i] = ReadArrayRawComp(addr, fmt.type);
        }
        SubmitAttribute(attr, comps, fmt, rawComps);
        break;
    }
    default:
        break;
    }
}

// Mirrors the raw-integer fast paths in SubmitAttribute below: for those
// (attr, type) pairs the float component buffer is never read, so the direct
// FIFO path can skip building it.
static bool SubmitAttributeReadsFloatComps(GXAttr attr, const VtxAttrFmt& fmt) {
#if defined(__WIIU__)
    // Wii U submits decoded position and texture coordinates to the GX2 sink.
    // Keep fixed-point conversion here so every native vertex format reaches
    // the renderer as correctly scaled floats.
    if (attr == GX_VA_POS ||
        (attr >= GX_VA_TEX0 && attr <= GX_VA_TEX7)) return true;
#endif
    switch (attr) {
    case GX_VA_POS:
    case GX_VA_NRM:
    case GX_VA_TEX0: case GX_VA_TEX1: case GX_VA_TEX2: case GX_VA_TEX3:
    case GX_VA_TEX4: case GX_VA_TEX5: case GX_VA_TEX6: case GX_VA_TEX7:
        break;
    default:
        return true;
    }
    switch (fmt.type) {
    case GX_U8:
    case GX_S8:
    case GX_U16:
    case GX_S16:
        return false;
    default:
        return true;
    }
}
void SubmitAttribute(GXAttr attr, float* comps, const VtxAttrFmt& fmt, const u32* rawComps) {
    if (attr == GX_VA_POS) {
        float bb[3] = {comps[0], comps[1], comps[2]};
        const int n = fmt.cnt == GX_POS_XY ? 2 : 3;
        if (rawComps && fmt.type != GX_F32) {
            for (int i = 0; i < n; ++i) bb[i] = ConvertCompToFloat(rawComps[i], fmt.type, fmt.frac);
        }
        SpmBBoxPosition(bb, n);
    }
    auto r8 = [rawComps](int idx) { return static_cast<u8>(rawComps[idx]); };
    auto rs8 = [rawComps](int idx) { return static_cast<s8>(rawComps[idx]); };
    auto r16 = [rawComps](int idx) { return static_cast<u16>(rawComps[idx]); };
    auto rs16 = [rawComps](int idx) { return static_cast<s16>(rawComps[idx]); };

    switch (attr) {
    case GX_VA_POS:
#if !defined(__WIIU__)
        if (rawComps) {
            if (fmt.cnt == GX_POS_XY) {
                switch (fmt.type) {
                case GX_U8: GXPosition2u8(r8(0), r8(1)); return;
                case GX_S8: GXPosition2s8(rs8(0), rs8(1)); return;
                case GX_U16: GXPosition2u16(r16(0), r16(1)); return;
                case GX_S16: GXPosition2s16(rs16(0), rs16(1)); return;
                default: break;
                }
            } else {
                switch (fmt.type) {
                case GX_U8: GXPosition3u8(r8(0), r8(1), r8(2)); return;
                case GX_S8: GXPosition3s8(rs8(0), rs8(1), rs8(2)); return;
                case GX_U16: GXPosition3u16(r16(0), r16(1), r16(2)); return;
                case GX_S16: GXPosition3s16(rs16(0), rs16(1), rs16(2)); return;
                default: break;
                }
            }
        }
#endif
        if (fmt.cnt == GX_POS_XY) {
            GXPosition2f32(comps[0], comps[1]);
        } else {
            GXPosition3f32(comps[0], comps[1], comps[2]);
        }
        break;
    case GX_VA_NRM:
        if (rawComps) {
            const bool nbt = fmt.cnt == GX_NRM_NBT || fmt.cnt == GX_NRM_NBT3;
            const int groups = nbt ? 3 : 1;
            switch (fmt.type) {
            case GX_U8:
                for (int i = 0; i < groups; ++i) {
                    GXNormal3u8(r8(i * 3), r8(i * 3 + 1), r8(i * 3 + 2));
                }
                return;
            case GX_S8:
                for (int i = 0; i < groups; ++i) {
                    GXNormal3s8(rs8(i * 3), rs8(i * 3 + 1), rs8(i * 3 + 2));
                }
                return;
            case GX_U16:
                for (int i = 0; i < groups; ++i) {
                    GXNormal3u16(r16(i * 3), r16(i * 3 + 1), r16(i * 3 + 2));
                }
                return;
            case GX_S16:
                for (int i = 0; i < groups; ++i) {
                    GXNormal3s16(rs16(i * 3), rs16(i * 3 + 1), rs16(i * 3 + 2));
                }
                return;
            default: break;
            }
        }
        if (fmt.cnt == GX_NRM_NBT || fmt.cnt == GX_NRM_NBT3) {
            for (int i = 0; i < 3; ++i) {
                GXNormal3f32(comps[i * 3], comps[i * 3 + 1], comps[i * 3 + 2]);
            }
        } else {
            GXNormal3f32(comps[0], comps[1], comps[2]);
        }
        break;
    case GX_VA_CLR0:
    case GX_VA_CLR1:
        if (fmt.cnt == GX_CLR_RGB) {
            GXColor3u8(static_cast<u8>(comps[0]), static_cast<u8>(comps[1]),
                       static_cast<u8>(comps[2]));
        } else {
            GXColor4u8(static_cast<u8>(comps[0]), static_cast<u8>(comps[1]),
                       static_cast<u8>(comps[2]), static_cast<u8>(comps[3]));
        }
        break;
    case GX_VA_TEX0: case GX_VA_TEX1: case GX_VA_TEX2: case GX_VA_TEX3:
    case GX_VA_TEX4: case GX_VA_TEX5: case GX_VA_TEX6: case GX_VA_TEX7:
#if defined(__WIIU__)
        WiiUSetGXTexCoord(static_cast<uint32_t>(attr - GX_VA_TEX0), comps[0],
                          fmt.cnt == GX_TEX_S ? 0.0f : comps[1]);
        break;
#else
        if (rawComps) {
            if (fmt.cnt == GX_TEX_S) {
                switch (fmt.type) {
                case GX_U8: GXTexCoord1u8(r8(0)); return;
                case GX_S8: GXTexCoord1s8(rs8(0)); return;
                case GX_U16: GXTexCoord1u16(r16(0)); return;
                case GX_S16: GXTexCoord1s16(rs16(0)); return;
                default: break;
                }
            } else {
                switch (fmt.type) {
                case GX_U8: GXTexCoord2u8(r8(0), r8(1)); return;
                case GX_S8: GXTexCoord2s8(rs8(0), rs8(1)); return;
                case GX_U16: GXTexCoord2u16(r16(0), r16(1)); return;
                case GX_S16: GXTexCoord2s16(rs16(0), rs16(1)); return;
                default: break;
                }
            }
        }
        if (fmt.cnt == GX_TEX_S) {
            GXTexCoord1f32(comps[0]);
        } else {
            GXTexCoord2f32(comps[0], comps[1]);
        }
        break;
#endif
    default: break;
    }
}

// `val` is a raw big-endian bit pattern: the FIFO stream is type-agnostic, and
// the float entry point converts before it gets here.
// NO100F: RenderWare's immediate-mode renderer sometimes issues GXBegin with a vertex count of 0 and then streams
// vertices anyway (seen when a cutscene is skipped). Parsed literally, those floats become commands and the stream
// desyncs into garbage draws/calls. After a zero-count draw the parser drops raw writes until the next 1-byte write of
// a valid command byte: native GX code starts every command with a single-byte store, vertex data comes in wider ones.
static bool g_dropRawVertices = false;
struct PipeWrite { u32 val; uint32_t size; uint32_t active; };
constexpr uint32_t kPipeRing = 4096;
static PipeWrite g_pipeRing[kPipeRing];
static uint32_t g_pipeRingPos = 0;
// Walks back from the newest write: each run of 1-/2-byte writes (command bytes, draw headers, counts) is printed with
// the number of 4-byte writes that followed it, so a draw header's count can be compared with the vertex data sent.
static void DumpPipeRing() {
    RT_LOGF(RT_TAG_GX, "[pipe] newest first (size:value@guest, then +N wide writes after it):");
    uint32_t wide = 0, shown = 0;
    for (uint32_t i = 1; i <= kPipeRing && shown < 24; ++i) {
        const PipeWrite& w = g_pipeRing[(g_pipeRingPos + kPipeRing - i) % kPipeRing];
        if (w.size == 0) break;
        if (w.size >= 4) { ++wide; continue; }
        RT_LOGF(RT_TAG_GX, " [%u:%0*X@%08X +%u]", w.size, int(w.size * 2), w.val, w.active, wide);
        wide = 0; ++shown;
    }
    RT_LOGF(RT_TAG_GX, "\n");
}
static bool IsCommandByte(u32 v) {
    return v == 0x00 || v == 0x08 || v == 0x10 || v == 0x20 || v == 0x28 || v == 0x30 || v == 0x38 || v == 0x40 ||
           v == 0x48 || v == 0x61 || (v >= 0x80 && v <= 0xBF);
}

#if defined(__WIIU__)
extern "C" volatile uint32_t g_wiiuProfMode;
// Bytes of the draw packet at the head of the FIFO buffer that must arrive before it can be
// parsed (0 = none pending). Set by the parser, used by the store fast path below.
static uint32_t s_pendingPacketBytes = 0;
#endif
extern "C" volatile uint32_t g_gxPhase = 0;  // sampler.flag: what the GX thread is doing
void HleFifoWriteImpl(u32 val, uint32_t sizeBytes);
#if defined(__WIIU__)
// True when guest FIFO stores go to the GX thread's queue (not into a display list being recorded).
extern "C" bool WiiUGxFifoQueued() { return GxQueue::Deferring() && !g_dlRecordState.active; }
#endif
void HleFifoWrite(u32 val, uint32_t sizeBytes) {
#if defined(__WIIU__)
    if (GxQueue::Deferring()) {
        if (g_dlRecordState.active) { WriteDisplayListData(val, sizeBytes); return; }
        GxQueue::PushFifo(val, sizeBytes);
        return;
    }
#endif
    HleFifoWriteImpl(val, sizeBytes);
}
extern "C" void GxQueueExecFifo(uint32_t val, uint32_t sizeBytes) { HleFifoWriteImpl(val, sizeBytes); }
// A run of 4-byte stores from the GX queue: the same as HleFifoWriteImpl per word, but the words
// that only extend a pending draw packet (the store fast path) are copied in one go.
extern "C" void GxQueueExecFifoRun(const uint32_t* values, uint32_t count) {
    uint32_t i = 0;
    while (i < count) {
        const uint32_t pending = s_pendingPacketBytes;
        if (pending != 0 && !g_hleGxState.inBegin && !g_dropRawVertices && (g_wiiuProfMode & 32u) == 0u &&
            !IsDisplayListActive()) {
            const size_t have = g_hleGxState.fifoByteCount;
            if (have + 4u < pending) {
                const size_t at = g_hleGxState.fifoReadOffset + have;
                const size_t room = at < g_hleGxState.fifoBytes.size() ? (g_hleGxState.fifoBytes.size() - at) / 4u : 0u;
                size_t k = (pending - have - 1u) / 4u;  // words that leave the packet incomplete
                if (k > count - i) k = count - i;
                if (k > room) k = room;
                if (k != 0) {
                    g_gxPhase = 12;
                    std::memcpy(g_hleGxState.fifoBytes.data() + at, values + i, k * 4u);  // host order is big-endian
                    g_hleGxState.fifoByteCount += static_cast<uint32_t>(k * 4u);
                    i += static_cast<uint32_t>(k);
                    continue;
                }
            }
        }
        HleFifoWriteImpl(values[i], 4u);
        ++i;
    }
}
void HleFifoWriteImpl(u32 val, uint32_t sizeBytes) {
#if defined(__WIIU__)
    // Fast path for the vertex words of a pending draw packet: append and return until the packet
    // is complete. Skips the diagnostics ring and the parser for ~6 stores per vertex.
    bool alreadyPushed = false;
    g_gxPhase = 10;
    if (s_pendingPacketBytes != 0 && sizeBytes == 4u && !g_hleGxState.inBegin && !g_dropRawVertices &&
        (g_wiiuProfMode & 32u) == 0u && !IsDisplayListActive()) {
        const size_t at = g_hleGxState.fifoReadOffset + g_hleGxState.fifoByteCount;
        if (at + 4u <= g_hleGxState.fifoBytes.size()) {
            BigEndian::Write32(g_hleGxState.fifoBytes.data() + at, val);
            g_hleGxState.fifoByteCount += 4u;
            if (g_hleGxState.fifoByteCount < s_pendingPacketBytes) return;
            alreadyPushed = true;  // packet complete: parse it below
        }
    }
#endif
    g_gxPhase = 11;
    const bool recordOnly = IsDisplayListActive();
    if (recordOnly) {
        WriteDisplayListData(val, sizeBytes);
        return;
    }
#if defined(__WIIU__)
    if (g_wiiuProfMode & 32u) return;  // profiling: drop all immediate-mode GX traffic
#endif
    {   // NO100F diagnostic: the last 96 raw pipe writes, dumped when the parser meets a zero-count draw.
        g_pipeRing[g_pipeRingPos % kPipeRing] = {val, sizeBytes, RecompMod::CurrentTranslatedExecutionAddress()};
        ++g_pipeRingPos;
    }
    if (g_dropRawVertices) {
        if (sizeBytes != 1 || !IsCommandByte(val)) return;
        g_dropRawVertices = false;
    }

    auto resetFifoBuffer = [&]() {
        g_hleGxState.fifoReadOffset = 0;
        g_hleGxState.fifoByteCount = 0;
    };

    auto compactFifoBuffer = [&]() {
        if (g_hleGxState.fifoByteCount == 0) {
            g_hleGxState.fifoReadOffset = 0;
            return;
        }
        if (g_hleGxState.fifoReadOffset == 0) {
            return;
        }
        std::memmove(g_hleGxState.fifoBytes.data(),
                     g_hleGxState.fifoBytes.data() + g_hleGxState.fifoReadOffset,
                     g_hleGxState.fifoByteCount);
        g_hleGxState.fifoReadOffset = 0;
    };

    auto fifoData = [&]() -> uint8_t* {
        return g_hleGxState.fifoBytes.data() + g_hleGxState.fifoReadOffset;
    };

    auto pushBytes = [&](u32 value, uint32_t count) {
        if (count == 0) return;
        if (count > 4) count = 4;
        if (g_hleGxState.fifoReadOffset + g_hleGxState.fifoByteCount + count > g_hleGxState.fifoBytes.size()) {
            compactFifoBuffer();
            if (g_hleGxState.fifoReadOffset + g_hleGxState.fifoByteCount + count > g_hleGxState.fifoBytes.size()) {
                // Grow rather than drop: a pending draw packet larger than the buffer could otherwise never complete.
                if (g_hleGxState.fifoBytes.size() < 16u * 1024 * 1024) {
                    g_hleGxState.fifoBytes.resize(g_hleGxState.fifoBytes.size() * 2);
                } else {
                    resetFifoBuffer();
                }
            }
        }
        const size_t writeOffset = g_hleGxState.fifoReadOffset + g_hleGxState.fifoByteCount;
        switch (count) {
        case 4:
            BigEndian::Write32(g_hleGxState.fifoBytes.data() + writeOffset, value);
            break;
        case 2:
            BigEndian::Write16(g_hleGxState.fifoBytes.data() + writeOffset,
                               static_cast<uint16_t>(value));
            break;
        default:
            g_hleGxState.fifoBytes[writeOffset] = static_cast<uint8_t>(value & 0xFF);
            break;
        }
        g_hleGxState.fifoByteCount += count;
    };

    auto consumeBytes = [&](uint32_t count, u32& out) -> bool {
        if (count == 0 || g_hleGxState.fifoByteCount < count) return false;
        u32 value = 0;
        const uint32_t foldCount = (count > 4) ? 4 : count;
        uint8_t* data = fifoData();
        for (uint32_t i = 0; i < foldCount; ++i) {
            value = (value << 8) | data[i];
        }
        g_hleGxState.fifoReadOffset += count;
        g_hleGxState.fifoByteCount -= count;
        if (g_hleGxState.fifoByteCount == 0) {
            g_hleGxState.fifoReadOffset = 0;
        }
        out = value;
        return true;
    };

#if defined(__WIIU__)
    if (!alreadyPushed)
#endif
    pushBytes(val, sizeBytes == 0 ? 4 : sizeBytes);

#if defined(__WIIU__)
    // A draw packet at the head of the buffer is waiting for its vertex bytes: nothing can be
    // parsed until they have all arrived, so skip the per-word re-parse (which re-derived the
    // vertex size over all 26 attributes on every gather-pipe store).
    if (s_pendingPacketBytes != 0 && !g_hleGxState.inBegin) {
        if (g_hleGxState.fifoByteCount < s_pendingPacketBytes) return;
        s_pendingPacketBytes = 0;
    }
#endif

    // Parse raw FIFO command packets written directly to the gather pipe
    // (e.g. NW4R/G3D paths that do not call the GXBegin wrapper function).
    while (!g_hleGxState.inBegin) {
        if (g_hleGxState.fifoByteCount < 1) {
            break;
        }

        uint8_t* data = fifoData();
        const uint8_t cmd = data[0];
        const uint8_t opcode = cmd & GX_OPCODE_MASK_CMD;
        u32 sink = 0;

        if (cmd == GX_NOP_CMD || opcode == GX_CMD_INVL_VC_CMD) {
            if (!consumeBytes(1, sink)) break;
            continue;
        }

        if (cmd == GX_LOAD_BP_REG_CMD) {
            if (g_hleGxState.fifoByteCount < 5) break;
            g_gxPhase = 4;
            const uint32_t bpWord = ReadBE32(data + 1);
            #if defined(__WIIU__)
            WiiUApplyGXBPRegister(static_cast<uint8_t>(bpWord >> 24), bpWord & 0x00FFFFFFu);
#else
            GXApplyBPReg(static_cast<uint8_t>(bpWord >> 24), bpWord & 0x00FFFFFFu);
#endif
            RaisePeInterruptForBp(bpWord);
            if (!consumeBytes(5, sink)) break;
            continue;
        }

        if (opcode == GX_LOAD_CP_REG_CMD) {
            if (g_hleGxState.fifoByteCount < 6) break;
            g_gxPhase = 5;
            const uint8_t reg = data[1];
            const uint32_t cpValue = ReadBE32(data + 2);
            GxCpDecode::ApplyCpRegWrite(reg, cpValue);
            if (!consumeBytes(6, sink)) break;
            continue;
        }

        if (opcode == GX_LOAD_XF_REG_CMD) {
            if (g_hleGxState.fifoByteCount < 5) break;
            const uint16_t countWords = ReadBE16(data + 1);
            const uint32_t packetBytes = 1u + 4u + (static_cast<uint32_t>(countWords) + 1u) * 4u;
            if (g_hleGxState.fifoByteCount < packetBytes) break;
            g_gxPhase = 6;
#if defined(__WIIU__)
            const uint32_t words = static_cast<uint32_t>(countWords) + 1u;
            WiiUApplyGXTransformXF(ReadBE16(data + 3), data + 5, words);
#else
            GXCallDisplayList(data, packetBytes);
#endif
            GXMarkFrameWork();
            if (!consumeBytes(packetBytes, sink)) break;
            continue;
        }

        if (opcode >= GX_LOAD_INDX_A_CMD && opcode <= GX_LOAD_INDX_D_CMD) {
            if (g_hleGxState.fifoByteCount < 5) break;
            const uint32_t xfValue = ReadBE32(data + 1);
            ApplyIndexedXfArrayForPacket(cmd, xfValue);
#if !defined(__WIIU__)
            GXCallDisplayList(data, 5);
#endif
            GXMarkFrameWork();
            if (!consumeBytes(5, sink)) break;
            continue;
        }

        if (opcode == GX_CMD_CALL_DL_CMD) {
            if (g_hleGxState.fifoByteCount < 9) break;
            const uint32_t listAddr = ReadBE32(data + 1);
            const uint32_t listSize = ReadBE32(data + 5);
            if (!consumeBytes(9, sink)) break;
            if (listAddr != 0 && listSize > 0) {
                g_gxPhase = 8;
                GX__CallDisplayList_80172f64(listAddr, listSize);
            }
            continue;
        }

        if (IsDrawOpcode(opcode)) {
            if (g_hleGxState.fifoByteCount < 3) break;
            g_gxPhase = 9;
            const uint16_t vtxCount = ReadBE16(data + 1);
            const GXVtxFmt vtxFmt = static_cast<GXVtxFmt>(cmd & GX_VAT_MASK_CMD);
            const GXPrimitive prim = OpcodeToGXPrimitive(cmd);
            if (vtxCount == 0) {
                static int logged = 0;
                if (logged++ < 20) {
                    RT_LOGF(RT_TAG_GX, "[gxfifo] draw 0x%02X with 0 vertices: dropping its vertex stream (active 0x%08X)\n",
                            cmd, RecompMod::CurrentTranslatedExecutionAddress());
                    // NO100F diagnostic: RenderWare's Im3D stash (*(r13-0x6B18) = *(0x80271768)) at the moment of the
                    // zero-count draw: +0 u16 numVerts, +4 verts, +0x30 prim, +0x34 indices, +0x38 count, +0x2C = T+32 pipe.
                    if (logged <= 3) DumpPipeRing();
                    const uint32_t stash = Memory::Read32(0x80271768u);
                    if (stash >= 0x80000000u && stash < 0x81800000u) {
                        RT_LOGF(RT_TAG_GX, "[gxfifo]   im3d stash %08X:", stash);
                        for (uint32_t i = 0; i < 16; ++i) RT_LOGF(RT_TAG_GX, " %08X", Memory::Read32(stash + 4 * i));
                        RT_LOGF(RT_TAG_GX, "\n");
                    }
                }
                if (!consumeBytes(3, sink)) break;
                g_hleGxState.fifoReadOffset = 0;  // anything already buffered behind it is that vertex data
                g_hleGxState.fifoByteCount = 0;
                g_dropRawVertices = true;
                break;
            }
            if (g_hleGxState.vtxDesc[GX_VA_POS] == GX_NONE) {
                // No position: hardware draws nothing useful and Aurora aborts building the shader. Seen when the
                // stream is misparsed or a draw precedes its vertex descriptor; drop the command byte.
                static int logged = 0;
                if (logged++ < 20) {
                    RT_LOGF(RT_TAG_GX, "[gxfifo] draw 0x%02X n=%u without GX_VA_POS dropped (active 0x%08X)\n", cmd,
                            vtxCount, RecompMod::CurrentTranslatedExecutionAddress());
                }
                if (!consumeBytes(1, sink)) break;
                continue;
            }
            uint32_t rawVertexSize = 0;
            if (TryGetRawDirectFifoVertexSize(vtxFmt, rawVertexSize)) {
                const uint32_t packetBytes = 3u + static_cast<uint32_t>(vtxCount) * rawVertexSize;
                if (g_hleGxState.fifoByteCount < packetBytes) {
#if defined(__WIIU__)
                    s_pendingPacketBytes = packetBytes;
#endif
                    break;
                }
                if (TrySubmitRawDirectFifoDraw(data, packetBytes, prim, vtxFmt, vtxCount)) {
                    if (!consumeBytes(packetBytes, sink)) break;
                    continue;
                }
            }
            if (!consumeBytes(3, sink)) break;

            g_hleGxState.currentVtxFmt = vtxFmt;
            g_hleGxState.currentPrim = prim;
            g_hleGxState.vertsRemaining = vtxCount;
            g_hleGxState.inBegin = true;
            g_hleGxState.auroraBeginCalled = false;
            g_hleGxState.ResetVertex();

            break;
        }

        // Unknown FIFO command byte outside a begin packet; discard it so stream parsing can recover.
        if (!consumeBytes(1, sink)) break;
    }

    if (!g_hleGxState.inBegin) {
        return;
    }

    if (!recordOnly && !g_hleGxState.auroraBeginCalled) {
        EnsureAuroraFrameActive();
        ApplyAuroraVtxStateForRawBegin(g_hleGxState.currentVtxFmt);
        EnsureDefaultGxAlphaCompare();
        GXBegin(g_hleGxState.currentPrim, g_hleGxState.currentVtxFmt, static_cast<u16>(g_hleGxState.vertsRemaining));
        g_hleGxState.auroraBeginCalled = true;
        GXMarkFrameWork();
    }

    auto finishVertexIfNeeded = [&](GXAttr prevAttr) {
        g_hleGxState.currentAttr = g_hleGxState.NextEnabledAttr(prevAttr);
        g_hleGxState.currentComp = 0;
        if (g_hleGxState.currentAttr == GX_VA_NULL) {
            g_hleGxState.ResetVertex();
            if (g_hleGxState.vertsRemaining > 0) {
                g_hleGxState.vertsRemaining--;
                if (g_hleGxState.vertsRemaining == 0) {
                    g_hleGxState.inBegin = false;
                    g_hleGxState.auroraBeginCalled = false;
                    if (!recordOnly) {
                        GXEnd();
                    }
                }
            }
        }
    };

    while (true) {
        if (!g_hleGxState.inBegin) {
            break;
        }
        GXAttr attr = g_hleGxState.currentAttr;
        if (attr == GX_VA_NULL) {
            resetFifoBuffer();
            return;
        }

        GXAttrType inputType = g_hleGxState.vtxDesc[attr];
        const VtxAttrFmt& fmt = g_hleGxState.vtxAttrFmt[g_hleGxState.currentVtxFmt][attr];

        if (IsMatrixIndexAttr(attr)) {
            if (g_hleGxState.fifoByteCount < 1) break;
            u32 raw = 0;
            if (!consumeBytes(1, raw)) break;
            if (!recordOnly) {
                if (attr == GX_VA_PNMTXIDX) SpmBBoxVertexMatrix(raw);
                GXMatrixIndex1u8(attr, static_cast<u8>(raw));
            }
            finishVertexIfNeeded(attr);
            continue;
        }

        if (inputType == GX_DIRECT) {
            if (attr == GX_VA_CLR0 || attr == GX_VA_CLR1) {
                const uint32_t colorSize = ColorByteSize(fmt.type, fmt.cnt);

                if (g_hleGxState.fifoByteCount < colorSize) break;

                uint8_t colorBytes[4] = {0, 0, 0, 0};
                uint8_t* data = fifoData();
                for (uint32_t i = 0; i < colorSize && i < 4; ++i) {
                    colorBytes[i] = data[i];
                }
                g_hleGxState.fifoReadOffset += colorSize;
                g_hleGxState.fifoByteCount -= colorSize;
                if (g_hleGxState.fifoByteCount == 0) {
                    g_hleGxState.fifoReadOffset = 0;
                }

                GXColor color{};
                DecodeColorBytes(colorBytes, fmt.type, fmt.cnt, color);

                if (!recordOnly) {
                    if (fmt.cnt == GX_CLR_RGB) {
                        GXColor3u8(color.r, color.g, color.b);
                    } else {
                        GXColor4u8(color.r, color.g, color.b, color.a);
                    }
                }
                finishVertexIfNeeded(attr);
                continue;
            }
            
            const int compSize = GetCompSizeBytes(fmt.type);
            if (compSize <= 0 || g_hleGxState.fifoByteCount < static_cast<size_t>(compSize)) break;
            u32 raw = 0;
            if (!consumeBytes(static_cast<uint32_t>(compSize), raw)) break;
            constexpr int kMaxComps = 9;
            if (g_hleGxState.currentComp < kMaxComps) {
                if (SubmitAttributeReadsFloatComps(attr, fmt)) {
                    g_hleGxState.compBuffer[g_hleGxState.currentComp] =
                        ConvertCompToFloat(raw, fmt.type, fmt.frac);
                }
                g_hleGxState.rawCompBuffer[g_hleGxState.currentComp] = raw;
            }
            g_hleGxState.currentComp++;
            const int expected = g_hleGxState.GetExpectedCompCount(attr, fmt);
            if (g_hleGxState.currentComp >= expected) {
                if (!recordOnly) {
                    SubmitAttribute(attr, g_hleGxState.compBuffer, fmt, g_hleGxState.rawCompBuffer);
                }
                finishVertexIfNeeded(attr);
            }
            continue;
        }

        if (inputType == GX_INDEX8 || inputType == GX_INDEX16) {
            const uint32_t idxSize = (inputType == GX_INDEX8) ? 1u : 2u;
            const uint32_t indexCount = (attr == GX_VA_NRM) ? NormalIndexCount(fmt) : 1u;
            if (g_hleGxState.fifoByteCount < idxSize * indexCount) break;
            u32 raw[3]{};
            for (uint32_t i = 0; i < indexCount; ++i) {
                if (!consumeBytes(idxSize, raw[i])) break;
            }
            if (!recordOnly) {
                if (attr == GX_VA_NRM && indexCount == 3u) {
                    SubmitIndexedNormalNBT3(raw, fmt);
                } else if (attr == GX_VA_POS && raw[0] == (inputType == GX_INDEX8 ? 0xFFu : 0xFFFFu)) {
                    SubmitSkippedPosition();
                } else {
                    SubmitIndexedAttribute(attr, raw[0]);
                }
            }
            finishVertexIfNeeded(attr);
            continue;
        }

        g_hleGxState.currentAttr = g_hleGxState.NextEnabledAttr(attr);
        g_hleGxState.currentComp = 0;
        if (g_hleGxState.currentAttr == GX_VA_NULL) {
            g_hleGxState.ResetVertex();
        }
        break;
    }
}

// Must behave exactly like GX_HLE_FIFO_Write32/16/8 run byte by byte. The ring is not
// bulk-appended ahead of a single parse because the parser can re-enter GX HLE (nested display
// lists, XF/draw calls), which would misorder that work relative to the stream.
static void HleFifoWriteBurstChunked(const uint8_t* data, uint32_t sizeBytes) {
    uint32_t offset = 0;
    for (; offset + 4u <= sizeBytes; offset += 4u) {
        HleFifoWrite(ReadBE32(data + offset), 4);
    }
    if (offset + 2u <= sizeBytes) {
        HleFifoWrite(static_cast<u32>(ReadBE16(data + offset)), 2);
        offset += 2u;
    }
    if (offset < sizeBytes) {
        HleFifoWrite(static_cast<u32>(data[offset]), 1);
    }
}

// Applies complete register-load packets straight to the parser's own entry points, skipping the
// serialize/ring/re-parse round trip; returns bytes consumed, caller hands the rest to
// HleFifoWriteBurstChunked. Safe (per gd_fifo_hle.cpp's GdCanApplyDirect) only on a packet
// boundary with nothing buffered, outside a GXBegin packet and outside display-list recording;
// any other opcode or a truncated packet just stops the walk.
static uint32_t ApplyFifoPacketsDirect(const uint8_t* data, uint32_t sizeBytes) {
    uint32_t offset = 0;

    while (offset < sizeBytes) {
        // Re-tested per packet, not once per burst: nothing currently re-enters GX HLE mid-walk,
        // but if it ever does, breaking here just hands the remainder to the ring.
        if (IsDisplayListActive() || g_hleGxState.inBegin || g_hleGxState.fifoByteCount != 0) {
            break;
        }

        const uint8_t* packet = data + offset;
        const uint32_t avail = sizeBytes - offset;
        const uint8_t cmd = packet[0];
        const uint8_t opcode = cmd & GX_OPCODE_MASK_CMD;

        if (cmd == GX_NOP_CMD) {
            offset += 1u;
            continue;
        }

        if (cmd == GX_LOAD_BP_REG_CMD) {
            if (avail < 5u) break;
            const uint32_t bpWord = ReadBE32(packet + 1);
            #if defined(__WIIU__)
            WiiUApplyGXBPRegister(static_cast<uint8_t>(bpWord >> 24), bpWord & 0x00FFFFFFu);
#else
            GXApplyBPReg(static_cast<uint8_t>(bpWord >> 24), bpWord & 0x00FFFFFFu);
#endif
            RaisePeInterruptForBp(bpWord);
            offset += 5u;
            continue;
        }

        if (opcode == GX_LOAD_CP_REG_CMD) {
            if (avail < 6u) break;
            const uint8_t reg = packet[1];
            const uint32_t cpValue = ReadBE32(packet + 2);
            // Same function the parser calls, so the CP registers it does not
            // decode (0x30/0x40 among them) are dropped here identically.
            GxCpDecode::ApplyCpRegWrite(reg, cpValue);
            offset += 6u;
            continue;
        }

        if (opcode == GX_LOAD_XF_REG_CMD) {
            if (avail < 5u) break;
            const uint16_t countWords = ReadBE16(packet + 1);
            const uint32_t packetBytes = 1u + 4u + (static_cast<uint32_t>(countWords) + 1u) * 4u;
            if (avail < packetBytes) break;
#if defined(__WIIU__)
            const uint32_t words = static_cast<uint32_t>(countWords) + 1u;
            WiiUApplyGXTransformXF(ReadBE16(packet + 3), packet + 5, words);
#else
            GXCallDisplayList(packet, packetBytes);
#endif
            GXMarkFrameWork();
            offset += packetBytes;
            continue;
        }

        break;
    }

    return offset;
}

// Display-list recording just copies bytes into the guest list buffer and advances the shadow
// cursor, so a burst is one logical append as long as it doesn't cross the list end; a burst that
// would wrap falls back to the per-write path instead. Returns false to signal that fallback.
static bool WriteDisplayListBurst(const uint8_t* data, uint32_t sizeBytes) {
    GxDisplayListState& dl = g_dlRecordState;
    if (!dl.active || dl.base == 0 || dl.size == 0 || dl.writePtr == 0) {
        // Same guard WriteDisplayListData applies; let the per-write path
        // reproduce its (silent) drop.
        return false;
    }

    const uint32_t end = dl.base + dl.size;
    if (dl.writePtr > end || (end - dl.writePtr) < sizeBytes) {
        return false;
    }

    // Guest-visible bytes are written through the ordinary store path, so
    // unaligned cursors, MMIO policy and executable-write guards all behave as
    // they do for a single store. The cursor and count advance per element so a
    // failed write in the middle leaves exactly the completed prefix recorded.
    try {
        uint32_t offset = 0;
        for (; offset + 4u <= sizeBytes; offset += 4u) {
            Memory::Write32(dl.writePtr, ReadBE32(data + offset));
            dl.writePtr += 4u;
            dl.count += 4u;
        }
        if (offset + 2u <= sizeBytes) {
            Memory::Write16(dl.writePtr, ReadBE16(data + offset));
            dl.writePtr += 2u;
            dl.count += 2u;
            offset += 2u;
        }
        if (offset < sizeBytes) {
            Memory::Write8(dl.writePtr, data[offset]);
            dl.writePtr += 1u;
            dl.count += 1u;
        }
    } catch (const Memory::AccessViolation&) {
    }
    return true;
}

extern "C" void GxQueueExecBurst(const uint8_t* data, uint32_t sizeBytes);
extern "C" void GX_HLE_FIFO_WriteBurst(const uint8_t* data, uint32_t sizeBytes) {
#if defined(__WIIU__)
    if (data != nullptr && sizeBytes != 0 && GxQueue::Deferring()) {
        if (g_dlRecordState.active) {
            if (!WriteDisplayListBurst(data, sizeBytes)) HleFifoWriteBurstChunked(data, sizeBytes);
            return;
        }
        GxQueue::PushBurst(data, sizeBytes);
        return;
    }
#endif
    GxQueueExecBurst(data, sizeBytes);
}
extern "C" void GxQueueExecBurst(const uint8_t* data, uint32_t sizeBytes) {
    if (data == nullptr || sizeBytes == 0) {
        return;
    }

    if (IsDisplayListActive() && WriteDisplayListBurst(data, sizeBytes)) {
        return;
    }
#if defined(__WIIU__)
    if (g_wiiuProfMode & 32u) return;
#endif

    const uint32_t applied = ApplyFifoPacketsDirect(data, sizeBytes);
    if (applied < sizeBytes) {
        HleFifoWriteBurstChunked(data + applied, sizeBytes - applied);
    }
}

// Desktop forwards decoded CP writes to Aurora's shadow state. On Wii U the
// authoritative state is already g_hleGxState and the native GX2 sink reads it
// directly, so forwarding back through Aurora would re-enter the desktop renderer.
void GxCpDecode::GxCpDecodeForwardToAurora(uint8_t reg, uint32_t value) {
#if defined(__WIIU__)
    (void)reg;
    (void)value;
#else
    const uint8_t packet[6] = {0x08, reg, uint8_t(value >> 24), uint8_t(value >> 16), uint8_t(value >> 8), uint8_t(value)};
    GXCallDisplayList(packet, sizeof(packet));
#endif
}


// NO100F XFB triple buffer (r13 0x80278280: displayed -27584, queued -27580): true when fn_80176B30
// must wait for the post-retrace callback to free a buffer (patch_no100f_shards.sh).
extern "C" bool WiiUNo100fXfbRingFull() {
    const int32_t displayed = static_cast<int32_t>(Memory::Read32(0x80278280u - 27584u));
    const int32_t queued = static_cast<int32_t>(Memory::Read32(0x80278280u - 27580u));
    const int32_t d = queued - displayed;
    return d == -1 || d == 2;
}
