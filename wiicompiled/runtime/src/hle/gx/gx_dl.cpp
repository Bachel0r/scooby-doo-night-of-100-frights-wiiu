#include <cstdint>
#if defined(__WIIU__)
extern "C" uint64_t g_wiiuProfDl[8];
static bool g_rawDraw = false;  // this draw is transformed by the GPU: no per-vertex bbox
extern "C" uint64_t g_wiiuProfX[8];
// Fine split of a display-list draw (ticks): 0 capture, 1 plans, 2 state hash, 3 miss bookkeeping,
// 4 GXBegin, 5 GXEnd, 6 restore, 7 draws counted; 8 packet total, 9 packet GXEnd, 10 packet count.
extern "C" uint64_t g_wiiuProfFine[12];
extern "C" uint64_t g_wiiuStateParts[4];
extern "C" uint64_t g_wiiuProfStatePart[4];
extern "C" volatile uint32_t g_wiiuDiagDl[8] __asm__("g_wiiuDiag") __attribute__((weak));
extern "C" uint64_t g_wiiuProfMissState, g_wiiuProfMissData, g_wiiuProfMissBoth, g_wiiuProfMissSame;  // [0] hash ticks [1] hit ticks [2] miss-store verts [3] no plan [4] plan not cacheable [5] lit [6] bad index
void RaisePeInterruptForBp(uint32_t bpWord);  // gx_fifo.cpp
extern "C" uint64_t g_wiiuProfDlLoop;
extern "C" uint64_t g_wiiuProfDlFastVerts;
extern "C" uint64_t g_wiiuProfDlRawLoop, g_wiiuProfDlRawVerts;
extern "C" volatile uint32_t g_wiiuDrawLogWindow;
extern "C" volatile uint32_t g_wiiuProfMode;
extern void WiiUNativeLog(const char* format, ...) __attribute__((weak));
extern "C" uint32_t g_wiiuInDlDraw;
extern "C" uint32_t g_wiiuDumpDraw, g_wiiuFrameDrawIndex;
extern "C" long long OSGetTime(void);
#endif

extern "C" void aurora_spm_vtx_state(uint8_t* desc26, uint8_t* fmt8x26x3);
#include "gx_internal.h"
#include "runtime_log.h"
#include "gx_stream_common.h"
#include "gx_cp_decode.h"
#include "isa/big_endian.h"

#include <cstdlib>
#include <unordered_map>
#include <limits>
bool WiiUDebugFlag(const char* name) __attribute__((weak));

// The display-list scan cache validates a cached scan against the live guest
// bytes with a 64-bit digest. Desktop uses XXH3; the native Wii U target keeps
// this small cache self-contained and uses the local FNV-1a implementation below.
#if !defined(__WIIU__)
#include <xxhash.h>
#endif

namespace aurora::gx::fifo {
bool in_display_list();
bool submit_raw_draw(GXPrimitive prim, GXVtxFmt fmt, const uint8_t* vertices, uint16_t vtxCount,
                     uint32_t vertexBytes);
}

namespace {

// Opcode constants and the stream helpers this file shares with gx_fifo.cpp /
// gx_vertex.cpp; see gx_stream_common.h.
using namespace GxCmd;
using namespace GxStream;
using GxCpDecode::ApplyCpRegWrite;
using GxCpDecode::SameVtxAttrFmt;

// Small display lists dominate the in-race call count. Cache them as well, but
// cap both individual entries and aggregate copied command bytes so malformed
// guest input cannot turn this optimization into unbounded host allocation.
constexpr uint32_t kDlScanCacheMaxEntryBytes = 64u * 1024u;
// SPM gn3_12 calls ~10k distinct lists per frame; at 8192 the cache cleared itself every frame.
constexpr size_t kDlScanCacheMaxEntries = 65536;
constexpr size_t kDlScanCacheMaxStoredBytes = 32u * 1024u * 1024u;

// Display-list write tracking (audit F6a): re-digesting every list every call is the
// costliest step of GX__CallDisplayList, and wasted on BRRES shape lists that are written
// once at load and never touched again.
constexpr uint64_t kDlWriteGenerationUntracked = GxGuestWrite::kUntracked;

// Byte footprint of one vertex of the currently configured layout. Indexed attributes are
// sized before the matrix-attribute check here (unlike BuildScanVertexLayout), but a
// GX_INDEX16 matrix attribute is impossible on real hardware so both are unreachable.
static uint32_t CalcDLVertexSize(GXVtxFmt vtxfmt) {
    uint32_t size = 0;
    for (int attr = 0; attr < 26; ++attr) {
        const auto type = g_hleGxState.vtxDesc[attr];
        if (type == GX_NONE) continue;
        const auto& fmt = g_hleGxState.vtxAttrFmt[vtxfmt][attr];
        if (type == GX_INDEX8) size += (attr == GX_VA_NRM) ? NormalIndexCount(fmt) : 1u;
        else if (type == GX_INDEX16) size += ((attr == GX_VA_NRM) ? NormalIndexCount(fmt) : 1u) * 2u;
        else if (type == GX_DIRECT) {
            size += DirectAttrByteSize(static_cast<GXAttr>(attr), fmt, /*matrixAttrIsOneByte=*/true,
                                       /*fallbackComps=*/0u);
        }
    }
    return size;
}

static void ApplyAuroraVtxDesc();
static void ApplyAuroraVtxAttrFmtForDisplayList(GXVtxFmt fmt, bool mixed);
static void SyncAppliedVtxStateFromHleReal();
static void SubmitLytDrawPacket(const uint8_t* packet, uint32_t packetBytes);
static void ParseDisplayList(const uint8_t* data, uint32_t nbytes);

static inline uint8_t ScaleLytAlpha(uint8_t alpha, uint32_t modulate) {
    const int32_t product = static_cast<int32_t>(alpha) * static_cast<int32_t>(modulate & 0xFFu);
    const int32_t magic = static_cast<int32_t>(0x80808081u);
    int32_t quotient = static_cast<int32_t>((static_cast<int64_t>(magic) * product) >> 32);
    quotient = static_cast<int32_t>(quotient + product) >> 7;
    quotient += (static_cast<uint32_t>(quotient) >> 31);
    return static_cast<uint8_t>(quotient);
}

static inline uint32_t ReadLytColor(uint32_t colorAddr, int index) {
    return Memory::Read32(colorAddr + static_cast<uint32_t>(index * 4));
}

static inline uint32_t ReadModulatedLytColor(uint32_t colorAddr, int index, uint32_t alpha) {
    const uint32_t addr = colorAddr + static_cast<uint32_t>(index * 4);
    const uint8_t r = Memory::Read8(addr);
    const uint8_t g = Memory::Read8(addr + 1);
    const uint8_t b = Memory::Read8(addr + 2);
    uint8_t a = Memory::Read8(addr + 3);
    if ((alpha & 0xFFu) != 0xFFu) {
        a = ScaleLytAlpha(a, alpha);
    }
    return (static_cast<uint32_t>(r) << 24) |
           (static_cast<uint32_t>(g) << 16) |
           (static_cast<uint32_t>(b) << 8) |
           static_cast<uint32_t>(a);
}

static inline void AppendLytTexCoords(uint8_t* packet, uint32_t& pos, uint32_t texCoordAddr,
                                      int texCoordCount, uint32_t cornerOffset) {
    if (texCoordCount <= 0) {
        return;
    }
    for (int i = 0; i < texCoordCount; ++i) {
        const uint32_t coordAddr = texCoordAddr + static_cast<uint32_t>(i * 32) + cornerOffset;
        BigEndian::AppendFloat32(packet, pos, Memory::ReadFloat32(coordAddr));
        BigEndian::AppendFloat32(packet, pos, Memory::ReadFloat32(coordAddr + 4));
    }
}

static inline void AppendLytQuadVertex(uint8_t* packet, uint32_t& pos, float x, float y,
                                       uint32_t texCoordAddr, int texCoordCount,
                                       uint32_t cornerOffset, const uint32_t* colors, int colorIndex) {
    BigEndian::AppendFloat32(packet, pos, x);
    BigEndian::AppendFloat32(packet, pos, y);
    if (colors) {
        BigEndian::Append32(packet, pos, colors[colorIndex]);
    }
    AppendLytTexCoords(packet, pos, texCoordAddr, texCoordCount, cornerOffset);
}

// The four corners of an nw4r::lyt quad, in the order GX_QUADS expects, with
// each corner's texcoord byte offset and colour index. The winding order is
// load-bearing and both emit paths below share this one copy of it.
static inline void AppendLytQuadVertices(uint8_t* packet, uint32_t& pos, float x0, float y0,
                                         float x1, float y1, uint32_t texCoordAddr,
                                         int texCoordCount, const uint32_t* colors) {
    AppendLytQuadVertex(packet, pos, x0, y0, texCoordAddr, texCoordCount, 0, colors, 0);
    AppendLytQuadVertex(packet, pos, x1, y0, texCoordAddr, texCoordCount, 8, colors, 1);
    AppendLytQuadVertex(packet, pos, x1, y1, texCoordAddr, texCoordCount, 24, colors, 3);
    AppendLytQuadVertex(packet, pos, x0, y1, texCoordAddr, texCoordCount, 16, colors, 2);
}

static bool CanSubmitLytDrawDirect(int texCoordCount, const uint32_t* colors) {
    if (texCoordCount < 0 || texCoordCount > 8) {
        return false;
    }
    const auto& posFmt = g_hleGxState.vtxAttrFmt[GX_VTXFMT0][GX_VA_POS];
    if (g_hleGxState.vtxDesc[GX_VA_POS] != GX_DIRECT ||
        posFmt.cnt != GX_POS_XY ||
        posFmt.type != GX_F32) {
        return false;
    }

    const bool hasColors = colors != nullptr;
    const auto& clrFmt = g_hleGxState.vtxAttrFmt[GX_VTXFMT0][GX_VA_CLR0];
    if (hasColors) {
        if (g_hleGxState.vtxDesc[GX_VA_CLR0] != GX_DIRECT ||
            clrFmt.cnt != GX_CLR_RGBA ||
            clrFmt.type != GX_RGBA8) {
            return false;
        }
    } else if (g_hleGxState.vtxDesc[GX_VA_CLR0] != GX_NONE) {
        return false;
    }

    if (g_hleGxState.vtxDesc[GX_VA_NRM] != GX_NONE ||
        g_hleGxState.vtxDesc[GX_VA_CLR1] != GX_NONE) {
        return false;
    }

    for (int attr = GX_VA_PNMTXIDX; attr <= GX_VA_TEX7MTXIDX; ++attr) {
        if (g_hleGxState.vtxDesc[attr] != GX_NONE) {
            return false;
        }
    }

    for (int i = 0; i < 8; ++i) {
        const GXAttr attr = static_cast<GXAttr>(GX_VA_TEX0 + i);
        const auto& fmt = g_hleGxState.vtxAttrFmt[GX_VTXFMT0][attr];
        if (i < texCoordCount) {
            if (g_hleGxState.vtxDesc[attr] != GX_DIRECT ||
                fmt.cnt != GX_TEX_ST ||
                fmt.type != GX_F32) {
                return false;
            }
        } else if (g_hleGxState.vtxDesc[attr] != GX_NONE) {
            return false;
        }
    }

    return true;
}

static bool SubmitLytDrawDirect(float x0, float y0, float x1, float y1, int texCoordCount,
                                uint32_t texCoordAddr, const uint32_t* colors) {
#if defined(__WIIU__)
    // Native GX2 submission flows through the guest GX display-list parser.
    // The Aurora shortcut is only valid on the desktop renderer.
    (void)x0; (void)y0; (void)x1; (void)y1; (void)texCoordCount;
    (void)texCoordAddr; (void)colors;
    return false;
#else
    if (!CanSubmitLytDrawDirect(texCoordCount, colors)) {
        return false;
    }


    EnsureAuroraFrameActive();

    ApplyAuroraVtxDesc();

    ApplyAuroraVtxAttrFmtForDisplayList(GX_VTXFMT0, false);

    EnsureDefaultGxAlphaCompare();


    std::array<uint8_t, 4u * (8u + 4u + 8u * 8u)> vertices{};
    uint32_t pos = 0;
    AppendLytQuadVertices(vertices.data(), pos, x0, y0, x1, y1, texCoordAddr, texCoordCount, colors);

    if (!aurora::gx::fifo::submit_raw_draw(GX_QUADS, GX_VTXFMT0, vertices.data(), 4, pos)) {
        return false;
    }
    GXMarkFrameWork();

    SyncAppliedVtxStateFromHleReal();
    return true;

#endif
}

static inline void EmitLytDrawQuad(uint32_t posAddr, uint32_t sizeAddr, int texCoordCount,
                                   uint32_t texCoordAddr, const uint32_t* colors) {
    const float x0 = Memory::ReadFloat32(posAddr);
    const float y0 = Memory::ReadFloat32(posAddr + 4);
    // The casts pin the arithmetic to PPC single precision regardless of the
    // host's FLT_EVAL_METHOD.
    const float x1 = static_cast<float>(x0 + Memory::ReadFloat32(sizeAddr));
    const float y1 = static_cast<float>(y0 - Memory::ReadFloat32(sizeAddr + 4));

    if (SubmitLytDrawDirect(x0, y0, x1, y1, texCoordCount, texCoordAddr, colors)) {
        return;
    }

    // GX has exactly 8 texture coordinates, so nw4r::lyt cannot ask for more.
    // The fixed packet buffer below is sized for that maximum; bail rather than
    // overrun it if the guest ever hands us something else.
    if (texCoordCount > 8) {
        return;
    }

    std::array<uint8_t, 3u + 4u * (8u + 4u + 8u * 8u)> packet{};
    uint32_t pos = 0;
    packet[pos++] = GX_DRAW_QUADS_CMD | GX_VTXFMT0;
    BigEndian::Append16(packet.data(), pos, 4);
    AppendLytQuadVertices(packet.data(), pos, x0, y0, x1, y1, texCoordAddr, texCoordCount, colors);
    SubmitLytDrawPacket(packet.data(), pos);
}

static uint32_t SubmitDLVertex(const uint8_t* ptr, GXVtxFmt vtxfmt, const GXAttrType* sourceVtxDesc) {
    uint32_t offset = 0;
    for (int attr = 0; attr < 26; ++attr) {
        const auto type = sourceVtxDesc[attr]; if (type == GX_NONE) continue;
        const auto& fmt = g_hleGxState.vtxAttrFmt[vtxfmt][attr];
        const GXAttr gxAttr = static_cast<GXAttr>(attr);
        if (type == GX_INDEX8) {
            const uint32_t indexCount = (gxAttr == GX_VA_NRM) ? NormalIndexCount(fmt) : 1u;
            if (gxAttr == GX_VA_NRM && indexCount == 3u) {
                const u32 indices[3] = {ptr[offset], ptr[offset + 1], ptr[offset + 2]};
                SubmitIndexedNormalNBT3(indices, fmt);
            } else if (gxAttr == GX_VA_POS && ptr[offset] == 0xFFu) {
                SubmitSkippedPosition();
            } else {
                SubmitIndexedAttribute(gxAttr, ptr[offset]);
            }
            offset += indexCount;
        }
        else if (type == GX_INDEX16) {
            const uint32_t indexCount = (gxAttr == GX_VA_NRM) ? NormalIndexCount(fmt) : 1u;
            if (gxAttr == GX_VA_NRM && indexCount == 3u) {
                const u32 indices[3] = {
                    ReadBE16(ptr + offset),
                    ReadBE16(ptr + offset + 2),
                    ReadBE16(ptr + offset + 4),
                };
                SubmitIndexedNormalNBT3(indices, fmt);
            } else if (gxAttr == GX_VA_POS && ReadBE16(ptr + offset) == 0xFFFFu) {
                SubmitSkippedPosition();
            } else {
                SubmitIndexedAttribute(gxAttr, ReadBE16(ptr + offset));
            }
            offset += indexCount * 2u;
        }
        else if (type == GX_DIRECT) {
            float comps[9]{};
            switch (attr) {
            case GX_VA_PNMTXIDX: {
                const u8 idx = ptr[offset];
                offset += 1;
                SpmBBoxVertexMatrix(idx);  // per-vertex position/normal matrix, as the FIFO path does
                GXMatrixIndex1u8(gxAttr, idx);
                break;
            }
            case GX_VA_TEX0MTXIDX: case GX_VA_TEX1MTXIDX: case GX_VA_TEX2MTXIDX:
            case GX_VA_TEX3MTXIDX: case GX_VA_TEX4MTXIDX: case GX_VA_TEX5MTXIDX:
            case GX_VA_TEX6MTXIDX: case GX_VA_TEX7MTXIDX:
                GXMatrixIndex1u8(gxAttr, ptr[offset]);
                offset += 1;
                break;
            case GX_VA_POS: {
                int count = static_cast<int>(AttrCompCount(GX_VA_POS, fmt, 0u)), compSize = GetCompSizeBytes(fmt.type);
                for (int i = 0; i < count; ++i) {
                    comps[i] = ReadStreamComp(ptr + offset, fmt.type, fmt.frac);
                    offset += compSize;
                }
                SubmitAttribute(gxAttr, comps, fmt);
                break;
            }
            case GX_VA_NRM: {
                int count = static_cast<int>(AttrCompCount(GX_VA_NRM, fmt, 0u)), compSize = GetCompSizeBytes(fmt.type);
                for (int i = 0; i < count; ++i) {
                    comps[i] = ReadStreamComp(ptr + offset, fmt.type, fmt.frac);
                    offset += compSize;
                }
                SubmitAttribute(gxAttr, comps, fmt);
                break;
            }
            case GX_VA_CLR0: case GX_VA_CLR1: {
                GXColor color{};
                DecodeColorBytes(ptr + offset, fmt.type, fmt.cnt, color);
                offset += ColorByteSize(fmt.type, fmt.cnt);
                if (fmt.cnt == GX_CLR_RGB) GXColor3u8(color.r, color.g, color.b); else GXColor4u8(color.r, color.g, color.b, color.a);
                break;
            }
            case GX_VA_TEX0: case GX_VA_TEX1: case GX_VA_TEX2: case GX_VA_TEX3: case GX_VA_TEX4: case GX_VA_TEX5: case GX_VA_TEX6: case GX_VA_TEX7: {
                // All eight GX_VA_TEXn share one component layout.
                int count = static_cast<int>(AttrCompCount(GX_VA_TEX0, fmt, 0u)), compSize = GetCompSizeBytes(fmt.type);
                for (int i = 0; i < count; ++i) {
                    comps[i] = ReadStreamComp(ptr + offset, fmt.type, fmt.frac);
                    offset += compSize;
                }
                SubmitAttribute(gxAttr, comps, fmt);
                break;
            }
            default: break;
            }
        }
    }
    return offset;
}

#if defined(__WIIU__)
// Fast display-list vertex decode. The generic SubmitDLVertex walks all 26 attributes per vertex,
// re-derives every format, and reads indexed arrays one checked guest load at a time (twice per
// component). Here the layout is resolved once per draw: only the present attributes, with their
// sizes, scale factors and a host pointer to each indexed array. The sink calls and their order are
// the same as the generic path, so the output is identical; layouts it does not cover (NBT normals,
// arrays outside MEM1) fall back to it.
extern "C" void WiiUSetGXTexCoord(uint32_t coord, float s, float t);
namespace {
enum FastKind : uint8_t { kFastPnMtx, kFastTexMtx, kFastPos, kFastNrm, kFastClr, kFastTex };
struct FastAttr {
    FastKind kind;
    uint8_t attr;
    uint8_t desc;      // GX_DIRECT / GX_INDEX8 / GX_INDEX16
    uint8_t type;      // GXCompType
    uint8_t cnt;       // GXCompCnt
    uint8_t comps;
    uint8_t compSize;
    uint8_t directBytes;
    float scale;       // 1 / (1 << frac)
    const uint8_t* host;
    uint32_t stride;
    uint32_t limit;    // bytes readable from host
};
struct FastPlan { FastAttr a[26]; uint32_t n = 0; };

inline float FastComp(const uint8_t* p, uint8_t type, float scale) {
    switch (type) {
    case GX_U8: return static_cast<float>(p[0]) * scale;
    case GX_S8: return static_cast<float>(static_cast<int8_t>(p[0])) * scale;
    case GX_U16: return static_cast<float>(ReadBE16(p)) * scale;
    case GX_S16: return static_cast<float>(static_cast<int16_t>(ReadBE16(p))) * scale;
    default: return BigEndian::ReadFloat32(p);  // unaligned-safe on the Wii U CPU
    }
}

bool BuildFastPlan(GXVtxFmt vtxfmt, const GXAttrType* desc, FastPlan& plan) {
    plan.n = 0;
    for (int attr = 0; attr < 26; ++attr) {
        const GXAttrType type = desc[attr];
        if (type == GX_NONE) continue;
        const auto& fmt = g_hleGxState.vtxAttrFmt[vtxfmt][attr];
        FastAttr fa{};
        fa.attr = static_cast<uint8_t>(attr);
        fa.desc = static_cast<uint8_t>(type);
        fa.type = static_cast<uint8_t>(fmt.type);
        fa.cnt = static_cast<uint8_t>(fmt.cnt);
        fa.scale = fmt.frac ? 1.0f / static_cast<float>(1u << fmt.frac) : 1.0f;
        if (attr == GX_VA_PNMTXIDX || (attr >= GX_VA_TEX0MTXIDX && attr <= GX_VA_TEX7MTXIDX)) {
            if (type != GX_DIRECT) return false;
            fa.kind = attr == GX_VA_PNMTXIDX ? kFastPnMtx : kFastTexMtx;
            fa.directBytes = 1;
        } else if (attr == GX_VA_POS || attr == GX_VA_NRM || (attr >= GX_VA_TEX0 && attr <= GX_VA_TEX7) ||
                   attr == GX_VA_CLR0 || attr == GX_VA_CLR1) {
            if (attr == GX_VA_NRM && (fmt.cnt == GX_NRM_NBT || fmt.cnt == GX_NRM_NBT3)) return false;
            fa.kind = attr == GX_VA_POS ? kFastPos : attr == GX_VA_NRM ? kFastNrm
                    : (attr == GX_VA_CLR0 || attr == GX_VA_CLR1) ? kFastClr : kFastTex;
            if (fa.kind == kFastClr) {
                fa.compSize = 0;
                fa.comps = 0;
                fa.directBytes = static_cast<uint8_t>(ColorByteSize(fmt.type, fmt.cnt));
            } else {
                fa.comps = static_cast<uint8_t>(AttrCompCount(static_cast<GXAttr>(attr), fmt, 0u));
                fa.compSize = static_cast<uint8_t>(GetCompSizeBytes(fmt.type));
                fa.directBytes = static_cast<uint8_t>(fa.comps * fa.compSize);
            }
            if (type == GX_INDEX8 || type == GX_INDEX16) {
                const auto& arr = g_hleGxState.vtxArray[attr];
                if (arr.base == 0 || arr.stride == 0) return false;
                const uint32_t phys = arr.base & 0x3FFFFFFFu;
                if (phys >= 0x01800000u) return false;
                const uint32_t limit = 0x01800000u - phys;
                if (!Memory::Contains(arr.base, limit)) return false;
                fa.host = static_cast<const uint8_t*>(GuestToHostPtr(arr.base, limit));
                if (!fa.host) return false;
                fa.stride = arr.stride;
                fa.limit = limit;
            } else if (type != GX_DIRECT) {
                return false;
            }
        } else {
            return false;  // NBT pseudo-attributes, light/matrix arrays: generic path
        }
        plan.a[plan.n++] = fa;
    }
    return true;
}

uint32_t SubmitDLVertexFast(const uint8_t* ptr, const FastPlan& plan) {
    uint32_t offset = 0;
    for (uint32_t k = 0; k < plan.n; ++k) {
        const FastAttr& fa = plan.a[k];
        if (fa.kind == kFastPnMtx) {
            const uint8_t idx = ptr[offset++];
            SpmBBoxVertexMatrix(idx);
            GXMatrixIndex1u8(GX_VA_PNMTXIDX, idx);
            continue;
        }
        if (fa.kind == kFastTexMtx) {
            GXMatrixIndex1u8(static_cast<GXAttr>(fa.attr), ptr[offset++]);
            continue;
        }
        const uint8_t* src;
        bool indexed = false;
        if (fa.desc == GX_DIRECT) {
            src = ptr + offset;
            offset += fa.directBytes;
        } else {
            uint32_t index;
            if (fa.desc == GX_INDEX8) { index = ptr[offset]; offset += 1; if (fa.kind == kFastPos && index == 0xFFu) { SubmitSkippedPosition(); continue; } }
            else { index = ReadBE16(ptr + offset); offset += 2; if (fa.kind == kFastPos && index == 0xFFFFu) { SubmitSkippedPosition(); continue; } }
            const uint32_t at = index * fa.stride;
            if (at + fa.directBytes > fa.limit) continue;
            src = fa.host + at;
            indexed = true;
        }
        if (g_wiiuProfMode & 4u) continue;
        if ((g_wiiuProfMode & 8u) && fa.kind == kFastPos) continue;
        if ((g_wiiuProfMode & 16u) && fa.kind != kFastPos) continue;
        switch (fa.kind) {
        case kFastPos: {
            float c[3] = {0.0f, 0.0f, 0.0f};
            for (uint32_t i = 0; i < fa.comps; ++i) c[i] = FastComp(src + i * fa.compSize, fa.type, fa.scale);
            if (!g_rawDraw) SpmBBoxPosition(c, fa.comps);
            if (fa.comps == 2) GXPosition2f32(c[0], c[1]); else GXPosition3f32(c[0], c[1], c[2]);
            break;
        }
        case kFastNrm: {
            if (indexed && fa.type != GX_F32) {
                // Same as the generic indexed path: raw integer components.
                switch (fa.type) {
                case GX_U8: GXNormal3u8(src[0], src[1], src[2]); break;
                case GX_S8: GXNormal3s8(static_cast<int8_t>(src[0]), static_cast<int8_t>(src[1]), static_cast<int8_t>(src[2])); break;
                case GX_U16: GXNormal3u16(ReadBE16(src), ReadBE16(src + 2), ReadBE16(src + 4)); break;
                default: GXNormal3s16(static_cast<int16_t>(ReadBE16(src)), static_cast<int16_t>(ReadBE16(src + 2)),
                                      static_cast<int16_t>(ReadBE16(src + 4))); break;
                }
            } else {
                GXNormal3f32(FastComp(src, fa.type, fa.scale), FastComp(src + fa.compSize, fa.type, fa.scale),
                             FastComp(src + 2u * fa.compSize, fa.type, fa.scale));
            }
            break;
        }
        case kFastClr: {
            GXColor color{};
            DecodeColorBytes(src, static_cast<GXCompType>(fa.type), static_cast<GXCompCnt>(fa.cnt), color);
            if (fa.cnt == GX_CLR_RGB) GXColor3u8(color.r, color.g, color.b);
            else GXColor4u8(color.r, color.g, color.b, color.a);
            break;
        }
        case kFastTex: {
            const float s0 = FastComp(src, fa.type, fa.scale);
            const float t0 = fa.comps > 1 ? FastComp(src + fa.compSize, fa.type, fa.scale) : 0.0f;
            WiiUSetGXTexCoord(static_cast<uint32_t>(fa.attr - GX_VA_TEX0), s0, t0);
            break;
        }
        default: break;
        }
    }
    return offset;
}

// Raw draws decoded straight into the sink's vertex array (WiiUSinkRawDirectBegin), the same
// values SubmitDLVertexFast + the sink's raw EmitVertex produce, without a call per attribute.
struct RawDirectVertex { float position[4]; float color[4]; float normal[3]; float texCoords[8][2]; };
static_assert(sizeof(RawDirectVertex) == 27 * sizeof(float), "must match WiiU::GX2Renderer::Vertex");
extern "C" void* WiiUSinkRawDirectBegin(uint32_t count, uint8_t* texKind, uint8_t* texSrc, float* texMat,
                                         float* color, float* tex, float* normal);
extern "C" void WiiUSinkRawDirectEnd(uint32_t count, const float* color, const float* tex, bool ok);

bool DecodeRawDirect(const uint8_t* ptr, uint16_t count, const FastPlan& plan, uint32_t& consumed) {
    for (uint32_t k = 0; k < plan.n; ++k)
        if (plan.a[k].kind == kFastPnMtx || plan.a[k].kind == kFastTexMtx) return false;
    uint8_t texKind[8], texSrc[8];
    float texMat[8 * 12];
    float color[4], tex[16], nrm[3];
    auto* out = static_cast<RawDirectVertex*>(WiiUSinkRawDirectBegin(count, texKind, texSrc, texMat, color, tex, nrm));
    if (!out) return false;
    const float nan = std::numeric_limits<float>::quiet_NaN();
    uint32_t offset = 0;
    int lastNrm = -1;  // plan index of the last vertex's normal, set into the GX state after the loop
    const uint8_t* lastNrmSrc = nullptr;
    bool lastNrmIndexed = false;
    for (uint16_t v = 0; v < count; ++v) {
        RawDirectVertex& o = out[v];
        bool havePos = false;
        for (uint32_t k = 0; k < plan.n; ++k) {
            const FastAttr& fa = plan.a[k];
            const uint8_t* src;
            if (fa.desc == GX_DIRECT) {
                src = ptr + offset;
                offset += fa.directBytes;
            } else {
                uint32_t index;
                if (fa.desc == GX_INDEX8) { index = ptr[offset]; offset += 1; if (fa.kind == kFastPos && index == 0xFFu) index = 0xFFFFFFFFu; }
                else { index = ReadBE16(ptr + offset); offset += 2; if (fa.kind == kFastPos && index == 0xFFFFu) index = 0xFFFFFFFFu; }
                if (index == 0xFFFFFFFFu) {  // skipped position: a NaN vertex, as SubmitSkippedPosition
                    o.position[0] = o.position[1] = o.position[2] = nan; o.position[3] = 1.0f;
                    havePos = true;
                    continue;
                }
                const uint32_t at = index * fa.stride;
                if (at + fa.directBytes > fa.limit) {
                    if (fa.kind == kFastPos) { WiiUSinkRawDirectEnd(0, color, tex, false); return false; }
                    continue;  // keeps the current value, as the per-attribute path does
                }
                src = fa.host + at;
            }
            switch (fa.kind) {
            case kFastPos:
                o.position[0] = FastComp(src, fa.type, fa.scale);
                o.position[1] = FastComp(src + fa.compSize, fa.type, fa.scale);
                o.position[2] = fa.comps > 2 ? FastComp(src + 2u * fa.compSize, fa.type, fa.scale) : 0.0f;
                o.position[3] = 1.0f;
                havePos = true;
                break;
            case kFastNrm:
                if (v + 1u == count) { lastNrm = static_cast<int>(k); lastNrmSrc = src; lastNrmIndexed = fa.desc != GX_DIRECT; }
                // Same values the GXNormal* calls store (indexed integer normals stay unscaled).
                if (fa.desc != GX_DIRECT && fa.type != GX_F32) {
                    switch (fa.type) {
                    case GX_U8: nrm[0] = src[0]; nrm[1] = src[1]; nrm[2] = src[2]; break;
                    case GX_S8: nrm[0] = static_cast<int8_t>(src[0]); nrm[1] = static_cast<int8_t>(src[1]); nrm[2] = static_cast<int8_t>(src[2]); break;
                    case GX_U16: nrm[0] = ReadBE16(src); nrm[1] = ReadBE16(src + 2); nrm[2] = ReadBE16(src + 4); break;
                    default: nrm[0] = static_cast<int16_t>(ReadBE16(src)); nrm[1] = static_cast<int16_t>(ReadBE16(src + 2));
                             nrm[2] = static_cast<int16_t>(ReadBE16(src + 4)); break;
                    }
                } else {
                    nrm[0] = FastComp(src, fa.type, fa.scale);
                    nrm[1] = FastComp(src + fa.compSize, fa.type, fa.scale);
                    nrm[2] = FastComp(src + 2u * fa.compSize, fa.type, fa.scale);
                }
                break;
            case kFastClr: {
                GXColor c{};
                DecodeColorBytes(src, static_cast<GXCompType>(fa.type), static_cast<GXCompCnt>(fa.cnt), c);
                color[0] = c.r / 255.0f; color[1] = c.g / 255.0f; color[2] = c.b / 255.0f;
                color[3] = fa.cnt == GX_CLR_RGB ? 1.0f : c.a / 255.0f;
                break;
            }
            case kFastTex: {
                const uint32_t t = static_cast<uint32_t>(fa.attr - GX_VA_TEX0) & 7u;
                tex[t * 2] = FastComp(src, fa.type, fa.scale);
                tex[t * 2 + 1] = fa.comps > 1 ? FastComp(src + fa.compSize, fa.type, fa.scale) : 0.0f;
                break;
            }
            default: break;
            }
        }
        if (!havePos) { WiiUSinkRawDirectEnd(0, color, tex, false); return false; }
        for (int i = 0; i < 4; ++i) o.color[i] = color[i];
        o.normal[0] = o.normal[1] = o.normal[2] = 0.0f;
        for (uint32_t c = 0; c < 8u; ++c) {
            const uint8_t kind = texKind[c];
            const float* in = &tex[(texSrc[c] & 7u) * 2u];
            if (kind == 0) { o.texCoords[c][0] = in[0]; o.texCoords[c][1] = in[1]; continue; }
            if (texKind[c] == 2) {
                o.texCoords[c][0] = o.texCoords[texSrc[c] & 7u][0];
                o.texCoords[c][1] = o.texCoords[texSrc[c] & 7u][1];
                continue;
            }
            float x, y, z;
            if (kind == 1) { x = in[0]; y = in[1]; z = 1.0f; }
            else {
                const float* src3 = kind == 3 ? nrm : o.position;
                x = src3[0]; y = src3[1]; z = texSrc[c] ? 1.0f : src3[2];
            }
            const float* C = &texMat[c * 12u];
            float S = C[0] * x + C[1] * y + C[2] * z + C[3];
            float T = C[4] * x + C[5] * y + C[6] * z + C[7];
            const float Q = C[8] * x + C[9] * y + C[10] * z + C[11];
            if (Q != 0.0f) { S /= Q; T /= Q; }
            o.texCoords[c][0] = S;
            o.texCoords[c][1] = T;
        }
    }
    WiiUSinkRawDirectEnd(count, color, tex, true);
    if (lastNrm >= 0) {  // leave the GX normal state as the per-attribute path would
        const FastAttr& fa = plan.a[lastNrm];
        const uint8_t* src = lastNrmSrc;
        if (lastNrmIndexed && fa.type != GX_F32) {
            switch (fa.type) {
            case GX_U8: GXNormal3u8(src[0], src[1], src[2]); break;
            case GX_S8: GXNormal3s8(static_cast<int8_t>(src[0]), static_cast<int8_t>(src[1]), static_cast<int8_t>(src[2])); break;
            case GX_U16: GXNormal3u16(ReadBE16(src), ReadBE16(src + 2), ReadBE16(src + 4)); break;
            default: GXNormal3s16(static_cast<int16_t>(ReadBE16(src)), static_cast<int16_t>(ReadBE16(src + 2)),
                                  static_cast<int16_t>(ReadBE16(src + 4))); break;
            }
        } else {
            GXNormal3f32(FastComp(src, fa.type, fa.scale), FastComp(src + fa.compSize, fa.type, fa.scale),
                         FastComp(src + 2u * fa.compSize, fa.type, fa.scale));
        }
    }
    consumed = offset;
    return true;
}

// The same vertices as DecodeRawDirect, one attribute at a time: a tight loop per data type instead
// of a switch per attribute and vertex. Values are moved as bit patterns in integer registers (a
// float built from an integer through memory stalls the CPU). Only the coordinates the draw uses
// are written; the buffer arrives zeroed. Returns false (nothing consumed) for anything unusual,
// and the caller then runs DecodeRawDirect.
extern "C" void* WiiUSinkRawColumnsBegin(uint32_t count, uint8_t* texKind, uint8_t* texSrc, float* texMat,
                                         float* color, float* tex, float* normal, uint32_t* coords);
inline uint32_t LoadBits(const uint8_t* p) { uint32_t v; __asm__("lwz%U1%X1 %0,%1" : "=r"(v) : "m"(*reinterpret_cast<const uint32_t*>(p))); return v; }
inline void StoreBits(float* p, uint32_t v) { __asm__("stw%U0%X0 %1,%0" : "=m"(*p) : "r"(v)); }
inline uint32_t FloatBits(float f) { uint32_t b; std::memcpy(&b, &f, 4); return b; }

// Bits of float(v) * 2^-frac for |v| < 2^24.
inline uint32_t IntBits(int32_t v, uint32_t frac) {
    if (v == 0) return 0;
    const uint32_t sign = static_cast<uint32_t>(v) & 0x80000000u;
    const uint32_t m = v < 0 ? 0u - static_cast<uint32_t>(v) : static_cast<uint32_t>(v);
    const uint32_t lz = static_cast<uint32_t>(__builtin_clz(m));
    return sign | ((158u - lz - frac) << 23) | (((m << lz) & 0x7FFFFFFFu) >> 8);
}
template <uint8_t Type> inline uint32_t CompBits(const uint8_t* p, uint32_t i, uint32_t frac) {
    if constexpr (Type == GX_U8) return IntBits(p[i], frac);
    else if constexpr (Type == GX_S8) return IntBits(static_cast<int8_t>(p[i]), frac);
    else if constexpr (Type == GX_U16) return IntBits(ReadBE16(p + i * 2u), frac);
    else if constexpr (Type == GX_S16) return IntBits(static_cast<int16_t>(ReadBE16(p + i * 2u)), frac);
    else return LoadBits(p + i * 4u);
}

struct Column { const uint8_t* stream; uint32_t stride; uint32_t count; const FastAttr* fa; uint32_t frac; };

// Calls each(vertex, source) for every vertex; false when an index is out of range or is the
// "skip this vertex" position.
template <class Each> __attribute__((always_inline)) inline bool WalkColumn(const Column& c, Each&& each) {
    const uint8_t* p = c.stream;
    const uint32_t n = c.count, step = c.stride;
    if (c.fa->desc == GX_DIRECT) {
        for (uint32_t v = 0; v < n; ++v, p += step) each(v, p);
        return true;
    }
    const uint8_t* host = c.fa->host;
    const uint32_t stride = c.fa->stride, limit = c.fa->limit - c.fa->directBytes;
    const bool pos = c.fa->kind == kFastPos;
    if (c.fa->desc == GX_INDEX8) {
        for (uint32_t v = 0; v < n; ++v, p += step) {
            const uint32_t i = *p, at = i * stride;
            if (at > limit || (pos && i == 0xFFu)) return false;
            each(v, host + at);
        }
        return true;
    }
    for (uint32_t v = 0; v < n; ++v, p += step) {
        const uint32_t i = ReadBE16(p), at = i * stride;
        if (at > limit || (pos && i == 0xFFFFu)) return false;
        each(v, host + at);
    }
    return true;
}
template <uint8_t Type, uint32_t N> bool FloatColumn(const Column& c, float* out) {
    const uint32_t frac = c.frac;
    return WalkColumn(c, [out, frac](uint32_t v, const uint8_t* src) __attribute__((always_inline)) {
        float* o = out + v * 27u;
        for (uint32_t i = 0; i < N; ++i) StoreBits(o + i, CompBits<Type>(src, i, frac));
    });
}
template <uint32_t N> bool FloatColumnOf(uint8_t type, const Column& c, float* out) {
    switch (type) {
    case GX_U8: return FloatColumn<GX_U8, N>(c, out);
    case GX_S8: return FloatColumn<GX_S8, N>(c, out);
    case GX_U16: return FloatColumn<GX_U16, N>(c, out);
    case GX_S16: return FloatColumn<GX_S16, N>(c, out);
    default: return FloatColumn<GX_F32, N>(c, out);
    }
}

bool DecodeRawColumns(const uint8_t* ptr, uint16_t count16, const FastPlan& plan, uint32_t& consumed) {
    const uint32_t count = count16;
    if (count == 0) return false;
    Column cols[26];
    uint32_t stride = 0;
    int pos = -1, nrm = -1, clr = -1, texAt[8] = {-1, -1, -1, -1, -1, -1, -1, -1};
    for (uint32_t k = 0; k < plan.n; ++k) {
        const FastAttr& fa = plan.a[k];
        if (fa.kind == kFastPnMtx || fa.kind == kFastTexMtx || (fa.desc != GX_DIRECT && fa.limit < fa.directBytes)) return false;
        const uint32_t frac = 127u - (FloatBits(fa.scale) >> 23);
        cols[k] = {ptr + stride, 0, count, &fa, frac};
        stride += fa.desc == GX_DIRECT ? fa.directBytes : fa.desc == GX_INDEX8 ? 1u : 2u;
        if (fa.kind == kFastPos) pos = static_cast<int>(k);
        else if (fa.kind == kFastNrm) nrm = static_cast<int>(k);
        else if (fa.kind == kFastClr) { if (clr >= 0) return false; clr = static_cast<int>(k); }
        else texAt[(fa.attr - GX_VA_TEX0) & 7u] = static_cast<int>(k);
    }
    if (pos < 0) return false;
    for (uint32_t k = 0; k < plan.n; ++k) cols[k].stride = stride;

    uint8_t texKind[8], texSrc[8];
    float texMat[8 * 12];
    float color[4], tex[16], normal[3];
    uint32_t coords = 0;
    auto* out = static_cast<RawDirectVertex*>(WiiUSinkRawColumnsBegin(count, texKind, texSrc, texMat, color, tex, normal, &coords));
    if (!out) return false;
    const auto fail = [&] { WiiUSinkRawDirectEnd(0, color, tex, false); return false; };
    const auto source = [&](int k, uint32_t v) {  // where vertex v reads attribute k (indices already checked)
        const FastAttr& fa = plan.a[k];
        const uint8_t* p = cols[k].stream + v * stride;
        return fa.desc == GX_DIRECT ? p : fa.host + (fa.desc == GX_INDEX8 ? uint32_t(*p) : uint32_t(ReadBE16(p))) * fa.stride;
    };
    const auto inRange = [&](int k, uint32_t v) {
        const FastAttr& fa = plan.a[k];
        return fa.desc == GX_DIRECT || static_cast<uint32_t>(source(k, v) - fa.host) <= fa.limit - fa.directBytes;
    };

    const FastAttr& pa = plan.a[pos];
    if (!(pa.comps > 2 ? FloatColumnOf<3>(pa.type, cols[pos], out->position) : FloatColumnOf<2>(pa.type, cols[pos], out->position))) return fail();

    if (clr >= 0) {
        static uint32_t unit[256];  // bits of i / 255
        if (unit[255] == 0) for (uint32_t i = 0; i < 256u; ++i) unit[i] = FloatBits(static_cast<float>(i) / 255.0f);
        const FastAttr& fa = plan.a[clr];
        const auto type = static_cast<GXCompType>(fa.type);
        const auto cnt = static_cast<GXCompCnt>(fa.cnt);
        const uint32_t one = 0x3F800000u;
        const bool rgb = fa.cnt == GX_CLR_RGB;
        bool ok;
        if (type == GX_RGBA8 && !rgb)
            ok = WalkColumn(cols[clr], [out, one](uint32_t v, const uint8_t* s) __attribute__((always_inline)) {
                float* o = &out[v].position[3];
                StoreBits(o, one);
                StoreBits(o + 1, unit[s[0]]); StoreBits(o + 2, unit[s[1]]); StoreBits(o + 3, unit[s[2]]); StoreBits(o + 4, unit[s[3]]);
            });
        else
            ok = WalkColumn(cols[clr], [out, one, rgb, type, cnt](uint32_t v, const uint8_t* s) {
                GXColor c{};
                DecodeColorBytes(s, type, cnt, c);
                float* o = &out[v].position[3];
                StoreBits(o, one);
                StoreBits(o + 1, unit[c.r]); StoreBits(o + 2, unit[c.g]); StoreBits(o + 3, unit[c.b]); StoreBits(o + 4, rgb ? one : unit[c.a]);
            });
        if (!ok) return fail();
        for (int i = 0; i < 4; ++i) color[i] = out[count - 1].color[i];
    } else {
        const uint32_t one = 0x3F800000u, r = FloatBits(color[0]), g = FloatBits(color[1]), b = FloatBits(color[2]), a = FloatBits(color[3]);
        for (uint32_t v = 0; v < count; ++v) {
            float* o = &out[v].position[3];
            StoreBits(o, one); StoreBits(o + 1, r); StoreBits(o + 2, g); StoreBits(o + 3, b); StoreBits(o + 4, a);
        }
    }

    for (uint32_t c = 0; c < coords; ++c) {
        const uint8_t kind = texKind[c];
        float* o = out->texCoords[c];
        if (kind == 2) {
            const uint32_t from = texSrc[c] & 7u;
            if (from != c) for (uint32_t v = 0; v < count; ++v) {
                const uint8_t* s = reinterpret_cast<const uint8_t*>(out[v].texCoords[from]);
                StoreBits(out[v].texCoords[c], LoadBits(s)); StoreBits(out[v].texCoords[c] + 1, LoadBits(s + 4));
            }
            continue;
        }
        const float* C = &texMat[c * 12u];
        const auto apply = [o, C](uint32_t v, float x, float y, float z) __attribute__((always_inline)) {
            float S = C[0] * x + C[1] * y + C[2] * z + C[3];
            float T = C[4] * x + C[5] * y + C[6] * z + C[7];
            const float Q = C[8] * x + C[9] * y + C[10] * z + C[11];
            if (Q != 0.0f) { S /= Q; T /= Q; }
            o[v * 27u] = S; o[v * 27u + 1u] = T;
        };
        if (kind == 0 || kind == 1) {
            const uint32_t t = texSrc[c] & 7u;
            if (texAt[t] >= 0) {
                const FastAttr& fa = plan.a[texAt[t]];
                if (!(fa.comps > 1 ? FloatColumnOf<2>(fa.type, cols[texAt[t]], o) : FloatColumnOf<1>(fa.type, cols[texAt[t]], o))) return fail();
            } else {
                const uint32_t s = FloatBits(tex[t * 2u]), u = FloatBits(tex[t * 2u + 1u]);
                for (uint32_t v = 0; v < count; ++v) { StoreBits(o + v * 27u, s); StoreBits(o + v * 27u + 1u, u); }
            }
            if (kind == 1) for (uint32_t v = 0; v < count; ++v) apply(v, o[v * 27u], o[v * 27u + 1u], 1.0f);
        } else if (kind == 4) {
            const bool flat = texSrc[c] != 0;
            for (uint32_t v = 0; v < count; ++v) apply(v, out[v].position[0], out[v].position[1], flat ? 1.0f : out[v].position[2]);
        } else {
            const bool flat = texSrc[c] != 0;
            if (nrm >= 0) {
                const FastAttr& fa = plan.a[nrm];
                Column col = cols[nrm];
                if (fa.desc != GX_DIRECT) col.frac = 0;  // indexed integer normals stay unscaled
                if (!FloatColumnOf<3>(fa.type, col, out->normal)) return fail();
                for (uint32_t v = 0; v < count; ++v) {
                    float* n = out[v].normal;
                    apply(v, n[0], n[1], flat ? 1.0f : n[2]);
                    StoreBits(n, 0); StoreBits(n + 1, 0); StoreBits(n + 2, 0);
                }
            } else {
                for (uint32_t v = 0; v < count; ++v) apply(v, normal[0], normal[1], flat ? 1.0f : normal[2]);
            }
        }
    }

    // Leave the last vertex's coordinates and normal as the current GX state.
    for (uint32_t t = 0; t < 8u; ++t) {
        if (texAt[t] < 0) continue;
        const FastAttr& fa = plan.a[texAt[t]];
        if (!inRange(texAt[t], count - 1u)) return fail();
        const uint8_t* s = source(texAt[t], count - 1u);
        tex[t * 2u] = FastComp(s, fa.type, fa.scale);
        tex[t * 2u + 1u] = fa.comps > 1 ? FastComp(s + fa.compSize, fa.type, fa.scale) : 0.0f;
    }
    if (nrm >= 0 && !inRange(nrm, count - 1u)) return fail();
    WiiUSinkRawDirectEnd(count, color, tex, true);
    if (nrm >= 0) {
        const FastAttr& fa = plan.a[nrm];
        const uint8_t* s = source(nrm, count - 1u);
        const float scale = fa.desc != GX_DIRECT ? 1.0f : fa.scale;
        GXNormal3f32(FastComp(s, fa.type, scale), FastComp(s + fa.compSize, fa.type, scale), FastComp(s + 2u * fa.compSize, fa.type, scale));
    }
    consumed = stride * count;
    return true;
}

// columns_check.flag: decode every raw draw both ways and count vertices that differ.
extern "C" const float* WiiUSinkRawVertices(uint32_t* count);
extern "C" void WiiUSinkRawReset();
bool DecodeRawChecked(const uint8_t* ptr, uint16_t count, const FastPlan& plan, uint32_t& consumed) {
    static std::vector<float> fast;
    static uint32_t draws, fell, bad, verts, lastLog, logged;
    static std::unordered_map<uint64_t, uint32_t> layouts;
    uint32_t coords = 0, n = 0, used = 0;
    {
        uint8_t k[8], s[8]; float m[96], c[4], t[16], nn[3];
        if (WiiUSinkRawColumnsBegin(count, k, s, m, c, t, nn, &coords)) WiiUSinkRawDirectEnd(0, c, t, false);
    }
    const bool ok = DecodeRawColumns(ptr, count, plan, used);
    if (ok) { const float* v = WiiUSinkRawVertices(&n); fast.assign(v, v + size_t(n) * 27u); WiiUSinkRawReset(); }
    const bool old = DecodeRawDirect(ptr, count, plan, consumed);
    ++draws; verts += count;
    if (!ok) ++fell;
    uint64_t sig = 0;
    for (uint32_t k = 0; k < plan.n; ++k) sig = sig * 64u + plan.a[k].kind * 0u + plan.a[k].desc * 8u + (plan.a[k].type & 7u);
    layouts[sig * 16u + plan.n] += count;
    if (ok && old) {
        const float* v = WiiUSinkRawVertices(&n);
        bool differs = used != consumed;
        for (uint32_t i = 0; i < n && !differs; ++i) {
            differs = std::memcmp(v + i * 27u, fast.data() + i * 27u, (11u + coords * 2u) * 4u) != 0;
            if (differs && logged < 12u) {
                ++logged;
                const float *a = v + i * 27u, *b = fast.data() + i * 27u;
                uint32_t j = 0; while (j < 27u && std::memcmp(a + j, b + j, 4) == 0) ++j;
                WiiUNativeLog("columns: vertex %u/%u value %u: old %08X new %08X", i, n, j, FloatBits(a[j]), FloatBits(b[j]));
            }
        }
        if (differs) ++bad;
    } else if (ok != old) ++bad;
    if (g_wiiuDiagDl && g_wiiuDiagDl[4] >= lastLog + 300u) {
        lastLog = g_wiiuDiagDl[4];
        WiiUNativeLog("columns: check: draws %u (%u verts), fell back %u, DIFFERENT %u", draws, verts, fell, bad);
        for (const auto& [l, c] : layouts) if (c > 60000u) WiiUNativeLog("columns: layout %08X%08X: %u verts/frame", uint32_t(l >> 32), uint32_t(l), c / 300u);
        layouts.clear();
        draws = fell = verts = 0;
    }
    return old;
}

// Vertex cache support: a draw is cacheable when every vertex is shaped only by its own data,
// the per-vertex GX state the sink hashes, and the current position matrix.
bool PlanCacheable(const FastPlan& plan) {
    for (uint32_t k = 0; k < plan.n; ++k)
        if (plan.a[k].kind == kFastPnMtx || plan.a[k].kind == kFastTexMtx) return false;
    return plan.n != 0;
}

inline void DlHashMix(uint64_t& h, uint32_t v) { h = (h ^ v) * 0x100000001B3ull; }
inline void DlHashBytes(uint64_t& h, const uint8_t* p, uint32_t n) {
    uint32_t i = 0;
    for (; i + 4u <= n; i += 4u) DlHashMix(h, ReadBE32(p + i));
    for (; i < n; ++i) DlHashMix(h, 0x100u | p[i]);
}

// Hashes the layout and every byte a draw's vertices read (stream and indexed arrays); `used`
// receives the stream bytes. Returns 0 when an index runs outside its array.
uint64_t HashFastVertices(const uint8_t* ptr, uint16_t count, const FastPlan& plan, uint32_t& used) {
    uint64_t h = 0xCBF29CE484222325ull;
    for (uint32_t k = 0; k < plan.n; ++k) {
        const FastAttr& fa = plan.a[k];
        DlHashMix(h, (uint32_t(fa.kind) << 24) | (uint32_t(fa.attr) << 16) | (uint32_t(fa.desc) << 12) |
                         (uint32_t(fa.type) << 8) | (uint32_t(fa.cnt) << 4) | fa.comps);
        uint32_t scaleBits; std::memcpy(&scaleBits, &fa.scale, 4); DlHashMix(h, scaleBits);
    }
    DlHashMix(h, count);
    uint32_t offset = 0;
    for (uint16_t v = 0; v < count; ++v) {
        for (uint32_t k = 0; k < plan.n; ++k) {
            const FastAttr& fa = plan.a[k];
            if (fa.desc == GX_DIRECT) {
                DlHashBytes(h, ptr + offset, fa.directBytes);
                offset += fa.directBytes;
                continue;
            }
            uint32_t index;
            if (fa.desc == GX_INDEX8) { index = ptr[offset]; offset += 1; if (fa.kind == kFastPos && index == 0xFFu) { DlHashMix(h, 0xFFFFFFFFu); continue; } }
            else { index = ReadBE16(ptr + offset); offset += 2; if (fa.kind == kFastPos && index == 0xFFFFu) { DlHashMix(h, 0xFFFFFFFFu); continue; } }
            const uint32_t at = index * fa.stride;
            if (at + fa.directBytes > fa.limit) return 0;
            DlHashBytes(h, fa.host + at, fa.directBytes);
        }
    }
    used = offset;
    return h | 1u;
}
} // namespace

// Memo of HashFastVertices per draw: the digest of a draw whose bytes sit in guest RAM granules
// nobody wrote since (DC flush/store, DMA, DVD: gx_guest_write.h) is unchanged, so it is reused
// instead of re-reading every vertex. Re-digested anyway every ~2 s as a safety net;
// memo_check.flag re-digests on every hit and counts stale entries.
extern "C" uint32_t g_wiiuMemoStats[4] = {};  // hits, digests, stale (memo_check), entries
namespace {
struct VtxMemo {
    uint64_t hash = 0;
    uint64_t gen = 0;
    uint32_t used = 0;
    uint32_t frame = 0;
    uint32_t nRanges = 0;
    uint32_t lo[27];
    uint32_t len[27];
};
std::unordered_map<uint64_t, VtxMemo> s_vtxMemo;

uintptr_t Mem1HostBase() {
    static uintptr_t base = [] {
        try {
            const auto b = reinterpret_cast<uintptr_t>(Memory::GetPointer(0x80000000u, 1));
            const auto m = reinterpret_cast<uintptr_t>(Memory::GetPointer(0x80000000u + 0x00F00000u, 1));
            return m == b + 0x00F00000u ? b : uintptr_t(0);
        } catch (...) { return uintptr_t(0); }
    }();
    return base;
}
inline bool HostToMem1(const uint8_t* p, uint32_t& guest) {
    const uintptr_t b = Mem1HostBase(), q = reinterpret_cast<uintptr_t>(p);
    if (b == 0 || q < b || q >= b + Memory::kMem1Size) return false;
    guest = static_cast<uint32_t>(q - b);
    return true;
}
inline uint64_t MemoGeneration(const VtxMemo& m) {
    uint64_t g = 0;
    for (uint32_t i = 0; i < m.nRanges; ++i) {
        const uint64_t r = GxGuestWrite::GenerationForRange(m.lo[i], m.len[i]);
        if (r == GxGuestWrite::kUntracked) return GxGuestWrite::kUntracked;
        g += r;
    }
    return g;
}

// HashFastVertices plus the guest ranges it read.
uint64_t DigestFastVertices(const uint8_t* ptr, uint16_t count, const FastPlan& plan, uint32_t& used, VtxMemo& m) {
    const uint64_t h = HashFastVertices(ptr, count, plan, used);
    if (h == 0) return 0;
    m.nRanges = 0;
    uint32_t guest = 0;
    if (!HostToMem1(ptr, guest)) return h;
    m.lo[m.nRanges] = guest; m.len[m.nRanges] = used ? used : 1u; ++m.nRanges;
    // Index range of each indexed attribute.
    uint32_t minIdx[26], maxIdx[26];
    for (uint32_t k = 0; k < plan.n; ++k) { minIdx[k] = 0xFFFFFFFFu; maxIdx[k] = 0; }
    uint32_t offset = 0;
    for (uint16_t v = 0; v < count; ++v) {
        for (uint32_t k = 0; k < plan.n; ++k) {
            const FastAttr& fa = plan.a[k];
            if (fa.desc == GX_DIRECT) { offset += fa.directBytes; continue; }
            uint32_t index;
            if (fa.desc == GX_INDEX8) { index = ptr[offset]; offset += 1; if (index == 0xFFu && fa.kind == kFastPos) continue; }
            else { index = ReadBE16(ptr + offset); offset += 2; if (index == 0xFFFFu && fa.kind == kFastPos) continue; }
            if (index < minIdx[k]) minIdx[k] = index;
            if (index > maxIdx[k]) maxIdx[k] = index;
        }
    }
    for (uint32_t k = 0; k < plan.n; ++k) {
        const FastAttr& fa = plan.a[k];
        if (fa.desc == GX_DIRECT || minIdx[k] > maxIdx[k]) continue;
        uint32_t base = 0;
        if (!HostToMem1(fa.host + minIdx[k] * fa.stride, base)) { m.nRanges = 0; return h; }
        m.lo[m.nRanges] = base;
        m.len[m.nRanges] = (maxIdx[k] - minIdx[k]) * fa.stride + fa.directBytes;
        ++m.nRanges;
    }
    return h;
}

uint64_t MemoHashFastVertices(const uint8_t* ptr, uint16_t count, const FastPlan& plan, uint32_t& used) {
    static const bool off = WiiUDebugFlag && WiiUDebugFlag("no_vertex_memo");
    static const bool check = WiiUDebugFlag && WiiUDebugFlag("memo_check");
    if (off) return HashFastVertices(ptr, count, plan, used);
    uint64_t key = 0xCBF29CE484222325ull;
    DlHashMix(key, static_cast<uint32_t>(reinterpret_cast<uintptr_t>(ptr)));
    DlHashMix(key, count);
    for (uint32_t k = 0; k < plan.n; ++k) {
        const FastAttr& fa = plan.a[k];
        DlHashMix(key, (uint32_t(fa.kind) << 24) | (uint32_t(fa.attr) << 16) | (uint32_t(fa.desc) << 12) |
                           (uint32_t(fa.type) << 8) | (uint32_t(fa.cnt) << 4) | fa.comps);
        uint32_t scaleBits; std::memcpy(&scaleBits, &fa.scale, 4); DlHashMix(key, scaleBits);
        DlHashMix(key, static_cast<uint32_t>(reinterpret_cast<uintptr_t>(fa.host)));
        DlHashMix(key, fa.stride);
        DlHashMix(key, fa.limit);
    }
    const uint32_t frame = g_wiiuDiagDl ? g_wiiuDiagDl[4] : 0u;
    auto it = s_vtxMemo.find(key);
    if (it != s_vtxMemo.end()) {
        VtxMemo& m = it->second;
        if (m.nRanges != 0 && frame - m.frame < 120u + static_cast<uint32_t>(key & 31u)) {
            const uint64_t gen = MemoGeneration(m);
            if (gen != GxGuestWrite::kUntracked && gen == m.gen) {
                ++g_wiiuMemoStats[0];
                used = m.used;
                if (check) {
                    uint32_t u2 = 0;
                    const uint64_t real = HashFastVertices(ptr, count, plan, u2);
                    if (real != m.hash) {
                        static uint32_t logged = 0;
                        if (logged++ < 24) WiiUNativeLog("memo: stale digest list %p count %u ranges %u first %08X+%X",
                                                         static_cast<const void*>(ptr), count, m.nRanges, m.lo[0], m.len[0]);
                        ++g_wiiuMemoStats[2];
                        m.hash = real;
                    }
                }
                return m.hash;
            }
        }
    }
    if (s_vtxMemo.size() > 30000u) s_vtxMemo.clear();
    ++g_wiiuMemoStats[1];
    VtxMemo fresh;
    const uint64_t h = DigestFastVertices(ptr, count, plan, used, fresh);
    if (h == 0) return 0;
    fresh.hash = h;
    fresh.used = used;
    fresh.frame = frame;
    fresh.gen = fresh.nRanges ? MemoGeneration(fresh) : 0;
    if (fresh.nRanges != 0 && fresh.gen != GxGuestWrite::kUntracked) {
        s_vtxMemo[key] = fresh;
        g_wiiuMemoStats[3] = static_cast<uint32_t>(s_vtxMemo.size());
    }
    return h;
}
} // namespace
extern "C" uint64_t WiiUSinkVertexStateHash();
extern "C" bool WiiUSinkTryCachedDraw(uint64_t key, GXPrimitive primitive, uint16_t vertexCount);
extern "C" void WiiUSinkCancelCache();
extern "C" bool WiiUSinkBeginRaw();
#endif

static void ApplyAuroraVtxStateForDlBegin(GXVtxFmt fmt) {
    // Only this publish site latches the format into the HLE state; the FIFO and
    // immediate-mode sites have already done it by the time they publish.
    g_hleGxState.currentVtxFmt = fmt;

    PublishAuroraVtxState(fmt, AuroraVtxPublishOptions{/*includeNbt=*/false,
                                                       /*fmtLoopFirst=*/0,
                                                       /*fmtLoopLast=*/25});
}


struct HleGxVertexStateSnapshot {
    GXAttrType vtxDesc[26];
    VtxAttrFmt vtxAttrFmt[8][26];
    HleGxState::VtxArray vtxArray[26];
    GXVtxFmt currentVtxFmt;
    uint64_t vtxLayoutHash;
    bool vtxLayoutHashDirty;
    // Bit per vtxAttrFmt row carried in this snapshot.
    uint32_t vtxAttrFmtRows;
    bool hasVtxDesc;
    bool hasVtxArray;
    bool hasCurrentVtxFmt;
};

constexpr uint32_t kAllVtxAttrFmtRows = 0xFFu;

static HleGxVertexStateSnapshot CaptureGxVertexState() {
    HleGxVertexStateSnapshot snapshot;
    std::memcpy(snapshot.vtxDesc, g_hleGxState.vtxDesc, sizeof(snapshot.vtxDesc));
    std::memcpy(snapshot.vtxAttrFmt, g_hleGxState.vtxAttrFmt, sizeof(snapshot.vtxAttrFmt));
    std::memcpy(snapshot.vtxArray, g_hleGxState.vtxArray, sizeof(snapshot.vtxArray));
    snapshot.currentVtxFmt = g_hleGxState.currentVtxFmt;
    snapshot.vtxLayoutHash = g_hleGxState.vtxLayoutHash;
    snapshot.vtxLayoutHashDirty = g_hleGxState.vtxLayoutHashDirty;
    snapshot.vtxAttrFmtRows = kAllVtxAttrFmtRows;
    snapshot.hasVtxDesc = true;
    snapshot.hasVtxArray = true;
    snapshot.hasCurrentVtxFmt = true;
    return snapshot;
}

static void RestoreGxVertexState(const HleGxVertexStateSnapshot& snapshot) {
    if (snapshot.hasVtxDesc) {
        std::memcpy(g_hleGxState.vtxDesc, snapshot.vtxDesc, sizeof(snapshot.vtxDesc));
    }
    if (snapshot.vtxAttrFmtRows == kAllVtxAttrFmtRows) {
        std::memcpy(g_hleGxState.vtxAttrFmt, snapshot.vtxAttrFmt, sizeof(snapshot.vtxAttrFmt));
    } else {
        for (uint32_t fmt = 0; fmt < 8; ++fmt) {
            if ((snapshot.vtxAttrFmtRows & (1u << fmt)) == 0) {
                continue;
            }
            std::memcpy(g_hleGxState.vtxAttrFmt[fmt], snapshot.vtxAttrFmt[fmt],
                        sizeof(snapshot.vtxAttrFmt[fmt]));
        }
    }
    if (snapshot.hasVtxArray) {
        std::memcpy(g_hleGxState.vtxArray, snapshot.vtxArray, sizeof(snapshot.vtxArray));
    }
    if (snapshot.hasCurrentVtxFmt) {
        g_hleGxState.currentVtxFmt = snapshot.currentVtxFmt;
    }
    g_hleGxState.vtxLayoutHash = snapshot.vtxLayoutHash;
    g_hleGxState.vtxLayoutHashDirty = snapshot.vtxLayoutHashDirty;
    // The wholesale desc/attr-fmt overwrite above bypasses the per-field change
    // checks that normally bump this, so mirrors must be told to resync.
    ++g_hleGxState.vtxStateGeneration;
}

struct ScanAttrStep {
    GXAttr attr = GX_VA_NULL;
    uint32_t offset = 0;
    uint32_t size = 0;
    bool indexed = false;
    bool index16 = false;
};

struct ScanLayoutCacheEntry {
    // Only the indexed steps are consumed (ScanDLVerticesMaxIndices); the scan
    // has no use for the direct ones beyond their contribution to vertexSize.
    std::array<ScanAttrStep, 26> indexedSteps{};
    uint32_t indexedStepCount = 0;
    uint32_t vertexSize = 0;
    uint32_t version = 0;
    uint32_t generation = 0;
    bool valid = false;
};


struct DlCpWrite {
    uint8_t reg = 0;
    uint32_t value = 0;
};


static HleGxVertexStateSnapshot CaptureGxVertexStateForCpWrites(const std::vector<DlCpWrite>& writes) {
    HleGxVertexStateSnapshot snapshot;
    snapshot.vtxAttrFmtRows = 0;
    snapshot.hasVtxDesc = false;
    snapshot.hasVtxArray = false;
    snapshot.hasCurrentVtxFmt = false;
    for (const auto& write : writes) {
        const uint8_t reg = write.reg;
        if (reg == 0x50 || reg == 0x60) {
            snapshot.hasVtxDesc = true;
        } else if (reg >= 0x70 && reg <= 0x77) {
            snapshot.vtxAttrFmtRows |= 1u << (reg - 0x70);
        } else if (reg >= 0x80 && reg <= 0x87) {
            snapshot.vtxAttrFmtRows |= 1u << (reg - 0x80);
        } else if (reg >= 0x90 && reg <= 0x97) {
            snapshot.vtxAttrFmtRows |= 1u << (reg - 0x90);
        } else if (reg >= 0xA0 && reg <= 0xBF) {
            snapshot.hasVtxArray = true;
        }
    }
    if (snapshot.hasVtxDesc) {
        std::memcpy(snapshot.vtxDesc, g_hleGxState.vtxDesc, sizeof(snapshot.vtxDesc));
    }
    for (uint32_t fmt = 0; fmt < 8; ++fmt) {
        if ((snapshot.vtxAttrFmtRows & (1u << fmt)) == 0) {
            continue;
        }
        std::memcpy(snapshot.vtxAttrFmt[fmt], g_hleGxState.vtxAttrFmt[fmt],
                    sizeof(snapshot.vtxAttrFmt[fmt]));
    }
    if (snapshot.hasVtxArray) {
        std::memcpy(snapshot.vtxArray, g_hleGxState.vtxArray, sizeof(snapshot.vtxArray));
    }
    snapshot.vtxLayoutHash = g_hleGxState.vtxLayoutHash;
    snapshot.vtxLayoutHashDirty = g_hleGxState.vtxLayoutHashDirty;
    return snapshot;
}

struct DlScanCacheEntry {
    uint32_t listAddr = 0;
    uint32_t nbytes = 0;
    uint64_t layoutHash = 0;
    std::array<uint32_t, GX_VA_MAX_ATTR> maxIdx{};
    std::array<bool, GX_VA_MAX_ATTR> sawIdx{};
    std::array<uint32_t, GX_VA_MAX_ATTR> maxXfIdx{};
    std::array<uint32_t, GX_VA_MAX_ATTR> maxXfBytes{};
    std::array<bool, GX_VA_MAX_ATTR> sawXfIdx{};
    GXVtxFmt dlVtxFmt = GX_MAX_VTXFMT;
    bool dlVtxFmtMixed = false;
    bool dlHasNestedDl = false;
    bool dlHasArrayStateWrites = false;
    bool dlHasCpWrites = false;
    bool scanOk = false;
    // Flatten results for lists that need one. `flattenVerbatim` means the
    // flattened stream is byte-identical to the source list, so aurora can be
    // handed the guest bytes directly and no copy has to be stored.
    bool needsFlatten = false;
    bool flattenOk = false;
    bool flattenVerbatim = false;
};

struct DlScanCacheRecord {
    DlScanCacheEntry result{};
    // Answer of DisplayListMayContainDraw for these bytes
    bool mayContainDraw = false;
    uint64_t contentDigest = 0;
    uint64_t writeGeneration = kDlWriteGenerationUntracked;
    std::vector<DlCpWrite> cpWrites{};
    std::vector<uint8_t> flattened{};
};

struct DlScanCacheState {
    std::unordered_map<uint64_t, DlScanCacheRecord> entries{};
    size_t storedCommandBytes = 0;
};

static uint64_t HashScanLayoutState() {
    if (!g_hleGxState.vtxLayoutHashDirty) {
        return g_hleGxState.vtxLayoutHash;
    }
    uint64_t hash = 1469598103934665603ull;
    auto mix = [&hash](uint32_t value) {
        hash ^= static_cast<uint64_t>(value);
        hash *= 1099511628211ull;
    };
    for (int attr = 0; attr < 26; ++attr) {
        mix(static_cast<uint32_t>(g_hleGxState.vtxDesc[attr]));
    }
    for (int fmt = 0; fmt < 8; ++fmt) {
        for (int attr = 0; attr < 26; ++attr) {
            const auto& f = g_hleGxState.vtxAttrFmt[fmt][attr];
            mix(static_cast<uint32_t>(f.cnt));
            mix(static_cast<uint32_t>(f.type));
            mix(static_cast<uint32_t>(f.frac));
        }
    }
    g_hleGxState.vtxLayoutHash = hash;
    g_hleGxState.vtxLayoutHashDirty = false;
    return g_hleGxState.vtxLayoutHash;
}

static uint64_t DlScanCacheKey(uint32_t listAddr, uint32_t nbytes, uint64_t layoutHash) {
    return GxDisplayListScanCache::MakeIdentityKey(listAddr, nbytes, layoutHash);
}

static DlScanCacheState& DlScanCache() {
    static thread_local DlScanCacheState s_cache;
    return s_cache;
}

static uint64_t DlContentDigest(const uint8_t* list, uint32_t nbytes) {
#if defined(__WIIU__)
    // A 64-bit content digest is used only to validate the scan-cache entry.
    // The cache is an optimization; this deterministic hash avoids importing
    // the desktop XXH3 dependency into the native Wii U runtime.
    uint64_t hash = 14695981039346656037ull;
    for (uint32_t i = 0; i < nbytes; ++i) {
        hash ^= list[i];
        hash *= 1099511628211ull;
    }
    hash ^= hash >> 32;
    hash *= 0xd6e8feb86659fd93ull;
    hash ^= hash >> 32;
    return hash;
#else
    return static_cast<uint64_t>(XXH3_64bits(list, static_cast<size_t>(nbytes)));
#endif
}


struct DlScanCacheProbe {
    const DlScanCacheRecord* record = nullptr;
    uint64_t contentDigest = 0;
    bool digestValid = false;
    uint64_t writeGeneration = kDlWriteGenerationUntracked;
};

static DlScanCacheProbe ProbeDlScanCache(const uint8_t* list, uint32_t listAddr, uint32_t nbytes,
                                         uint64_t layoutHash) {
    DlScanCacheProbe probe{};
    probe.writeGeneration = GxGuestWrite::GenerationForRange(listAddr, nbytes);

    auto& s_cache = DlScanCache();
    const uint64_t key = DlScanCacheKey(listAddr, nbytes, layoutHash);
    const auto it = s_cache.entries.find(key);
    if (it != s_cache.entries.end()) {
        auto& record = it->second;
        const auto& entry = record.result;
        const bool identityMatches = entry.listAddr == CanonicalizeGxMainRamAddress(listAddr) &&
                                     entry.nbytes == nbytes && entry.layoutHash == layoutHash;
        if (identityMatches && probe.writeGeneration != kDlWriteGenerationUntracked &&
            record.writeGeneration == probe.writeGeneration) {
            // Nothing has flushed a write over these bytes since the digest was
            // taken, so the stored digest still describes them. Skip XXH3.
            probe.record = &record;
            probe.contentDigest = record.contentDigest;
            probe.digestValid = true;
        } else {
            probe.contentDigest = DlContentDigest(list, nbytes);
            probe.digestValid = true;
            if (identityMatches &&
                GxDisplayListScanCache::CanReuse(entry.listAddr, entry.nbytes, entry.layoutHash,
                                                 record.contentDigest, listAddr, nbytes, layoutHash,
                                                 probe.contentDigest)) {
                // False alarm: the bump did not actually change this list
                record.writeGeneration = probe.writeGeneration;
                probe.record = &record;
            }
        }
    }
    return probe;
}

static size_t DlScanCacheRecordBytes(const DlScanCacheRecord& record) {
    return record.flattened.size() + record.cpWrites.size() * sizeof(DlCpWrite);
}

static void StoreDlScanCache(uint32_t listAddr, uint32_t nbytes, uint64_t layoutHash,
                             uint64_t contentDigest, uint64_t writeGeneration,
                             bool mayContainDraw, const DlScanCacheEntry& entry,
                             std::vector<DlCpWrite>&& cpWrites, const uint8_t* flattened,
                             uint32_t flattenedBytes) {
    auto& s_cache = DlScanCache();
    const uint64_t key = DlScanCacheKey(listAddr, nbytes, layoutHash);
    auto old = s_cache.entries.find(key);
    bool replacing = old != s_cache.entries.end();
    size_t replacedBytes = replacing ? DlScanCacheRecordBytes(old->second) : 0;
    const size_t incomingBytes = static_cast<size_t>(flattenedBytes) +
                                 cpWrites.size() * sizeof(DlCpWrite);
    if ((!replacing && s_cache.entries.size() >= kDlScanCacheMaxEntries) ||
        s_cache.storedCommandBytes - replacedBytes + incomingBytes > kDlScanCacheMaxStoredBytes) {
        s_cache.entries.clear();
        s_cache.storedCommandBytes = 0;
        replacing = false;
        replacedBytes = 0;
    }
    DlScanCacheRecord record{};
    record.result = entry;
    record.mayContainDraw = mayContainDraw;
    record.result.listAddr = CanonicalizeGxMainRamAddress(listAddr);
    record.result.nbytes = nbytes;
    record.result.layoutHash = layoutHash;
    record.contentDigest = contentDigest;
    // Sampled before the digest was taken, so a write racing the digest can only
    // make the next call re-digest, never make it trust a stale entry.
    record.writeGeneration = writeGeneration;
    record.cpWrites = std::move(cpWrites);
    if (flattened != nullptr && flattenedBytes != 0) {
        record.flattened.assign(flattened, flattened + flattenedBytes);
    }
    auto [it, inserted] = s_cache.entries.insert_or_assign(key, std::move(record));
    (void)inserted;
    s_cache.storedCommandBytes += DlScanCacheRecordBytes(it->second);
    if (replacing) {
        s_cache.storedCommandBytes -= replacedBytes;
    }
}

static void BuildScanVertexLayout(GXVtxFmt vtxfmt, std::array<ScanAttrStep, 26>& indexedSteps,
                                  uint32_t& indexedStepCount, uint32_t& vertexSize) {
    indexedStepCount = 0;
    vertexSize = 0;
    for (int attr = 0; attr < 26; ++attr) {
        const auto type = g_hleGxState.vtxDesc[attr];
        if (type == GX_NONE) {
            continue;
        }
        const GXAttr gxAttr = static_cast<GXAttr>(attr);
        ScanAttrStep step{};
        step.attr = gxAttr;
        step.offset = vertexSize;
        if (IsMatrixIndexAttr(gxAttr)) {
            step.size = 1;
        } else if (type == GX_INDEX8) {
            step.size = (gxAttr == GX_VA_NRM) ? NormalIndexCount(g_hleGxState.vtxAttrFmt[vtxfmt][attr]) : 1u;
            step.indexed = true;
        } else if (type == GX_INDEX16) {
            step.size = ((gxAttr == GX_VA_NRM) ? NormalIndexCount(g_hleGxState.vtxAttrFmt[vtxfmt][attr]) : 1u) * 2u;
            step.indexed = true;
            step.index16 = true;
        } else if (type == GX_DIRECT) {
            // Matrix attributes are handled above, so this reports 0 for them.
            step.size = DirectAttrByteSize(gxAttr, g_hleGxState.vtxAttrFmt[vtxfmt][attr],
                                           /*matrixAttrIsOneByte=*/false, /*fallbackComps=*/0u);
        }
        if (step.size == 0) {
            continue;
        }
        if (step.indexed) {
            indexedSteps[indexedStepCount++] = step;
        }
        // Every step contributes to the vertex stride, indexed or not: the
        // offsets the indexed steps carry are relative to the whole vertex.
        vertexSize += step.size;
    }
}

static const ScanLayoutCacheEntry& GetScanVertexLayout(GXVtxFmt vtxfmt,
                                                       std::array<ScanLayoutCacheEntry, 8>& cache,
                                                       uint32_t version,
                                                       uint32_t generation) {
    auto& entry = cache[static_cast<uint32_t>(vtxfmt)];
    if (entry.valid && entry.version == version && entry.generation == generation) {
        return entry;
    }
    BuildScanVertexLayout(vtxfmt, entry.indexedSteps, entry.indexedStepCount, entry.vertexSize);
    entry.version = version;
    entry.generation = generation;
    entry.valid = true;
    return entry;
}

static void ScanDLVerticesMaxIndices(const uint8_t* ptr, uint16_t vtxCount,
                                     const std::array<ScanAttrStep, 26>& steps, uint32_t stepCount,
                                     uint32_t vertexSize,
                                     std::array<uint32_t, GX_VA_MAX_ATTR>& maxIdx,
                                     std::array<bool, GX_VA_MAX_ATTR>& sawIdx) {
    if (stepCount == 0) {
        return;
    }
    const uint8_t* vertex = ptr;
    for (uint16_t v = 0; v < vtxCount; ++v, vertex += vertexSize) {
        for (uint32_t i = 0; i < stepCount; ++i) {
            const auto& step = steps[i];
            const int attr = static_cast<int>(step.attr);
            const uint32_t indexSize = step.index16 ? 2u : 1u;
            const uint32_t indexCount = std::max(1u, step.size / indexSize);
            for (uint32_t indexIdx = 0; indexIdx < indexCount; ++indexIdx) {
                const uint8_t* indexPtr = vertex + step.offset + indexIdx * indexSize;
                const uint32_t index = step.index16 ? ReadBE16(indexPtr) : *indexPtr;
                if (!sawIdx[attr] || index > maxIdx[attr]) {
                    maxIdx[attr] = index;
                    sawIdx[attr] = true;
                }
            }
        }
    }
}


static void AppendBytes(std::vector<uint8_t>& out, const uint8_t* data, uint32_t count) {
    out.insert(out.end(), data, data + count);
}

template <class Visitor>
static bool WalkDisplayList(const uint8_t* data, uint32_t nbytes, Visitor& visitor, int depth) {
    if (depth > Visitor::kMaxDepth) {
        return false;
    }
    uint32_t pos = 0;
    while (pos < nbytes) {
        const uint8_t* const cmdPtr = data + pos;
        const uint8_t cmd = data[pos++];
        if (cmd == GX_NOP_CMD) {
            if (!visitor.OnNop(cmd)) return false;
            continue;
        }
        if (cmd == GX_LOAD_BP_REG_CMD) {
            if (pos + 4u > nbytes) return false;
            if (!visitor.OnBpReg(cmdPtr, ReadBE32(data + pos))) return false;
            pos += 4u;
            continue;
        }
        const uint8_t opcode = cmd & GX_OPCODE_MASK_CMD;
        if (opcode == GX_LOAD_CP_REG_CMD) {
            if (pos + 5u > nbytes) return false;
            if (!visitor.OnCpReg(cmdPtr, data[pos], ReadBE32(data + pos + 1))) return false;
            pos += 5u;
            continue;
        }
        if (opcode == GX_LOAD_XF_REG_CMD) {
            // Overflow-safe spelling of "pos + 4 <= nbytes && pos + payload <= nbytes".
            if (pos > nbytes || nbytes - pos < 4u) return false;
            const uint16_t count = ReadBE16(data + pos);
            const uint32_t payloadBytes = 4u + (static_cast<uint32_t>(count) + 1u) * 4u;
            if (payloadBytes > nbytes - pos) return false;
            if (!visitor.OnXfReg(cmdPtr, payloadBytes)) return false;
            pos += payloadBytes;
            continue;
        }
        if (opcode >= GX_LOAD_INDX_A_CMD && opcode <= GX_LOAD_INDX_D_CMD) {
            if (pos + 4u > nbytes) return false;
            if (!visitor.OnIndexedXf(cmdPtr, cmd, ReadBE32(data + pos))) return false;
            pos += 4u;
            continue;
        }
        if (opcode == GX_CMD_CALL_DL_CMD) {
            if (pos + 8u > nbytes) return false;
            const uint32_t addr = ReadBE32(data + pos);
            const uint32_t size = ReadBE32(data + pos + 4);
            pos += 8u;
            if (!visitor.OnCallDisplayList(addr, size, depth)) return false;
            continue;
        }
        if (opcode == GX_CMD_INVL_VC_CMD) {
            if (!visitor.OnInvalidateVertexCache(cmd)) return false;
            continue;
        }
        if constexpr (Visitor::kHandlesDraw) {
            if (IsDrawOpcode(opcode)) {
                const GXVtxFmt vtxfmt = static_cast<GXVtxFmt>(cmd & GX_VAT_MASK_CMD);
                // Resolved before the count bounds check: the index scan latches
                // the list's vertex format here, and for the other two this is a
                // pure function of the current layout.
                const uint32_t vertexSize = visitor.DrawVertexSize(vtxfmt);
                if (pos + 2u > nbytes) return false;
                const uint16_t vtxCount = ReadBE16(data + pos);
                pos += 2u;
                uint32_t payloadBytes = static_cast<uint32_t>(vtxCount) * vertexSize;
                if (pos + payloadBytes > nbytes) return false;
                if (!visitor.OnDraw(cmdPtr, opcode, vtxfmt, vtxCount, data + pos, payloadBytes)) {
                    return false;
                }
                pos += payloadBytes;
                continue;
            }
        }
        if (!visitor.OnUnknownCommand(cmd)) return false;
    }
    return true;
}

// Does this list carry anything that can produce geometry? Anything the walker
// cannot model counts as "yes", which is why every hook that would have to look
// at a payload just fails the walk instead.
struct DlMayContainDrawVisitor {
    static constexpr int kMaxDepth = 8;
    static constexpr bool kHandlesDraw = false;

    bool OnNop(uint8_t) { return true; }
    bool OnBpReg(const uint8_t*, uint32_t) { return true; }
    // An array base/stride write means the list is setting up indexed geometry.
    bool OnCpReg(const uint8_t*, uint8_t reg, uint32_t) { return !(reg >= 0xA0 && reg <= 0xBF); }
    bool OnXfReg(const uint8_t*, uint32_t) { return true; }
    bool OnIndexedXf(const uint8_t*, uint8_t, uint32_t) { return true; }
    bool OnInvalidateVertexCache(uint8_t) { return true; }
    // Draw opcodes reach this too (kHandlesDraw is false): a draw opcode, or a
    // command byte this walker does not model, both mean "assume it draws".
    bool OnUnknownCommand(uint8_t) { return false; }
    bool OnCallDisplayList(uint32_t addr, uint32_t size, int depth) {
        if (addr == 0 || size == 0) return true;
        const uint8_t* nested = static_cast<const uint8_t*>(GuestToHostPtr(addr, size));
        if (!nested) return false;
        DlMayContainDrawVisitor child;
        return WalkDisplayList(nested, size, child, depth + 1);
    }
};

static bool DisplayListMayContainDraw(const uint8_t* data, uint32_t nbytes) {
    DlMayContainDrawVisitor visitor;
    return !WalkDisplayList(data, nbytes, visitor, 0);
}

// Interpreter fallback
struct DlInterpretVisitor {
    static constexpr int kMaxDepth = 8;
    static constexpr bool kHandlesDraw = true;

    bool OnNop(uint8_t) { return true; }
    bool OnInvalidateVertexCache(uint8_t) { return true; }
    bool OnUnknownCommand(uint8_t) { return true; }
    bool OnCpReg(const uint8_t*, uint8_t reg, uint32_t value) { ApplyCpRegWrite(reg, value); return true; }
    bool OnBpReg(const uint8_t*, uint32_t bpWord) {
#if defined(__WIIU__)
        WiiUApplyGXBPRegister(static_cast<uint8_t>(bpWord >> 24), bpWord & 0x00FFFFFFu);
        // Draw-done / token interrupts inside a display list fire exactly as from the FIFO; the
        // engine's XFB swap waits for them (NO100F hung on the memory card screen without this).
        RaisePeInterruptForBp(bpWord);
#else
        GXApplyBPReg(static_cast<uint8_t>(bpWord >> 24), bpWord & 0x00FFFFFFu);
#endif
        return true;
    }
    bool OnXfReg(const uint8_t* cmdPtr, uint32_t payloadBytes) {
#if defined(__WIIU__)
        const uint32_t words = static_cast<uint32_t>(ReadBE16(cmdPtr + 1)) + 1u;
        const uint32_t address = ReadBE16(cmdPtr + 3);
        if (5u + words * 4u <= 1u + payloadBytes) {
            WiiUApplyGXTransformXF(address, cmdPtr + 5, words);
        }
#else
        GXCallDisplayList(cmdPtr, 1u + payloadBytes);
#endif
        GXMarkFrameWork();
        return true;
    }
    bool OnIndexedXf(const uint8_t* cmdPtr, uint8_t cmd, uint32_t value) {
        ApplyIndexedXfArrayForPacket(cmd, value);
#if !defined(__WIIU__)
        GXCallDisplayList(cmdPtr, 5);
#else
        (void)cmdPtr;
#endif
        GXMarkFrameWork();
        return true;
    }
    bool OnCallDisplayList(uint32_t addr, uint32_t size, int depth) {
        if (addr == 0 || size == 0) return true;
        const uint8_t* nested = static_cast<const uint8_t*>(GuestToHostPtr(addr, size));
        if (!nested) return true;
        DlInterpretVisitor child;
        WalkDisplayList(nested, size, child, depth + 1);
        return true;
    }
    uint32_t DrawVertexSize(GXVtxFmt vtxfmt) { return CalcDLVertexSize(vtxfmt); }
    bool OnDraw(const uint8_t*, uint8_t opcode, GXVtxFmt vtxfmt, uint16_t vtxCount,
                const uint8_t* vertices, uint32_t& payloadBytes) {
        EnsureAuroraFrameActive();
#if defined(__WIIU__)
        const long long fCap = OSGetTime();
#endif
        const HleGxVertexStateSnapshot drawGuestState = CaptureGxVertexState();
#if defined(__WIIU__)
        g_wiiuProfFine[0] += static_cast<uint64_t>(OSGetTime() - fCap);
        ++g_wiiuProfFine[7];
#endif
#if defined(__WIIU__)
        if (g_wiiuDumpDraw >= 100000u && g_wiiuDumpDraw - 100000u == vtxCount) g_wiiuDumpDraw = g_wiiuFrameDrawIndex;  // by count
        if (g_wiiuDumpDraw == g_wiiuFrameDrawIndex && WiiUNativeLog) {  // raw bytes of the draw dump_draw.txt names
            const uint32_t vsz = vtxCount ? payloadBytes / vtxCount : 0u;
            const auto* mem0 = static_cast<const uint8_t*>(GuestToHostPtr(0x80000000u));
            WiiUNativeLog("dumpraw #%u fmt=%u n=%u bytes=%u vsz=%u guest=%08X", g_wiiuFrameDrawIndex, unsigned(vtxfmt), vtxCount, payloadBytes, vsz,
                          unsigned(0x80000000u + uint32_t(vertices - mem0)));
            for (int a = 0; a < 21; ++a) {
                if (drawGuestState.vtxDesc[a] == 0) continue;
                const auto& f = drawGuestState.vtxAttrFmt[vtxfmt][a];
                const auto& arr = drawGuestState.vtxArray[a];
                WiiUNativeLog("dumpraw attr %d desc=%u cnt=%u type=%u frac=%u base=%08X stride=%u", a, unsigned(drawGuestState.vtxDesc[a]),
                              unsigned(f.cnt), unsigned(f.type), unsigned(f.frac), arr.base, arr.stride);
            }
            const uint32_t first = vtxCount > 8u ? vtxCount - 8u : 0u;
            for (uint32_t i = 0; i < 4u && i < vtxCount; ++i) {
                char hex[64 * 2 + 1]{};
                for (uint32_t b = 0; b < vsz && b < 64u; ++b) std::snprintf(hex + b * 2, 3, "%02x", vertices[i * vsz + b]);
                WiiUNativeLog("dumpraw v%u %s", i, hex);
            }
            for (uint32_t i = first; i < vtxCount; ++i) {
                char hex[64 * 2 + 1]{};
                for (uint32_t b = 0; b < vsz && b < 64u; ++b) std::snprintf(hex + b * 2, 3, "%02x", vertices[i * vsz + b]);
                WiiUNativeLog("dumpraw v%u %s", i, hex);
            }
            char hex[32 * 2 + 1]{};
            for (uint32_t b = 0; b < 32u; ++b) std::snprintf(hex + b * 2, 3, "%02x", vertices[payloadBytes + b]);
            WiiUNativeLog("dumpraw after %s", hex);
        }
#endif
#if !defined(__WIIU__)
        ApplyAuroraVtxStateForDlBegin(vtxfmt);
#endif
#if defined(__WIIU__)
        const long long dlStart = OSGetTime();
        g_wiiuInDlDraw = 1;
        {
            static const bool noCache = WiiUDebugFlag && WiiUDebugFlag("no_vertex_cache");
            FastPlan cachePlan;
            const long long fPlan = OSGetTime();
            const bool planned = !noCache && BuildFastPlan(vtxfmt, drawGuestState.vtxDesc, cachePlan);
            const bool cacheable = planned && PlanCacheable(cachePlan);
            g_wiiuProfFine[1] += static_cast<uint64_t>(OSGetTime() - fPlan);
            if (!planned) g_wiiuProfX[3] += vtxCount;
            else if (!cacheable) g_wiiuProfX[4] += vtxCount;
            // Display lists whose vertex data changes every frame (CPU-animated meshes) missed the
            // cache several frames running: skip hashing them for a second (the hash cost the
            // console ~12 ms a frame and never hit).
            static std::unordered_map<const uint8_t*, uint32_t> s_hashSkipUntil;
            struct Seen { uint64_t state, data; uint64_t parts[4]; uint32_t frame; uint32_t misses; uint32_t streak; uint32_t strikes; };
            static std::unordered_map<const uint8_t*, Seen> s_seen;
            const uint32_t dlFrame = g_wiiuDiagDl ? g_wiiuDiagDl[4] : 0u;
            bool skipHash = false;
            if (cacheable && !s_hashSkipUntil.empty()) {
                auto sk = s_hashSkipUntil.find(vertices);
                if (sk != s_hashSkipUntil.end()) {
                    if (dlFrame < sk->second) skipHash = true;
                    else s_hashSkipUntil.erase(sk);
                }
            }
            {   // hashskip diagnostics: once every 300 frames
                static uint32_t lastLog = 0, skipped = 0, armed = 0;
                if (skipHash) skipped += vtxCount;
                (void)armed;
                if (WiiUNativeLog && dlFrame >= lastLog + 300u) {
                    lastLog = dlFrame;
                    WiiUNativeLog("hashskip: frame %u entries %u skipped verts (last 300 frames) %u",
                                  dlFrame, static_cast<unsigned>(s_hashSkipUntil.size()), skipped);
                    skipped = 0;
                }
            }
            if (cacheable && !skipHash) {
                const long long fState = OSGetTime();
                const uint64_t stateHash = WiiUSinkVertexStateHash();
                g_wiiuProfFine[2] += static_cast<uint64_t>(OSGetTime() - fState);
                if (stateHash == 0) g_wiiuProfX[5] += vtxCount;
                uint32_t used = 0;
                const long long hashStart = OSGetTime();
                const uint64_t dataHash = stateHash != 0 ? MemoHashFastVertices(vertices, vtxCount, cachePlan, used) : 0;
                const long long hashEnd = OSGetTime();
                g_wiiuProfX[0] += static_cast<uint64_t>(hashEnd - hashStart);
                if (stateHash != 0 && dataHash == 0) g_wiiuProfX[6] += vtxCount;
                if (dataHash != 0) {
                    const uint64_t key = (dataHash ^ (stateHash * 0x9E3779B97F4A7C15ull)) ^ (uint64_t(opcode) << 56) ^ uint64_t(vtxfmt);
                    GXMarkFrameWork();
                    const bool hit = WiiUSinkTryCachedDraw(key, OpcodeToGXPrimitive(opcode), vtxCount);
                    if (hit) g_wiiuProfX[1] += static_cast<uint64_t>(OSGetTime() - hashEnd);
                    else {
                        const long long fMiss = OSGetTime();
                        struct FineMiss { long long t; ~FineMiss() { g_wiiuProfFine[3] += static_cast<uint64_t>(OSGetTime() - t); } } fineMiss{fMiss};
                        g_wiiuProfX[2] += vtxCount;
                        // Why does this display list miss? Compare with what it hashed to last time.
                        Seen now{stateHash, dataHash, {g_wiiuStateParts[0], g_wiiuStateParts[1], g_wiiuStateParts[2], g_wiiuStateParts[3]}, g_wiiuDiagDl ? g_wiiuDiagDl[4] : 0u, 1u, 0u, 0u};
                        auto [it, fresh] = s_seen.try_emplace(vertices, now);
                        if (!fresh) {
                            if (it->second.frame != now.frame)  // compare with an earlier frame only
                                for (int k = 0; k < 4; ++k) if (it->second.parts[k] != now.parts[k]) g_wiiuProfStatePart[k] += vtxCount;
                            const bool st = it->second.state != stateHash, da = it->second.data != dataHash;
                            if (st && !da) g_wiiuProfMissState += vtxCount;
                            else if (da && !st) g_wiiuProfMissData += vtxCount;
                            else if (da && st) g_wiiuProfMissBoth += vtxCount;
                            else g_wiiuProfMissSame += vtxCount;
                            // Only new vertex data counts as "keeps changing": one display list drawn several
                            // times a frame under different state (many copies of a prop) has a stable key per
                            // use, and the sink's second-sighting rule caches each of them.
                            const bool keyChanged = da;
                            if (!keyChanged || now.frame - it->second.frame > 2u) now.misses = 0u;  // store it
                            else now.misses = it->second.misses + (it->second.frame != now.frame ? 1u : 0u);
                            // Frames in a row this list missed, whatever the cause (new data, animated
                            // texture matrices, or a draw the cache cannot store): past 4, stop hashing it
                            // for 30 frames. A cacheable static list misses at most twice before it hits.
                            now.streak = now.frame - it->second.frame <= 2u
                                ? it->second.streak + (it->second.frame != now.frame ? 1u : 0u) : 0u;
                            // A list that keeps failing the retest is left alone longer: 1, 2, 4, 8 s.
                            now.strikes = it->second.strikes;
                            if (now.streak > (now.strikes != 0u ? 2u : 4u) && s_hashSkipUntil.size() < 4096u) {
                                const uint32_t spread = (static_cast<uint32_t>(reinterpret_cast<uintptr_t>(vertices)) >> 5) & 15u;
                                s_hashSkipUntil[vertices] = now.frame + (30u << std::min(now.strikes, 3u)) + spread;
                                ++now.strikes;
                                now.streak = 0u;
                            }
                            it->second = now;
                            // A display list that keeps missing changes every frame (animated data or
                            // state): storing it again only costs time and evicts useful entries.
                            if (now.misses > 3u) WiiUSinkCancelCache();
                        }
                    }
                    if (hit) {
                        if (!s_seen.empty()) {  // a hit ends a miss streak (lists drawn hit-and-miss in one frame)
                            auto sn = s_seen.find(vertices);
                            if (sn != s_seen.end()) sn->second.streak = sn->second.strikes = 0u;
                        }
                        g_wiiuProfDl[0] += static_cast<uint64_t>(OSGetTime() - dlStart);
                        g_wiiuProfDl[1] += vtxCount;
                        g_wiiuProfDl[4] += vtxCount;
                        g_wiiuInDlDraw = 0;
                        const long long fRes = OSGetTime();
                        RestoreGxVertexState(drawGuestState);
                        g_wiiuProfFine[6] += static_cast<uint64_t>(OSGetTime() - fRes);
                        payloadBytes = used;
                        return true;
                    }
                }
            }
        }
#endif
#if defined(__WIIU__)
        static const bool slowDecodeEarly = WiiUDebugFlag && WiiUDebugFlag("slow_dl_decode");
        const long long fBegin = OSGetTime();
        {
            FastPlan rawPlan;
            g_rawDraw = !slowDecodeEarly && BuildFastPlan(vtxfmt, drawGuestState.vtxDesc, rawPlan) &&
                        PlanCacheable(rawPlan) && WiiUSinkBeginRaw();
        }
#endif
        GXBegin(OpcodeToGXPrimitive(opcode), vtxfmt, vtxCount);
        GXMarkFrameWork();
#if defined(__WIIU__)
        g_wiiuProfFine[4] += static_cast<uint64_t>(OSGetTime() - fBegin);
#endif
#if defined(__WIIU__)
        if (g_wiiuDrawLogWindow == 2 && WiiUNativeLog && vtxCount <= 64) {
            const auto& pf = g_hleGxState.vtxAttrFmt[vtxfmt][GX_VA_POS];
            const auto& pa = g_hleGxState.vtxArray[GX_VA_POS];
            char hex[3 * 40 + 1]{};
            for (uint32_t b = 0; b < 40u; ++b) std::snprintf(hex + b * 2, 3, "%02x", vertices[b]);
            uint32_t descBits = 0;
            for (int a = 0; a < 21; ++a) descBits |= (static_cast<uint32_t>(drawGuestState.vtxDesc[a]) & 3u) << (a * 2 > 30 ? 30 : a * 2);
            WiiUNativeLog("dl-draw op=%02X fmt=%u n=%u pnmtx=%u pos=%u/%u/%u/%u nrm=%u clr0=%u tex0=%u tex1=%u posArr=%08X/%u bytes=%s",
                            opcode, vtxfmt, vtxCount, drawGuestState.vtxDesc[GX_VA_PNMTXIDX],
                            drawGuestState.vtxDesc[GX_VA_POS], pf.type, pf.cnt, pf.frac, drawGuestState.vtxDesc[GX_VA_NRM],
                            drawGuestState.vtxDesc[GX_VA_CLR0], drawGuestState.vtxDesc[GX_VA_TEX0],
                            drawGuestState.vtxDesc[GX_VA_TEX1], pa.base, pa.stride, hex);
            // Positions as stored in guest memory for the first vertices (index16 position after
            // the optional matrix index byte), to tell bad data from bad use of good data.
            FastPlan dbgPlan;
            if (vtxCount <= 8 && BuildFastPlan(vtxfmt, drawGuestState.vtxDesc, dbgPlan)) {
                uint32_t off = 0;
                for (uint16_t v = 0; v < vtxCount; ++v) {
                    for (uint32_t k = 0; k < dbgPlan.n; ++k) {
                        const auto& fa = dbgPlan.a[k];
                        if (fa.kind == kFastPnMtx || fa.kind == kFastTexMtx) { off += 1; continue; }
                        if (fa.desc == GX_DIRECT) { off += fa.directBytes; continue; }
                        const uint32_t idx = fa.desc == GX_INDEX8 ? vertices[off] : ReadBE16(vertices + off);
                        off += fa.desc == GX_INDEX8 ? 1u : 2u;
                        if (fa.kind != kFastPos) continue;
                        const uint32_t at = idx * fa.stride;
                        if (at + 12u > fa.limit) continue;
                        float f[3];
                        for (int c = 0; c < 3; ++c) f[c] = FastComp(fa.host + at + c * fa.compSize, fa.type, fa.scale);
                        float g[3]{};
                        const uint32_t gat = (idx + 1u) * fa.stride;
                        if (gat + 12u <= fa.limit) for (int c = 0; c < 3; ++c) g[c] = FastComp(fa.host + gat + c * fa.compSize, fa.type, fa.scale);
                        WiiUNativeLog("dl-pos   v%u idx=%u pos=%.2f,%.2f,%.2f next=%.2f,%.2f,%.2f", v, idx, f[0], f[1], f[2], g[0], g[1], g[2]);
                    }
                }
            }
        }
#endif
        // The per-vertex decode is what advances the cursor here, exactly as
        // before the walk was shared: report what it actually consumed rather
        // than the vtxCount * stride product the walker precomputed.
        uint32_t consumed = 0;
#if defined(__WIIU__)
        const long long loopStart = OSGetTime();
#endif
#if defined(__WIIU__)
        static const bool slowDecode = WiiUDebugFlag && WiiUDebugFlag("slow_dl_decode");
        FastPlan plan;
        if (!slowDecode && BuildFastPlan(vtxfmt, drawGuestState.vtxDesc, plan)) {
            // columns_off.flag: the vertex-at-a-time decoder only.
            static const bool noColumns = WiiUDebugFlag && WiiUDebugFlag("columns_off");
            static const bool checkColumns = WiiUDebugFlag && WiiUDebugFlag("columns_check");
            if (!(g_rawDraw && (checkColumns ? DecodeRawChecked(vertices, vtxCount, plan, consumed)
                                : (!noColumns && DecodeRawColumns(vertices, vtxCount, plan, consumed)) ||
                                      DecodeRawDirect(vertices, vtxCount, plan, consumed))))
                for (uint16_t v = 0; v < vtxCount; ++v) consumed += SubmitDLVertexFast(vertices + consumed, plan);
            g_wiiuProfDlFastVerts += vtxCount;
        } else
#endif
        for (uint16_t v = 0; v < vtxCount; ++v) {
            consumed += SubmitDLVertex(vertices + consumed, vtxfmt, drawGuestState.vtxDesc);
        }
#if defined(__WIIU__)
        {
            const uint64_t loopTicks = static_cast<uint64_t>(OSGetTime() - loopStart);
            g_wiiuProfDlLoop += loopTicks;
            if (g_rawDraw) { g_wiiuProfDlRawLoop += loopTicks; g_wiiuProfDlRawVerts += vtxCount; }
        }
#endif
#if defined(__WIIU__)
        const long long fEnd = OSGetTime();
#endif
        GXEnd();
#if defined(__WIIU__)
        g_wiiuProfFine[5] += static_cast<uint64_t>(OSGetTime() - fEnd);
        g_rawDraw = false;
        g_wiiuProfDl[0] += static_cast<uint64_t>(OSGetTime() - dlStart);
        g_wiiuProfDl[1] += vtxCount;
        g_wiiuInDlDraw = 0;
        const long long fRes2 = OSGetTime();
#endif
        RestoreGxVertexState(drawGuestState);
#if defined(__WIIU__)
        g_wiiuProfFine[6] += static_cast<uint64_t>(OSGetTime() - fRes2);
#endif
        payloadBytes = consumed;
        return true;
    }
};

#if defined(__WIIU__)
// A whole immediate-mode draw packet from the gather pipe (command byte already parsed): decode
// it in one pass with the display-list vertex decoder instead of the FIFO's per-word state machine.
bool WiiUSubmitVertexPacketImpl(GXPrimitive prim, GXVtxFmt vtxfmt, uint16_t vtxCount, const uint8_t* vertices,
                            uint32_t bytes) {
    if (vertices == nullptr || vtxCount == 0) return false;
    const HleGxVertexStateSnapshot state = CaptureGxVertexState();
    const long long start = OSGetTime();
    FastPlan plan;
    const bool planned = BuildFastPlan(vtxfmt, state.vtxDesc, plan);
    {
        // Same vertex cache as display lists: static immediate-mode geometry (decals, shadows,
        // world sprites) sends identical packets every frame.
        static const bool noCache = WiiUDebugFlag && WiiUDebugFlag("no_vertex_cache");
        // Large packets are rebuilt by the game every frame: hashing one costs as much as decoding it.
        if (!noCache && planned && vtxCount <= 256u && PlanCacheable(plan)) {
            const uint64_t stateHash = WiiUSinkVertexStateHash();
            uint32_t used = 0;
            const uint64_t dataHash = stateHash != 0 ? MemoHashFastVertices(vertices, vtxCount, plan, used) : 0;
            if (dataHash != 0 && used <= bytes) {
                const uint64_t key = (dataHash ^ (stateHash * 0x9E3779B97F4A7C15ull)) ^ (uint64_t(0x80u | prim) << 56) ^
                                     (uint64_t(vtxfmt) << 8) ^ 0x5A5Au;
                GXMarkFrameWork();
                if (WiiUSinkTryCachedDraw(key, prim, vtxCount)) {
                    g_wiiuProfDl[6] += static_cast<uint64_t>(OSGetTime() - start);
                    g_wiiuProfDl[7] += vtxCount;
                    g_wiiuProfX[7] += vtxCount;
                    RestoreGxVertexState(state);
                    return true;
                }
            }
        }
    }
    g_rawDraw = planned && PlanCacheable(plan) && WiiUSinkBeginRaw();
    GXBegin(prim, vtxfmt, vtxCount);
    GXMarkFrameWork();
    uint32_t consumed = 0;
    if (planned) {
        // Raw draws decode the whole packet straight into the sink's vertex buffer, as display
        // lists do (~3x cheaper per vertex than the attribute calls). pkt_direct_off.flag: old loop.
        static const bool noDirect = WiiUDebugFlag && WiiUDebugFlag("pkt_direct_off");
        static const bool noColumns = WiiUDebugFlag && WiiUDebugFlag("columns_off");
        static const bool checkColumns = WiiUDebugFlag && WiiUDebugFlag("columns_check");
        if (!(g_rawDraw && !noDirect &&
              (checkColumns ? DecodeRawChecked(vertices, vtxCount, plan, consumed)
                            : (!noColumns && DecodeRawColumns(vertices, vtxCount, plan, consumed)) ||
                                  DecodeRawDirect(vertices, vtxCount, plan, consumed)) && consumed <= bytes)) {
            if (consumed != 0) consumed = 0;  // (a failed direct decode consumed nothing)
            for (uint16_t v = 0; v < vtxCount && consumed < bytes; ++v) consumed += SubmitDLVertexFast(vertices + consumed, plan);
        }
    } else {
        for (uint16_t v = 0; v < vtxCount && consumed < bytes; ++v)
            consumed += SubmitDLVertex(vertices + consumed, vtxfmt, state.vtxDesc);
    }
    const long long fEnd = OSGetTime();
    GXEnd();
    g_wiiuProfFine[9] += static_cast<uint64_t>(OSGetTime() - fEnd);
    ++g_wiiuProfFine[10];
    g_rawDraw = false;
    g_wiiuProfDl[6] += static_cast<uint64_t>(OSGetTime() - start);
    g_wiiuProfDl[7] += vtxCount;
    RestoreGxVertexState(state);
    return true;
}
#endif

static void ParseDisplayList(const uint8_t* data, uint32_t nbytes) {
    DlInterpretVisitor visitor;
    WalkDisplayList(data, nbytes, visitor, 0);
}

struct DlIndexScanVisitor {
    static constexpr int kMaxDepth = 4;
    static constexpr bool kHandlesDraw = true;

    static std::array<ScanLayoutCacheEntry, 8>& LayoutCache() {
        static thread_local std::array<ScanLayoutCacheEntry, 8> cache;
        return cache;
    }
    static uint32_t NextLayoutGeneration() {
        static thread_local uint32_t counter = 0;
        return ++counter;
    }

    std::array<uint32_t, GX_VA_MAX_ATTR>& maxIdx;
    std::array<bool, GX_VA_MAX_ATTR>& sawIdx;
    std::array<uint32_t, GX_VA_MAX_ATTR>& maxXfIdx;
    std::array<uint32_t, GX_VA_MAX_ATTR>& maxXfBytes;
    std::array<bool, GX_VA_MAX_ATTR>& sawXfIdx;
    GXVtxFmt* outFmt;
    bool* outFmtMixed;
    bool* outHasNestedDl;
    bool* outHasArrayStateWrites;
    bool* outHasCpWrites;
    std::vector<DlCpWrite>* outCpWrites;
    // Every walk - including each nested one - gets its own layout generation, so
    // a cached layout can only be reused inside the walk that built it.
    uint32_t layoutVersion = 1;
    uint32_t layoutGeneration = NextLayoutGeneration();
    const ScanLayoutCacheEntry* pendingLayout = nullptr;

    bool OnNop(uint8_t) { return true; }
    bool OnBpReg(const uint8_t*, uint32_t) { return true; }
    bool OnXfReg(const uint8_t*, uint32_t) { return true; }
    bool OnInvalidateVertexCache(uint8_t) { return true; }
    bool OnUnknownCommand(uint8_t) { return false; }
    bool OnCpReg(const uint8_t*, uint8_t reg, uint32_t value) {
        if (outHasCpWrites) *outHasCpWrites = true;
        if (reg >= 0xA0 && reg <= 0xBF && outHasArrayStateWrites) *outHasArrayStateWrites = true;
        if (outCpWrites != nullptr) outCpWrites->push_back(DlCpWrite{reg, value});
        ApplyCpRegWrite(reg, value);
        if (reg == 0x50 || reg == 0x60 || (reg >= 0x70 && reg <= 0x97)) ++layoutVersion;
        return true;
    }
    bool OnIndexedXf(const uint8_t*, uint8_t cmd, uint32_t value) {
        const int attr =
            GX_POS_MTX_ARRAY + (((cmd & GX_OPCODE_MASK_CMD) - GX_LOAD_INDX_A_CMD) / 0x08);
        const uint32_t index = value >> 16;
        const uint32_t bytes = (((value >> 12) & 0x0fu) + 1u) * 4u;
        if (attr >= 0 && attr < GX_VA_MAX_ATTR) {
            if (!sawXfIdx[attr] || index > maxXfIdx[attr]) maxXfIdx[attr] = index;
            if (bytes > maxXfBytes[attr]) maxXfBytes[attr] = bytes;
            sawXfIdx[attr] = true;
        }
        return true;
    }
    bool OnCallDisplayList(uint32_t addr, uint32_t size, int depth) {
        if (addr == 0 || size == 0) return true;
        if (outHasNestedDl) *outHasNestedDl = true;
        try {
            const uint8_t* nested = static_cast<const uint8_t*>(GuestToHostPtr(addr, size));
            if (nested) {
                DlIndexScanVisitor child{maxIdx,         sawIdx,         maxXfIdx,
                                         maxXfBytes,     sawXfIdx,       outFmt,
                                         outFmtMixed,    outHasNestedDl, outHasArrayStateWrites,
                                         outHasCpWrites, outCpWrites};
                if (!WalkDisplayList(nested, size, child, depth + 1)) return false;
            }
            ++layoutVersion;
        } catch (...) {
            return false;
        }
        return true;
    }
    uint32_t DrawVertexSize(GXVtxFmt vtxfmt) {
        if (outFmt) {
            if (*outFmt == GX_MAX_VTXFMT) *outFmt = vtxfmt;
            else if (*outFmt != vtxfmt && outFmtMixed) *outFmtMixed = true;
        }
        pendingLayout = &GetScanVertexLayout(vtxfmt, LayoutCache(), layoutVersion, layoutGeneration);
        return pendingLayout->vertexSize;
    }
    bool OnDraw(const uint8_t*, uint8_t, GXVtxFmt, uint16_t vtxCount, const uint8_t* vertices,
                uint32_t&) {
        ScanDLVerticesMaxIndices(vertices, vtxCount, pendingLayout->indexedSteps,
                                 pendingLayout->indexedStepCount, pendingLayout->vertexSize, maxIdx,
                                 sawIdx);
        return true;
    }
};

static bool ScanDisplayListMaxIndices(const uint8_t* data, uint32_t nbytes,
                                      std::array<uint32_t, GX_VA_MAX_ATTR>& maxIdx,
                                      std::array<bool, GX_VA_MAX_ATTR>& sawIdx,
                                      std::array<uint32_t, GX_VA_MAX_ATTR>& maxXfIdx,
                                      std::array<uint32_t, GX_VA_MAX_ATTR>& maxXfBytes,
                                      std::array<bool, GX_VA_MAX_ATTR>& sawXfIdx,
                                      GXVtxFmt* outFmt, bool* outFmtMixed, bool* outHasNestedDl,
                                      bool* outHasArrayStateWrites, bool* outHasCpWrites,
                                      std::vector<DlCpWrite>* outCpWrites) {
    DlIndexScanVisitor visitor{maxIdx,         sawIdx,         maxXfIdx,
                               maxXfBytes,     sawXfIdx,       outFmt,
                               outFmtMixed,    outHasNestedDl, outHasArrayStateWrites,
                               outHasCpWrites, outCpWrites};
    return WalkDisplayList(data, nbytes, visitor, 0);
}

// Inlines nested lists into one flat command stream aurora can consume directly.
// `outVerbatim` stays true only while every consumed command is appended
// unchanged, i.e. the flattened stream is a byte-for-byte copy of the source
// list. Callers use that to hand aurora the guest bytes directly.
struct DlFlattenVisitor {
    static constexpr int kMaxDepth = 8;
    static constexpr bool kHandlesDraw = true;

    std::vector<uint8_t>& out;
    bool skipArrayState;
    bool* outVerbatim;

    bool OnNop(uint8_t cmd) { out.push_back(cmd); return true; }
    bool OnInvalidateVertexCache(uint8_t cmd) { out.push_back(cmd); return true; }
    bool OnUnknownCommand(uint8_t) { return false; }
    bool OnBpReg(const uint8_t* cmdPtr, uint32_t) { AppendBytes(out, cmdPtr, 5); return true; }
    bool OnIndexedXf(const uint8_t* cmdPtr, uint8_t, uint32_t) { AppendBytes(out, cmdPtr, 5); return true; }
    bool OnXfReg(const uint8_t* cmdPtr, uint32_t payloadBytes) {
        AppendBytes(out, cmdPtr, 1u + payloadBytes);
        return true;
    }
    // Command byte + the 2-byte vertex count + the vertex payload.
    bool OnDraw(const uint8_t* cmdPtr, uint8_t, GXVtxFmt, uint16_t, const uint8_t*,
                uint32_t& payloadBytes) {
        AppendBytes(out, cmdPtr, 3u + payloadBytes);
        return true;
    }
    uint32_t DrawVertexSize(GXVtxFmt vtxfmt) { return CalcDLVertexSize(vtxfmt); }
    bool OnCpReg(const uint8_t* cmdPtr, uint8_t reg, uint32_t value) {
        const bool arrayBaseOrStride = (reg >= 0xA0 && reg <= 0xBF);
        if (!skipArrayState || !arrayBaseOrStride) {
            AppendBytes(out, cmdPtr, 6);
        } else if (outVerbatim != nullptr) {
            *outVerbatim = false;
        }
        ApplyCpRegWrite(reg, value);
        return true;
    }
    bool OnCallDisplayList(uint32_t addr, uint32_t size, int depth) {
        if (outVerbatim != nullptr) *outVerbatim = false;
        if (addr == 0 || size == 0) return true;
        const uint8_t* nested = static_cast<const uint8_t*>(GuestToHostPtr(addr, size));
        if (!nested) return true;
        DlFlattenVisitor child{out, skipArrayState, outVerbatim};
        return WalkDisplayList(nested, size, child, depth + 1);
    }
};

static bool FlattenDisplayListForAurora(const uint8_t* data, uint32_t nbytes,
                                        std::vector<uint8_t>& out, bool skipArrayState,
                                        bool* outVerbatim = nullptr) {
    DlFlattenVisitor visitor{out, skipArrayState, outVerbatim};
    return WalkDisplayList(data, nbytes, visitor, 0);
}

static std::vector<uint8_t>& FlattenDisplayListScratch() {
    static thread_local std::vector<uint8_t> s_scratch;
    return s_scratch;
}

static bool s_appliedVtxDescValid = false;
static std::array<GXAttrType, 26> s_appliedVtxDesc{};
static std::array<GXAttrType, 26> s_appliedSourceVtxDesc{};
static bool s_appliedVtxAttrFmtValid = false;
static VtxAttrFmt s_appliedVtxAttrFmt[8][26]{};

struct AppliedArrayState {
    const void* data = nullptr;
    uint32_t size = 0;
    uint8_t stride = 0;
    bool valid = false;
};

static std::array<AppliedArrayState, GX_VA_MAX_ATTR> s_appliedArrays{};

// True only while the applied-state mirror is a verbatim copy of HLE vertex state at
// generation s_appliedVtxStateGeneration; any HLE-side mutation bumps that generation, so the
// memoized republish below can never observe a stale match.
static bool s_appliedVtxStateMatchesHle = false;
static uint32_t s_appliedVtxStateGeneration = 0;

static void InvalidateAppliedAuroraState() {
    s_appliedVtxDescValid = false;
    s_appliedVtxAttrFmtValid = false;
    s_appliedVtxStateMatchesHle = false;
    for (auto& array : s_appliedArrays) {
        array.valid = false;
    }
}

static void SyncAppliedVtxStateFromHleReal() {
    // skip the republish only when the mirror is already an exact copy of
    // HLE state
    if (s_appliedVtxStateMatchesHle && s_appliedVtxDescValid && s_appliedVtxAttrFmtValid &&
        s_appliedVtxStateGeneration == g_hleGxState.vtxStateGeneration) {
        return;
    }
    // Both mirrors are dense arrays of the same trivially copyable element types
    // as their HLE counterparts, so publish them with three memcpys instead of
    // 234 individual element assignments.
    static_assert(sizeof(s_appliedVtxDesc) == sizeof(g_hleGxState.vtxDesc));
    static_assert(sizeof(s_appliedSourceVtxDesc) == sizeof(g_hleGxState.vtxDesc));
    static_assert(sizeof(s_appliedVtxAttrFmt) == sizeof(g_hleGxState.vtxAttrFmt));
    std::memcpy(s_appliedVtxDesc.data(), g_hleGxState.vtxDesc, sizeof(g_hleGxState.vtxDesc));
    std::memcpy(s_appliedSourceVtxDesc.data(), g_hleGxState.vtxDesc, sizeof(g_hleGxState.vtxDesc));
    s_appliedVtxDescValid = true;

    std::memcpy(s_appliedVtxAttrFmt, g_hleGxState.vtxAttrFmt, sizeof(g_hleGxState.vtxAttrFmt));
    s_appliedVtxAttrFmtValid = true;

    s_appliedVtxStateMatchesHle = true;
    s_appliedVtxStateGeneration = g_hleGxState.vtxStateGeneration;
}

static void ApplyAuroraArrayIfChanged(GXAttr attr, const void* data, uint32_t size, uint8_t stride) {
    auto& applied = s_appliedArrays[attr];
    if (applied.valid && applied.data == data && applied.size == size && applied.stride == stride) {
        return;
    }
#if defined(TARGET_PC)
    GXSetArray(attr, data, size, stride);
#else
    (void)size;
    GXSetArray(attr, data, stride);
#endif
    applied.data = data;
    applied.size = size;
    applied.stride = stride;
    applied.valid = true;
}

// Aurora's live vertex descriptor for one attribute, read straight back out of
// its CP shadow registers (GXGetVtxDesc is the exact inverse of GXSetVtxDesc,
// GX_VA_NRM included). This is the ground truth the applied-state mirror is
// checked against below; it is a switch plus a shift/mask, no state change and
// no FIFO traffic.
#if !defined(__WIIU__)
static bool AuroraVtxDescMatchesLive(GXAttr attr, GXAttrType expected) {
    GXAttrType live = GX_NONE;
    GXGetVtxDesc(attr, &live);
    return live == expected;
}
#endif


static void ApplyAuroraVtxDesc() {
    const bool hadValidState = s_appliedVtxDescValid;
    if (!hadValidState) {
        s_appliedVtxStateMatchesHle = false;
    }
    for (int attr = 0; attr < 26; ++attr) {
        if (attr == GX_VA_NBT) continue;
        const GXAttr gxAttr = static_cast<GXAttr>(attr);
        const GXAttrType type = g_hleGxState.vtxDesc[attr];
        bool needsPublish = !hadValidState || s_appliedVtxDesc[attr] != type;
        // GXGetVtxDesc only decodes GX_VA_PNMTXIDX..GX_VA_TEX7; the XF array
        // pseudo-attributes above GX_VA_TEX7 have no CP descriptor bits, so
        // probing them would always report GX_NONE and republish a no-op.
#if !defined(__WIIU__)
        if (!needsPublish && !IsMatrixIndexAttr(gxAttr) && gxAttr <= GX_VA_TEX7 &&
            (type == GX_INDEX8 || type == GX_INDEX16)) {
            needsPublish = !AuroraVtxDescMatchesLive(gxAttr, type);
        }
#endif
        if (needsPublish) {
#if !defined(__WIIU__)
            GXSetVtxDesc(gxAttr, type);
#endif
            s_appliedVtxDesc[attr] = type;
        }
        if (!hadValidState || s_appliedSourceVtxDesc[attr] != type) {
#if !defined(__WIIU__)
            GXSetSourceVtxDesc(gxAttr, type);
#endif
            s_appliedSourceVtxDesc[attr] = type;
        }
    }
    s_appliedVtxDescValid = true;
}

// Size of one element of the guest array an indexed attribute reads from. An
// NBT3 normal is indexed per 3-component group, not per 9-component triple.
static uint32_t GetIndexedAttrElementSizeBytes(GXAttr attr, const VtxAttrFmt& fmt) {
    if (attr == GX_VA_NRM && fmt.cnt == GX_NRM_NBT3) {
        return 3u * static_cast<uint32_t>(GetCompSizeBytes(fmt.type));
    }
    return DirectAttrByteSize(attr, fmt, /*matrixAttrIsOneByte=*/false, /*fallbackComps=*/0u);
}

static void ApplyAuroraVtxAttrFmt(GXVtxFmt fmt) {
    const bool hadValidState = s_appliedVtxAttrFmtValid;
    // Rows other than `fmt` keep their contents and every write below copies
    // g_hleGxState, so an already-matching mirror still matches. Only the rebuild
    // from an invalidated mirror leaves the untouched rows divergent.
    if (!hadValidState) {
        s_appliedVtxStateMatchesHle = false;
    }
    for (int attr = 0; attr < 26; ++attr) {
        if (attr == GX_VA_NBT) continue;
        if (IsMatrixIndexAttr(static_cast<GXAttr>(attr))) continue;
        const auto& f = g_hleGxState.vtxAttrFmt[fmt][attr];
        if (hadValidState && SameVtxAttrFmt(s_appliedVtxAttrFmt[fmt][attr], f)) {
            continue;
        }
#if !defined(__WIIU__)
        GXSetVtxAttrFmt(fmt, static_cast<GXAttr>(attr), f.cnt, f.type, f.frac);
#endif
        s_appliedVtxAttrFmt[fmt][attr] = f;
    }
    s_appliedVtxAttrFmtValid = true;
}

static void ApplyAuroraVtxAttrFmtAll() {
    for (int fmt = 0; fmt < 8; ++fmt) {
        ApplyAuroraVtxAttrFmt(static_cast<GXVtxFmt>(fmt));
    }
}

static void ApplyAuroraVtxAttrFmtForDisplayList(GXVtxFmt fmt, bool mixed) {
    if (!mixed && fmt < GX_MAX_VTXFMT) {
        ApplyAuroraVtxAttrFmt(fmt);
        return;
    }
    ApplyAuroraVtxAttrFmtAll();
}

static void SubmitLytDrawPacket(const uint8_t* packet, uint32_t packetBytes) {
    if (packet == nullptr || packetBytes == 0) return;
#if defined(__WIIU__)
    ParseDisplayList(packet, packetBytes);
#else
    EnsureAuroraFrameActive();
    ApplyAuroraVtxDesc();
    ApplyAuroraVtxAttrFmtForDisplayList(GX_VTXFMT0, false);
    EnsureDefaultGxAlphaCompare();
    GXCallDisplayList(packet, packetBytes);
    GXMarkFrameWork();
    SyncAppliedVtxStateFromHleReal();
#endif
}
static bool ApplyAuroraArraysForDisplayList(const std::array<uint32_t, GX_VA_MAX_ATTR>& maxIdx,
                                            const std::array<bool, GX_VA_MAX_ATTR>& sawIdx,
                                            GXVtxFmt vtxfmt,
                                            bool vtxfmtMixed) {
    static std::array<std::array<std::vector<uint8_t>, 2>, GX_VA_MAX_ATTR> s_packedArrays;
    static std::array<uint32_t, GX_VA_MAX_ATTR> s_packedArrayCursor{};
    bool ok = true;
    if (vtxfmt >= GX_MAX_VTXFMT) {
        vtxfmt = g_hleGxState.currentVtxFmt;
    }
    for (int attr = 0; attr < 26; ++attr) {
        const GXAttrType type = g_hleGxState.vtxDesc[attr]; if (type != GX_INDEX8 && type != GX_INDEX16) continue;
        if (!sawIdx[attr]) continue;
        const auto& arr = g_hleGxState.vtxArray[attr];
        if (arr.base == 0 || arr.stride == 0) { ok = false; continue; }
        const uint32_t count = maxIdx[attr] + 1u;
        const GXAttr gxAttr = static_cast<GXAttr>(attr);
        const auto& fmt = g_hleGxState.vtxAttrFmt[vtxfmt][attr];
        const uint32_t elemSize = GetIndexedAttrElementSizeBytes(gxAttr, fmt);
        if (elemSize == 0) {
            ok = false;
            continue;
        }
        const uint32_t span = (count > 0) ? (static_cast<uint32_t>((count - 1u) * arr.stride) + elemSize) : 0u;
        const bool needsPack = arr.stride > 0xffu;
        if (!Memory::Contains(arr.base, span)) {
            ok = false;
            continue;
        }
        const uint8_t* hostPtr = static_cast<const uint8_t*>(GuestToHostPtr(arr.base, span));
        if (!hostPtr) {
            ok = false;
            continue;
        }
        // Aurora's storage-fetch shaders consume guest big-endian bytes directly
        // and honor the array stride. Keep the backing pointer stable so per-frame
        // storage uploads can be cached instead of repacking every display-list call.
        if (!needsPack) {
            ApplyAuroraArrayIfChanged(gxAttr, hostPtr, span, static_cast<uint8_t>(arr.stride));
            continue;
        }
        auto& packed = s_packedArrays[attr][++s_packedArrayCursor[attr] & 1u];
        if (!PackIndexedAttrData(hostPtr, arr.stride, count, elemSize, packed)) {
            ok = false;
            continue;
        }
        ApplyAuroraArrayIfChanged(gxAttr, packed.data(), static_cast<uint32_t>(packed.size()), static_cast<uint8_t>(elemSize));
    }
    return ok;
}

static bool ApplyAuroraIndexedXFArraysForDisplayList(const std::array<uint32_t, GX_VA_MAX_ATTR>& maxXfIdx,
                                                     const std::array<uint32_t, GX_VA_MAX_ATTR>& maxXfBytes,
                                                     const std::array<bool, GX_VA_MAX_ATTR>& sawXfIdx) {
    bool ok = true;
    for (int attr = GX_POS_MTX_ARRAY; attr <= GX_LIGHT_ARRAY; ++attr) {
        if (!sawXfIdx[attr]) {
            continue;
        }
        const auto& arr = g_hleGxState.vtxArray[attr];
        const uint32_t bytes = maxXfBytes[attr];
        if (arr.base == 0 || arr.stride == 0 || bytes == 0) {
            ok = false;
            continue;
        }
        const uint32_t span = maxXfIdx[attr] * arr.stride + bytes;
        if (!Memory::Contains(arr.base, span)) {
            ok = false;
            continue;
        }
        const uint8_t* hostPtr = static_cast<const uint8_t*>(GuestToHostPtr(arr.base, span));
        if (!hostPtr) {
            ok = false;
            continue;
        }
        ApplyAuroraArrayIfChanged(static_cast<GXAttr>(attr), hostPtr, span, static_cast<uint8_t>(arr.stride));
    }
    return ok;
}

} // namespace

extern "C" unsigned g_spmAudit[8];  // aurora command_processor (SPM diagnostics)
extern "C" int g_spmSweepDump;
extern "C" void GxNotifyDisplayListMemoryWrite(uint32_t addr, uint32_t size) {
    GxGuestWrite::NotifyWrite(addr, size);
}

// SPM records each list into one scratch buffer and copies it elsewhere, so a list Aurora encoded is
// recognized by content: walk the register commands until a GX_LOAD_AURORA (0x50) command shows up.
// A draw or an unknown byte ends the walk (those lists keep the runtime's own path).
[[maybe_unused]] static bool ListHasAuroraCommand(const uint8_t* data, uint32_t n) {
    uint32_t pos = 0;
    while (pos < n) {
        const uint8_t cmd = data[pos++];
        switch (cmd & 0xF8) {
        case 0x00: if (cmd != 0) return false; break;          // NOP
        case 0x50: return cmd == 0x50;                          // GX_LOAD_AURORA
        case 0x60: if (cmd != 0x61) return false; pos += 4; break;  // BP
        case 0x08: pos += 5; break;                             // CP
        case 0x10: {                                            // XF
            if (pos + 2 > n) return false;
            const uint32_t count = (static_cast<uint32_t>(data[pos]) << 8) | data[pos + 1];
            pos += 4 + (count + 1) * 4;
            break;
        }
        case 0x20: case 0x28: case 0x30: case 0x38: pos += 4; break;  // indexed XF loads
        case 0x40: pos += 8; break;                             // call DL
        case 0x48: break;                                       // invalidate vertex cache
        default: return false;                                  // draw or unknown
        }
    }
    return false;
}

extern "C" void GX__CallDisplayList_80172f64(uint32_t listAddr, uint32_t nbytes) {
    if (nbytes == 0 || listAddr == 0) return;
    static const int s_skipId = std::getenv("SPM_SKIP_MATDL") ? std::atoi(std::getenv("SPM_SKIP_MATDL")) : -1;  // diagnostic: drop the geometry list drawn after material list <id>
    static bool s_skipNext = false;
    try {
        const uint8_t* list = static_cast<const uint8_t*>(GuestToHostPtr(listAddr, nbytes));
        if (!list) return;
#if defined(__WIIU__)
        EnsureAuroraFrameActive();
        GXMarkFrameWork();
        ParseDisplayList(list, nbytes);
#else
        if (const uint8_t* hostDl = nullptr; true) {
            uint32_t hostSize = 0;
            if (SpmHostDisplayList(list, nbytes, hostDl, hostSize)) {
                s_skipNext = s_skipId >= 0 && ((uint32_t(list[8]) << 24) | (uint32_t(list[9]) << 16) | (uint32_t(list[10]) << 8) | list[11]) == uint32_t(s_skipId);
                { static int k = 0;
                  if (g_spmSweepDump && k++ < 6000) {
                      // name the MapObj being drawn (spm-headers MapObj: +0 flag0, +4 flag4, +8 blendMode, +0xC joint -> name, +0x10 colour)
                      std::string obj;
                      if (const CpuContext* x = TryGetCpuContext()) for (int r = 24; r <= 31; ++r) {
                          const uint32_t o = x->gpr[r]; uint32_t j = 0, n = 0;
                          if (!Memory::Contains(o, 0x144) || !Memory::TryRead32(o + 0xC, j) || !Memory::Contains(j, 4) || !Memory::TryRead32(j, n) || !Memory::Contains(n, 16)) continue;
                          std::string nm; for (int c = 0; c < 31; ++c) { const char ch = char(Memory::Read8(n + c)); if (!ch) break; if (ch < 0x20 || ch > 0x7e) { nm.clear(); break; } nm += ch; }
                          if (nm.size() < 2) continue;
                          char b[160]; std::snprintf(b, sizeof b, " r%d %s f0 %08X f4 %08X bm %u col %08X", r, nm.c_str(), Memory::Read32(o), Memory::Read32(o + 4), Memory::Read8(o + 8), Memory::Read32(o + 0x10));
                          obj = b; break;
                      }
                      RT_LOGF(RT_TAG_GX, "[spmcall] draw %u id %u addr %08X%s\n", g_spmAudit[0], (uint32_t(list[8]) << 24) | (uint32_t(list[9]) << 16) | (uint32_t(list[10]) << 8) | list[11], listAddr, obj.c_str());
                  } }
                g_boundTexMaps.fill(BoundTexInfo{});
                EnsureAuroraFrameActive();
                GXMarkFrameWork();
                GXCallDisplayList(hostDl, hostSize);
                return;
            }
        }
        if (s_skipNext) { s_skipNext = false; return; }

        {  // NO100F diagnostic: guest lists holding a draw whose vertices run past the list (env NO100F_DL_CHECK)
            static const bool dlCheck = std::getenv("NO100F_DL_CHECK") != nullptr;
            static int logged = 0;
            if (dlCheck && logged < 20) {
                for (uint32_t i = 0; i + 3 <= nbytes; ++i) {
                    if (list[i] != 0x98 || i + 3 > nbytes) continue;
                    const uint32_t cnt = (uint32_t(list[i + 1]) << 8) | list[i + 2];
                    if (cnt == 311) {
                        std::string h;
                        for (uint32_t b = 0; b < 24 && i + b < nbytes; ++b) { char t[4]; std::snprintf(t, sizeof t, "%02x", list[i + b]); h += t; }
                        std::string tail;
                        for (uint32_t b = nbytes > 48 ? nbytes - 48 : 0; b < nbytes; ++b) { char t[4]; std::snprintf(t, sizeof t, "%02x", list[b]); tail += t; }
                        RT_LOGF(RT_TAG_GX, "[no100fdl] list 0x%08X nbytes %u draw at +%u: %s | tail %s\n", listAddr, nbytes, i, h.c_str(), tail.c_str());
                        ++logged;
                        break;
                    }
                }
            }
        }
        const bool allowScanCache = nbytes <= kDlScanCacheMaxEntryBytes;
        const uint64_t scanLayoutHash = allowScanCache ? HashScanLayoutState() : 0;
        // The digest is computed lazily inside the probe: an entry whose covering
        // write-tracking granules have not moved since it was stored keeps its
        // recorded digest and skips the XXH3 pass over the whole list entirely.
        const DlScanCacheProbe probe =
            allowScanCache ? ProbeDlScanCache(list, listAddr, nbytes, scanLayoutHash)
                           : DlScanCacheProbe{};
        const DlScanCacheRecord* cached = probe.record;

        // The scan a cached record came from already walked the list for this,
        // so only a miss pays for DisplayListMayContainDraw.
        const bool auroraList = ListHasAuroraCommand(list, nbytes);
        if (auroraList) g_boundTexMaps.fill(BoundTexInfo{});
        { static int s_callLog = 0;
          if (s_callLog++ < 60) RT_LOGF(RT_TAG_GX, "[spmdl] call 0x%08X %u bytes aurora=%d\n", listAddr, nbytes, auroraList ? 1 : 0); }  // the list rebinds textures behind the cache
        const bool mayContainDraw = auroraList ? false
            : (cached != nullptr) ? cached->mayContainDraw : DisplayListMayContainDraw(list, nbytes);
        if (!mayContainDraw) {
            EnsureAuroraFrameActive();
            GXMarkFrameWork();
            GXCallDisplayList(list, nbytes);
            // The republish is required even for register-only lists (verified by
            // experiment: dropping it corrupts in-race geometry decode). It is
            // instead memoized inside SyncAppliedVtxStateFromHleReal, so a run of
            // register-only lists between draws pays for at most one mirror copy.
            SyncAppliedVtxStateFromHleReal();
            return;
        }
        std::array<uint32_t, GX_VA_MAX_ATTR> maxIdx{}; std::array<bool, GX_VA_MAX_ATTR> sawIdx{};
        std::array<uint32_t, GX_VA_MAX_ATTR> maxXfIdx{}; std::array<uint32_t, GX_VA_MAX_ATTR> maxXfBytes{};
        std::array<bool, GX_VA_MAX_ATTR> sawXfIdx{};
        GXVtxFmt dlVtxFmt = GX_MAX_VTXFMT; bool dlVtxFmtMixed = false;
        bool dlHasNestedDl = false;
        bool dlHasArrayStateWrites = false;
        bool dlHasCpWrites = false;

        HleGxVertexStateSnapshot stateBeforeScan;
        bool haveStateBeforeScan = false;

        bool scanOk = false;
        bool needsFlatten = false;
        bool flattenOk = false;
        const uint8_t* auroraStream = nullptr;
        uint32_t auroraStreamBytes = 0;
        if (cached != nullptr) {
            const auto& entry = cached->result;
            scanOk = entry.scanOk;
            maxIdx = entry.maxIdx;
            sawIdx = entry.sawIdx;
            maxXfIdx = entry.maxXfIdx;
            maxXfBytes = entry.maxXfBytes;
            sawXfIdx = entry.sawXfIdx;
            dlVtxFmt = entry.dlVtxFmt;
            dlVtxFmtMixed = entry.dlVtxFmtMixed;
            dlHasNestedDl = entry.dlHasNestedDl;
            dlHasArrayStateWrites = entry.dlHasArrayStateWrites;
            dlHasCpWrites = entry.dlHasCpWrites;
            needsFlatten = entry.needsFlatten;
            flattenOk = entry.flattenOk;
            // A scan/flatten only mutates HLE vertex state through the CP writes
            // embedded in the list. Replaying the recorded writes in stream order
            // lands g_hleGxState exactly where the uncached path would have left it.
            if (dlHasCpWrites) {
                stateBeforeScan = CaptureGxVertexStateForCpWrites(cached->cpWrites);
                haveStateBeforeScan = true;
            }
            for (const auto& write : cached->cpWrites) {
                ApplyCpRegWrite(write.reg, write.value);
            }
            if (needsFlatten && flattenOk) {
                if (entry.flattenVerbatim) {
                    auroraStream = list;
                    auroraStreamBytes = nbytes;
                } else {
                    auroraStream = cached->flattened.data();
                    auroraStreamBytes = static_cast<uint32_t>(cached->flattened.size());
                }
            }
        } else {
            std::vector<DlCpWrite> cpWrites{};
            // The scan discovers the list's CP writes as it walks, so this path
            // cannot narrow the snapshot the way the cached one does.
            stateBeforeScan = CaptureGxVertexState();
            haveStateBeforeScan = true;
            scanOk = ScanDisplayListMaxIndices(list, nbytes, maxIdx, sawIdx, maxXfIdx, maxXfBytes, sawXfIdx,
                                               &dlVtxFmt, &dlVtxFmtMixed, &dlHasNestedDl,
                                               &dlHasArrayStateWrites, &dlHasCpWrites, &cpWrites);
            needsFlatten = dlHasNestedDl || dlHasArrayStateWrites || dlHasCpWrites;
            bool flattenVerbatim = true;
            auto& flattened = FlattenDisplayListScratch();
            if (needsFlatten) {
                RestoreGxVertexState(stateBeforeScan);
                flattened.clear();
                flattenOk = FlattenDisplayListForAurora(list, nbytes, flattened, dlHasArrayStateWrites,
                                                        &flattenVerbatim);
                if (flattenOk) {
                    if (flattenVerbatim) {
                        auroraStream = list;
                        auroraStreamBytes = nbytes;
                    } else {
                        auroraStream = flattened.data();
                        auroraStreamBytes = static_cast<uint32_t>(flattened.size());
                    }
                }
            }
            // Nested lists stay uncached: the digest only covers the outer list, so a
            // rewritten callee would go undetected. Everything else is cacheable since the
            // scan/flatten are pure functions of the list bytes and the layout-hash cache key.
            if (allowScanCache && scanOk && !dlHasNestedDl && (!needsFlatten || flattenOk)) {
                DlScanCacheEntry entry{};
                entry.listAddr = CanonicalizeGxMainRamAddress(listAddr);
                entry.nbytes = nbytes;
                entry.layoutHash = scanLayoutHash;
                entry.maxIdx = maxIdx;
                entry.sawIdx = sawIdx;
                entry.maxXfIdx = maxXfIdx;
                entry.maxXfBytes = maxXfBytes;
                entry.sawXfIdx = sawXfIdx;
                entry.dlVtxFmt = dlVtxFmt;
                entry.dlVtxFmtMixed = dlVtxFmtMixed;
                entry.dlHasNestedDl = dlHasNestedDl;
                entry.dlHasArrayStateWrites = dlHasArrayStateWrites;
                entry.dlHasCpWrites = dlHasCpWrites;
                entry.scanOk = scanOk;
                entry.needsFlatten = needsFlatten;
                entry.flattenOk = flattenOk;
                entry.flattenVerbatim = flattenVerbatim;
                const bool storeFlattened = needsFlatten && flattenOk && !flattenVerbatim;

                const uint64_t contentDigest =
                    probe.digestValid ? probe.contentDigest : DlContentDigest(list, nbytes);
                StoreDlScanCache(listAddr, nbytes, scanLayoutHash, contentDigest,
                                 probe.writeGeneration, mayContainDraw, entry, std::move(cpWrites),
                                 storeFlattened ? flattened.data() : nullptr,
                                 storeFlattened ? static_cast<uint32_t>(flattened.size()) : 0u);
            }
        }

        if (needsFlatten) {
            bool flattenApplyOk = flattenOk && scanOk && auroraStream != nullptr && auroraStreamBytes != 0;
            if (flattenApplyOk) {
                ApplyAuroraVtxDesc();
                ApplyAuroraVtxAttrFmtForDisplayList(dlVtxFmt, dlVtxFmtMixed);
                const bool flattenArraysOk =
                    ApplyAuroraArraysForDisplayList(maxIdx, sawIdx, dlVtxFmt, dlVtxFmtMixed);
                const bool flattenXfOk =
                    ApplyAuroraIndexedXFArraysForDisplayList(maxXfIdx, maxXfBytes, sawXfIdx);
                flattenApplyOk = flattenArraysOk && flattenXfOk;
            }
            if (flattenApplyOk) {
                EnsureAuroraFrameActive();
                GXMarkFrameWork();
                GXCallDisplayList(auroraStream, auroraStreamBytes);
                // No flip back to GX_DIRECT here
                SyncAppliedVtxStateFromHleReal();
                return;
            }

        } else {
            bool applyOk = scanOk;
            bool arraysOk = false;
            bool xfOk = false;
            if (scanOk) {
                ApplyAuroraVtxDesc();
                ApplyAuroraVtxAttrFmtForDisplayList(dlVtxFmt, dlVtxFmtMixed);
                arraysOk = ApplyAuroraArraysForDisplayList(maxIdx, sawIdx, dlVtxFmt, dlVtxFmtMixed);
                xfOk = ApplyAuroraIndexedXFArraysForDisplayList(maxXfIdx, maxXfBytes, sawXfIdx);
                applyOk = arraysOk && xfOk;
            }
            if (applyOk) {
                EnsureAuroraFrameActive();
                GXMarkFrameWork();
                GXCallDisplayList(list, nbytes);

                SyncAppliedVtxStateFromHleReal();
                return;
            }

        }

        if (haveStateBeforeScan) {
            RestoreGxVertexState(stateBeforeScan);
        }
        EnsureAuroraFrameActive();
        GXMarkFrameWork();
        InvalidateAppliedAuroraState();
        ParseDisplayList(list, nbytes);
        InvalidateAppliedAuroraState();
#endif
    } catch (...) {}
}

// NO100F: GXCallDisplayList runs natively. The SDK version flushes pending dirty state first (__GXSetDirtyState:
// the vertex layout GXSetVtxDesc only recorded) and then writes GX_CMD_CALL_DL to the pipe, which the raw parser
// hands to GX__CallDisplayList_80172f64. Hooked, the flush was skipped and lists were decoded with a stale layout.
// PPC_NATIVE_OVERRIDE_VOID(80102464, GX__CallDisplayList_80172f64, (uint32_t listAddr, uint32_t nbytes), (listAddr, nbytes));

extern "C" void nw4r__lyt__detail__DrawQuad_800847c0(CpuContext* ctx) {
    uint32_t colors[4];
    const uint32_t colorAddr = ctx->gpr[7];
    const uint32_t* colorPtr = nullptr;
    if (colorAddr != 0) {
        colors[0] = ReadLytColor(colorAddr, 0);
        colors[1] = ReadLytColor(colorAddr, 1);
        colors[2] = ReadLytColor(colorAddr, 2);
        colors[3] = ReadLytColor(colorAddr, 3);
        colorPtr = colors;
    }

    EmitLytDrawQuad(ctx->gpr[3], ctx->gpr[4], static_cast<int32_t>(ctx->gpr[5]), ctx->gpr[6], colorPtr);
}

#if 0  // SPM: DrawQuad__Q34nw4r3lyt6detailFRCQ34nw4r4math4VEC2RCQ34nw4r3lyt4SizeUcPA4_CQ34nw4r4math4VEC2PCQ34nw4r2ut5Color: name not in SPM
REGISTER_NATIVE_FUNCTION(0x80001514, nw4r__lyt__detail__DrawQuad_800847c0);  // NSMBW: DrawQuad(VEC2&, Size&, u8, VEC2[4]*, Color*)
#endif

extern "C" void nw4r__lyt__detail__DrawQuad_80084d20(CpuContext* ctx) {
    uint32_t colors[4];
    const uint32_t colorAddr = ctx->gpr[7];
    const uint32_t* colorPtr = nullptr;
    if (colorAddr != 0) {
        const uint32_t alpha = ctx->gpr[8];
        colors[0] = ReadModulatedLytColor(colorAddr, 0, alpha);
        colors[1] = ReadModulatedLytColor(colorAddr, 1, alpha);
        colors[2] = ReadModulatedLytColor(colorAddr, 2, alpha);
        colors[3] = ReadModulatedLytColor(colorAddr, 3, alpha);
        colorPtr = colors;
    }

    EmitLytDrawQuad(ctx->gpr[3], ctx->gpr[4], static_cast<int32_t>(ctx->gpr[5]), ctx->gpr[6], colorPtr);
}

#if 0  // SPM: DrawQuad__Q34nw4r3lyt6detailFRCQ34nw4r4math4VEC2RCQ34nw4r3lyt4SizeUcPA4_CQ34nw4r4math4VEC2PCQ34nw4r2ut5ColorUc: name not in SPM
REGISTER_NATIVE_FUNCTION(0x80001518, nw4r__lyt__detail__DrawQuad_80084d20);  // NSMBW: DrawQuad(..., Color*, u8 alpha)
#endif


#if defined(__WIIU__)
bool WiiUSubmitVertexPacket(GXPrimitive prim, GXVtxFmt vtxfmt, uint16_t vtxCount, const uint8_t* vertices,
                            uint32_t bytes) {
    return WiiUSubmitVertexPacketImpl(prim, vtxfmt, vtxCount, vertices, bytes);
}
#endif
