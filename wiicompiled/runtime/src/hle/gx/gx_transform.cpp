#include "runtime_log.h"
// gx_transform.cpp - Viewport, Projection, and Matrix Functions
#include "isa/big_endian.h"
#include "gx_internal.h"
#include "recomp_mod_loader.h"
#include "wiiu/gx2_texgen_state.h"

#if defined(__WIIU__)
#define GX_HLE_HOST_CALL(...) ((void)0)
#else
#define GX_HLE_HOST_CALL(...) do { __VA_ARGS__; } while (0)
#endif


#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <utility>
#include <vector>

namespace {
    static inline void SwapBeF32ArrayToHost(const uint32_t* srcBe, float* dst, size_t count) {
        const auto* bytes = reinterpret_cast<const uint8_t*>(srcBe);
        for (size_t i = 0; i < count; ++i) {
            dst[i] = BigEndian::ReadFloat32(bytes + i * sizeof(uint32_t));
        }
    }

    static void UpdateProjectionVectorFromMatrix(const float* mtxRowMajor, GXProjectionType projType) {
        g_projectionVector[0] = (projType == GX_PERSPECTIVE) ? 0.0f : 1.0f;
        g_projectionVector[1] = mtxRowMajor[0];
        g_projectionVector[3] = mtxRowMajor[5];
        g_projectionVector[5] = mtxRowMajor[10];
        g_projectionVector[6] = mtxRowMajor[11];
        if (projType == GX_PERSPECTIVE) {
            g_projectionVector[2] = mtxRowMajor[2];
            g_projectionVector[4] = mtxRowMajor[6];
        } else {
            g_projectionVector[2] = mtxRowMajor[3];
            g_projectionVector[4] = mtxRowMajor[7];
        }
    }

    static void UpdateProjectionVectorFromProjV(const float* projV) {
        std::memcpy(g_projectionVector, projV, sizeof(g_projectionVector));
    }

}

// ============================================================================
// Viewport
// ============================================================================

// Viewport and scissor go to aurora in guest EFB coordinates, mapped to the active render target
// exactly once inside gx::map_logical_viewport/map_logical_scissor. A prior VI origin/scale
// transform double-transformed menu viewports and broke 640x480 overscan, so it was removed.
extern "C" void GX__SetViewportJitter_80173378(float l, float t, float w, float h, float nz, float fz, uint32_t f) {
    g_viewportState[0]=l; g_viewportState[1]=t; g_viewportState[2]=w; g_viewportState[3]=h; g_viewportState[4]=nz; g_viewportState[5]=fz;
    GX_HLE_HOST_CALL(GXSetViewportJitter(l, t, w, h, nz, fz, f));
}
#if 0  // SCOOBY: GXSetViewportJitter: name not in Scooby
PPC_NATIVE_OVERRIDE_VOID(8000123C, GX__SetViewportJitter_80173378, (float l, float t, float w, float h, float nz, float fz, uint32_t f), (l, t, w, h, nz, fz, f));
#endif

extern "C" void GX__SetViewport_801733b4(float l, float t, float w, float h, float nz, float fz) {
    { static float last[4] = {-1, -1, -1, -1}; static int n = 0;
      if ((l != last[0] || t != last[1] || w != last[2] || h != last[3]) && n++ < 12) RT_LOGF(RT_TAG_GX, "[mode] GXSetViewport %.1f %.1f %.1f %.1f\n", l, t, w, h);
      last[0] = l; last[1] = t; last[2] = w; last[3] = h; }
    g_viewportState[0]=l; g_viewportState[1]=t; g_viewportState[2]=w; g_viewportState[3]=h; g_viewportState[4]=nz; g_viewportState[5]=fz;
    GX_HLE_HOST_CALL(GXSetViewport(l, t, w, h, nz, fz));
}
PPC_NATIVE_OVERRIDE_VOID(80001240, GX__SetViewport_801733b4, (float l, float t, float w, float h, float nz, float fz), (l, t, w, h, nz, fz));

extern "C" void GX__GetViewportv_801733e0(uint32_t oa) {
    // EGG::StateGX::GXSetViewport (0x802418D0) reads the current viewport unconditionally, and
    // every offscreen bake reaches it via its clear pass (0x802D1900) before building its own
    // projection, so arming the frustum-scale bypass here always beats the bake, including
    // RaceScene::createSubsystems's frame-boundary-less ones. Gated to one walk per GX frame to
    // skip the cross-TU call on repeats, while the first viewport read of each frame stays unthrottled.
    static int lastBypassFrame = -1;
    if (lastBypassFrame != g_gxFrameCount) {
        lastBypassFrame = g_gxFrameCount;
#if !defined(__WIIU__)
        AssertMkwOffscreenScreenBypass();
#endif
    }
    if (!oa) return; for(int i=0; i<6; ++i) WriteGuestFloat(oa + i*4, g_viewportState[i]);
}
#if 0  // SCOOBY: GXGetViewportv: name not in Scooby
PPC_NATIVE_OVERRIDE_VOID(80001244, GX__GetViewportv_801733e0, (uint32_t oa), (oa));
#endif

extern "C" void GX__SetZScaleOffset_80173400(float s, float o) {
    GX_HLE_HOST_CALL(GXSetZScaleOffset(s, o));
    try {
        const uint32_t gd = Memory::Read32(kGXDataPtrAddr);
        if (gd) {
            constexpr float kZ24Scale = 16777215.0f;
            Memory::WriteFloat32(gd + 0x55Cu, kZ24Scale * o);
            Memory::WriteFloat32(gd + 0x560u, 1.0f + kZ24Scale * s);
            Memory::Write32(gd + 0x5FCu, Memory::Read32(gd + 0x5FCu) | 0x10000000u);
        }
    } catch (...) {}
}
#if 0  // NSMBW: GXSetZScaleOffset is not linked into NSMBW (was MKW-only)
#if 0  // SPM: 0x80173400: no NSMBW symbol at this address
PPC_NATIVE_OVERRIDE_VOID(80001248, GX__SetZScaleOffset_80173400, (float s, float o), (s, o));
#endif
#endif

extern "C" void GX__SetScissorBoxOffset_801734e0(int32_t xo, int32_t yo) {
    GX_HLE_HOST_CALL(GXSetScissorBoxOffset(xo, yo));
    try {
        const uint32_t gd = Memory::Read32(kGXDataPtrAddr);
        if (gd) Memory::Write16(gd + 2, 0);
    } catch (...) {}
}
PPC_NATIVE_OVERRIDE_VOID(80102AB4, GX__SetScissorBoxOffset_801734e0, (int32_t xo, int32_t yo), (xo, yo));

// ============================================================================
// Scissor
// ============================================================================

static void SetScissorHost(uint32_t l, uint32_t t, uint32_t w, uint32_t h) {
    g_scissorLeft=(int32_t)l; g_scissorTop=(int32_t)t; g_scissorWidth=(int32_t)w; g_scissorHeight=(int32_t)h;
}
extern "C" void GX__SetScissor_80173430(uint32_t l, uint32_t t, uint32_t w, uint32_t h) {
    { static uint64_t last = ~0ull; static int n = 0; const uint64_t k = (uint64_t(l)<<48)|(uint64_t(t)<<32)|(uint64_t(w)<<16)|h;
      if (k != last && n++ < 12) RT_LOGF(RT_TAG_GX, "[mode] GXSetScissor %u %u %u %u\n", l, t, w, h); last = k; }
    GxQueue::Deferred<&SetScissorHost>::Call(l, t, w, h);
    try { uint32_t gd=Memory::Read32(kGXDataPtrAddr); if(gd){
        uint32_t r148=Memory::Read32(gd+0x148), r14c=Memory::Read32(gd+0x14c);
        uint32_t sx=(int32_t)l+0x156, sy=(int32_t)t+0x156, ex=sx+(int32_t)w-1, ey=sy+(int32_t)h-1;
        Memory::Write32(gd+0x148, ((sx<<12)&0x7ff000u)|(sy&0x7ffu)|(r148&0xff800800u));
        Memory::Write32(gd+0x14c, ((ex<<12)&0x7ff000u)|(ey&0x7ffu)|(r14c&0xff800800u));
        Memory::Write16(gd+2, 0);
    } } catch(...) {}
    // No viewport replay here: aurora recomputes viewport and scissor together
    // on every scissor change (set_logical_scissor -> apply_logical_render_state),
    // so re-issuing the current viewport would be duplicate work.
    GX_HLE_HOST_CALL(GXSetScissor(l, t, w, h));
}
PPC_NATIVE_OVERRIDE_VOID(80102A04, GX__SetScissor_80173430, (uint32_t l, uint32_t t, uint32_t w, uint32_t h), (l, t, w, h));

// ============================================================================
// Projection
// ============================================================================

extern "C" void GX__SetProjection_8017301c(uint32_t ma, uint32_t pt) {
    const uint32_t* raw=(const uint32_t*)GuestToHostPtr(ma, 64); float m[16];
    SwapBeF32ArrayToHost(raw, m, 16);
    {  // diagnostic (band): first distinct projections, x and y rows
        static int n = 0; static float last[8] = {};
        if ((m[0] != last[0] || m[2] != last[2] || m[5] != last[5] || m[6] != last[6] || m[7] != last[7]) && n++ < 10) {
            RT_LOGF(RT_TAG_GX, "[band] GXSetProjection type %u x[%.4f %.4f %.4f %.4f] y[%.4f %.4f %.4f %.4f]\n", pt,
                    m[0], m[1], m[2], m[3], m[4], m[5], m[6], m[7]);
            std::memcpy(last, m, sizeof(last));
        }
    }
    // NSMBW_LOG_ORTHO: each distinct orthographic projection's extent (finding the 2D layer's), and
    // each perspective one's aspect (x scale against y scale).
    static const bool logOrtho = std::getenv("NSMBW_LOG_ORTHO") != nullptr;
    if (logOrtho && pt == GX_PERSPECTIVE && m[0] != 0.f) {
        static std::vector<int> seenAspects;
        const int key = static_cast<int>(m[5] / m[0] * 1000.f);
        if (std::find(seenAspects.begin(), seenAspects.end(), key) == seenAspects.end() && seenAspects.size() < 32) {
            seenAspects.push_back(key);
            const CpuContext* cpu = TryGetCpuContext();
            uint32_t back = 0, ra = 0;
            if (cpu != nullptr && Memory::TryRead32(cpu->gpr[1], back) && back != 0) {
                Memory::TryRead32(back + 4, ra);
            }
            std::fprintf(stderr, "[gx] perspective aspect %.3f lr %08X %08X\n", m[5] / m[0], cpu ? cpu->lr : 0, ra);
        }
    }
    if (logOrtho && pt == GX_ORTHOGRAPHIC && m[0] != 0.f && m[5] != 0.f) {
        static std::vector<std::pair<int, int>> seen;
        const std::pair<int, int> key{static_cast<int>(2.f / m[0]), static_cast<int>(2.f / m[5])};
        if (std::find(seen.begin(), seen.end(), key) == seen.end() && seen.size() < 64) {
            seen.push_back(key);
            char chain[96] = {};
            if (const CpuContext* cpu = TryGetCpuContext()) {
                uint32_t sp = cpu->gpr[1];
                int len = std::snprintf(chain, sizeof(chain), "lr %08X", cpu->lr);
                for (int depth = 0; depth < 5 && sp != 0 && len < 80; ++depth) {
                    uint32_t back = 0, ra = 0;
                    if (!Memory::TryRead32(sp, back) || back == 0 || !Memory::TryRead32(back + 4, ra)) {
                        break;
                    }
                    len += std::snprintf(chain + len, sizeof(chain) - len, " %08X", ra);
                    sp = back;
                }
            }
            std::fprintf(stderr, "[gx] ortho %d x %d (offset %.1f, %.1f) %s\n", key.first, key.second, -m[3] / m[0],
                         -m[7] / m[5], chain);
        }
    }
    if (SpmDumpFrame()) {
        const CpuContext* c = TryGetCpuContext();
        RT_LOGF(RT_TAG_GX, "[drawdump] setproj type %u m0 %.4f m5 %.4f m2 %.4f m6 %.4f m10 %.4f m11 %.4f m14 %.4f lr %08X\n", pt, m[0], m[5], m[2], m[6], m[10], m[11], m[14], c ? c->lr : 0);
    }
    GX_HLE_HOST_CALL(GXSetProjection((float (*)[4])m, (GXProjectionType)pt));
    UpdateProjectionVectorFromMatrix(m, (GXProjectionType)pt);
}
PPC_NATIVE_OVERRIDE_VOID(80001254, GX__SetProjection_8017301c, (uint32_t ma, uint32_t pt), (ma, pt));

extern "C" void GX__SetProjectionv_80173080(uint32_t pa) {
    const uint32_t* raw=(const uint32_t*)GuestToHostPtr(pa, 28); float v[7];
    SwapBeF32ArrayToHost(raw, v, 7);
    GXProjectionType pt=(v[0]!=0.f)?GX_ORTHOGRAPHIC:GX_PERSPECTIVE;
    static const bool logOrthoV = std::getenv("NSMBW_LOG_ORTHO") != nullptr;
    if (logOrthoV && pt == GX_PERSPECTIVE && v[1] != 0.f) {
        static std::vector<int> seenAspects;
        const int key = static_cast<int>(v[3] / v[1] * 1000.f);
        if (std::find(seenAspects.begin(), seenAspects.end(), key) == seenAspects.end() && seenAspects.size() < 32) {
            seenAspects.push_back(key);
            const CpuContext* cpu = TryGetCpuContext();
            uint32_t chainSp = cpu ? cpu->gpr[1] : 0, ras[4] = {};
            for (int d = 0; d < 4 && chainSp != 0; ++d) {
                uint32_t back = 0;
                if (!Memory::TryRead32(chainSp, back) || back == 0) break;
                Memory::TryRead32(back + 4, ras[d]);
                chainSp = back;
            }
            std::fprintf(stderr, "[gx] perspective aspect %.3f lr %08X %08X %08X %08X %08X\n", v[3] / v[1],
                         cpu ? cpu->lr : 0, ras[0], ras[1], ras[2], ras[3]);
        }
    }
    if (logOrthoV && pt == GX_ORTHOGRAPHIC && v[1] != 0.f && v[3] != 0.f) {
        static std::vector<std::pair<int, int>> seen;
        const std::pair<int, int> key{static_cast<int>(2.f / v[1]), static_cast<int>(2.f / v[3])};
        if (std::find(seen.begin(), seen.end(), key) == seen.end() && seen.size() < 64) {
            seen.push_back(key);
            char chain[96] = {};
            if (const CpuContext* cpu = TryGetCpuContext()) {
                uint32_t sp = cpu->gpr[1];
                int len = std::snprintf(chain, sizeof(chain), "lr %08X", cpu->lr);
                for (int depth = 0; depth < 5 && sp != 0 && len < 80; ++depth) {
                    uint32_t back = 0, ra = 0;
                    if (!Memory::TryRead32(sp, back) || back == 0 || !Memory::TryRead32(back + 4, ra)) {
                        break;
                    }
                    len += std::snprintf(chain + len, sizeof(chain) - len, " %08X", ra);
                    sp = back;
                }
            }
            std::fprintf(stderr, "[gx] orthov %d x %d (offset %.1f, %.1f) %s\n", key.first, key.second,
                         -v[2] / v[1], -v[4] / v[3], chain);
        }
    }
    float m[16]={0.f}; m[0]=v[1]; m[5]=v[3]; m[10]=v[5]; m[11]=v[6];
    if(pt==GX_PERSPECTIVE){ m[2]=v[2]; m[6]=v[4]; m[14]=-1.f; } else { m[3]=v[2]; m[7]=v[4]; m[15]=1.f; }
    if (SpmDumpFrame()) RT_LOGF(RT_TAG_GX, "[drawdump] setprojv type %d %.4f %.4f %.4f %.4f %.4f %.4f\n", pt == GX_ORTHOGRAPHIC ? 1 : 0, v[1], v[2], v[3], v[4], v[5], v[6]);
    GX_HLE_HOST_CALL(GXSetProjection((float (*)[4])m, pt));
    UpdateProjectionVectorFromProjV(v);
}
PPC_NATIVE_OVERRIDE_VOID(80001258, GX__SetProjectionv_80173080, (uint32_t pa), (pa));

extern "C" void GX__GetProjectionv_801730cc(uint32_t pa) {
    uint8_t* out = static_cast<uint8_t*>(GuestToHostPtr(pa, 28));
    for (int i = 0; i < 7; ++i) {
        BigEndian::WriteFloat32(out + i * sizeof(float), g_projectionVector[i]);
    }
}
PPC_NATIVE_OVERRIDE_VOID(8000125c, GX__GetProjectionv_801730cc, (uint32_t pa), (pa));

// ============================================================================
// Matrix Loading
// ============================================================================

// SPM paper characters: animPoseDisp_MakeExtTexture draws a pose, reads the GX bounding box of the pixels
// it touched and copies that rectangle of the EFB into the character's texture. Aurora draws on the GPU
// and never computes the box, so it read back empty and every character texture was 0x0 (invisible).
// The box is computed here instead from the positions submitted between GXClearBoundingBox and
// GXReadBoundingBox, transformed exactly like XF does: position matrix, projection, viewport.
// Shadow of XF matrix memory, as the hardware has it: every matrix load (immediate, indexed,
// display list, HLE) lands here, and every vertex reads its matrix from here by row index.
//  - 0x000-0x0FF: position/texture matrices, 4 words per row; matrix id N starts at word N*4.
//  - 0x400-0x45F: normal matrices, 3 words per row; matrix id N starts at word N*3.
// Ids are hardware row ids (0..63), not "slot" numbers, so any index the game uses works.
struct XfMatrixMemory {
    float pos[256 + 12];
    float nrm[96 + 9];
    XfMatrixMemory() : pos(), nrm() {
        for (uint32_t id = 0; id < 64u; id += 3u) {
            pos[id * 4u + 0u] = pos[id * 4u + 5u] = pos[id * 4u + 10u] = 1.0f;
            if (id < 32u) nrm[id * 3u + 0u] = nrm[id * 3u + 4u] = nrm[id * 3u + 8u] = 1.0f;
        }
    }
};
static XfMatrixMemory g_xfMem;
static inline float* PosMtxRow(uint32_t id) { return &g_xfMem.pos[(id & 63u) * 4u]; }
static inline float* NrmMtxRow(uint32_t id) { return &g_xfMem.nrm[(id & 31u) * 3u]; }
static uint32_t g_currentPnMtx = 0;  // row id
#if defined(__WIIU__)
extern "C" volatile uint32_t g_wiiuDiagT[8] __asm__("g_wiiuDiag") __attribute__((weak));
extern void WiiUNativeLogT(const char* format, ...) __asm__("_Z13WiiUNativeLogPKcz") __attribute__((weak));
#endif
static uint32_t g_vertexPnMtx = 0xFFFFFFFFu;  // row id from this vertex's PNMTXIDX, or none
static uint32_t g_lastVertexPnMtx = 0;         // row id used by the vertex being transformed
extern "C" { uint32_t g_wiiuDbgLastPosMtx = 0; }
static bool g_posMtxResolved = false;         // SpmBBoxPosition already picked this vertex's row
static bool g_bboxActive = false;
static int32_t g_bbox[4] = {1023, 0, 1023, 0};  // left, right, top, bottom
namespace {
uint32_t s_wiiuBpScissorTL = (0x156u << 12) | 0x156u;
}

extern "C" void WiiUApplyGXIndexedPositionMatrix(const uint8_t* payload, uint32_t bytes)
{
    if (payload == nullptr || bytes < 48u) return;
    const uint32_t id = g_vertexPnMtx < 64u ? g_vertexPnMtx : g_currentPnMtx;
    float* m = PosMtxRow(id);
    for (uint32_t i = 0; i < 12u; ++i) m[i] = BigEndian::ReadFloat32(payload + i * 4u);
    g_lastVertexPnMtx = id;
    g_vertexPnMtx = 0xFFFFFFFFu;
}

extern "C" void WiiUApplyGXScissorBPRegister(uint32_t reg, uint32_t value)
{
    if (reg == 0x20u) {
        s_wiiuBpScissorTL = value;
        return;
    }
    if (reg != 0x21u) return;
    const int32_t x0 = static_cast<int32_t>((s_wiiuBpScissorTL >> 12) & 0x7FFu) - 0x156;
    const int32_t y0 = static_cast<int32_t>(s_wiiuBpScissorTL & 0x7FFu) - 0x156;
    const int32_t x1 = static_cast<int32_t>((value >> 12) & 0x7FFu) - 0x156;
    const int32_t y1 = static_cast<int32_t>(value & 0x7FFu) - 0x156;
    g_scissorLeft = x0;
    g_scissorTop = y0;
    g_scissorWidth = std::max(0, x1 - x0 + 1);
    g_scissorHeight = std::max(0, y1 - y0 + 1);
}

extern "C" bool WiiUApplyGXLightingXF(uint32_t reg, uint32_t value);  // gx_lighting.cpp
extern "C" uint32_t g_wiiuXfRegWrites[0x60] = {};
extern "C" uint32_t g_wiiuXfRegLast[0x60] = {};
extern "C" uint32_t g_wiiuXfMemWrites[8] = {};  // by address >> 8 for 0x000-0x7FF
extern "C" void WiiUApplyGXTransformXF(uint32_t address, const uint8_t* payload, uint32_t words)
{
    if (payload == nullptr) return;
    if (address < 0x800u) g_wiiuXfMemWrites[address >> 8] += words;
    for (uint32_t i = 0; i < words; ++i) {
        const uint32_t reg = address + i;
        if (reg >= 0x1000u && reg < 0x1060u) {
            ++g_wiiuXfRegWrites[reg - 0x1000u];
            g_wiiuXfRegLast[reg - 0x1000u] = BigEndian::Read32(payload + i * 4u);
        }
    }
    // Normal matrix memory (0x400-0x45F).
    if (address >= 0x400u && address < 0x460u && words <= 0x460u - address) {
        for (uint32_t i = 0; i < words; ++i) g_xfMem.nrm[address - 0x400u + i] = BigEndian::ReadFloat32(payload + i * 4u);
        return;
    }
    if (address < 256u && words <= 256u - address) {
        for (uint32_t i = 0; i < words; ++i) {
            const uint32_t word = address + i;
            const uint32_t matrix = word / 12u;
            const uint32_t component = word % 12u;
            const float value = BigEndian::ReadFloat32(payload + i * 4u);
            g_xfMem.pos[word] = value;
            if (matrix < 10u) continue;

            const uint32_t matrixId = matrix * 3u;
            if (matrixId < 30u || matrixId > 57u) continue;
            const uint32_t remaining = words - i;
            if (component == 0u && remaining >= 8u) {
                const uint32_t components = remaining >= 12u ? 12u : 8u;
                float values[12]{};
                for (uint32_t j = 0; j < components; ++j) {
                    values[j] = BigEndian::ReadFloat32(payload + (i + j) * 4u);
                }
                WiiU::GX2::CaptureTexMatrix(matrixId, values, components);
                i += components - 1u;
            } else {
                WiiU::GX2::CaptureTexMatrixXF(matrixId, component, value);
            }
        }
        return;
    }
    for (uint32_t i = 0; i < words; ++i) {
        const uint32_t reg = address + i;
        const uint32_t value = BigEndian::Read32(payload + i * 4u);
        if (WiiUApplyGXLightingXF(reg, value)) {
            continue;
        }
        if (reg >= 0x0500u && reg < 0x0600u) {
            WiiU::GX2::CapturePostTexMatrixWord(
                reg - 0x0500u, BigEndian::ReadFloat32(payload + i * 4u));
        } else if (reg == 0x1018u) {
            // MATINDEX_A bits 0-5: the current position/normal matrix (GXSetCurrentMtx). The SDK
            // function itself runs as game code, so this register is the only place it is seen.
            g_currentPnMtx = value & 0x3Fu;
            for (uint32_t c = 0; c < 4u; ++c) WiiU::GX2::g_texMatrixIndex[c] = (value >> (6u + c * 6u)) & 0x3fu;
        } else if (reg == 0x1019u) {
            for (uint32_t c = 0; c < 4u; ++c) WiiU::GX2::g_texMatrixIndex[4u + c] = (value >> (c * 6u)) & 0x3fu;
        } else if (reg == 0x1012u) {
            WiiU::GX2::g_dualTexTransEnabled = (value & 1u) != 0;
        } else if (reg == 0x103fu) {
            WiiU::GX2::g_numTexGens = std::min(value & 0x0fu, WiiU::GX2::kMaxNativeTexGens);
        } else if (reg >= 0x1040u && reg < 0x1048u) {
            WiiU::GX2::CaptureTexGenXF(reg - 0x1040u, value);
        } else if (reg >= 0x1050u && reg < 0x1058u) {
            WiiU::GX2::CapturePostTexMatrixXF(reg - 0x1050u, value);
        }
    }
    if (address == 0x101Au && words == 6u) {
        float xf[6];
        for (uint32_t i = 0; i < 6u; ++i) xf[i] = BigEndian::ReadFloat32(payload + i * 4u);
        constexpr float kViewportOrigin = 342.0f;
        constexpr float kDepthScale = 16777215.0f;
        g_viewportState[0] = xf[3] - xf[0] - kViewportOrigin;
        g_viewportState[1] = xf[4] + xf[1] - kViewportOrigin;
        g_viewportState[2] = xf[0] * 2.0f;
        g_viewportState[3] = -xf[1] * 2.0f;
        g_viewportState[4] = (xf[5] - xf[2]) / kDepthScale;
        g_viewportState[5] = xf[5] / kDepthScale;
        return;
    }
    if (address == 0x1020u && words == 7u) {
        for (uint32_t i = 0; i < 6u; ++i) g_projectionVector[i + 1u] = BigEndian::ReadFloat32(payload + i * 4u);
        g_projectionVector[0] = static_cast<float>(BigEndian::Read32(payload + 24u));
    }
}


void SpmBBoxClear() { g_bboxActive = true; g_bbox[0] = 1023; g_bbox[1] = 0; g_bbox[2] = 1023; g_bbox[3] = 0; }
static uint32_t g_bboxLastReadFrame = 0xFFFF0000u;
void SpmBBoxRead(uint16_t& l, uint16_t& t, uint16_t& r, uint16_t& b) {
#if defined(__WIIU__)
    g_bboxLastReadFrame = g_wiiuDiagT ? g_wiiuDiagT[4] : 0u;
#endif
    l = static_cast<uint16_t>(g_bbox[0]); r = static_cast<uint16_t>(g_bbox[1]);
    t = static_cast<uint16_t>(g_bbox[2]); b = static_cast<uint16_t>(g_bbox[3]);
}
void SpmBBoxVertexMatrix(uint32_t index) { g_vertexPnMtx = index & 63u; }
extern "C" void WiiUGetGXViewport(float out[6]) {
    std::memcpy(out, g_viewportState, sizeof(g_viewportState));
}

extern "C" void WiiUGetGXScissor(int32_t out[4]) {
    out[0] = g_scissorLeft;
    out[1] = g_scissorTop;
    out[2] = g_scissorWidth;
    out[3] = g_scissorHeight;
}

extern "C" void WiiUTransformGXViewPosition(float x, float y, float z, float out[3]) {
    // Every position goes through here first. Paths that did not resolve this vertex's matrix
    // through SpmBBoxPosition (immediate-mode GXPosition*, HLE fast paths) must not inherit the
    // previous draw's row: resolve it now from PNMTXIDX or the current matrix.
    if (!g_posMtxResolved) {
        g_lastVertexPnMtx = g_vertexPnMtx < 64u ? g_vertexPnMtx : g_currentPnMtx;
        g_vertexPnMtx = 0xFFFFFFFFu;
    }
    g_posMtxResolved = false;
    g_wiiuDbgLastPosMtx = g_lastVertexPnMtx;
    const float* m = PosMtxRow(g_lastVertexPnMtx);
    out[0] = m[0] * x + m[1] * y + m[2] * z + m[3];
    out[1] = m[4] * x + m[5] * y + m[6] * z + m[7];
    out[2] = m[8] * x + m[9] * y + m[10] * z + m[11];
}

// 16:9 (Wii U): the game's screen cameras get a view window 16/9 wider (WiiUCameraSetViewWindow) so its
// culling covers the wide picture; their perspective projections are squeezed back horizontally by
// g_wiiuPerspSqueeze. Only projections that wide (x/y > 1.6) are squeezed: 4:3 and square views are not.
#if defined(__WIIU__)
extern "C" float g_wiiuPerspSqueeze;
static inline float XSqueeze(const float* pv) {
    return (pv[0] == 0.0f && pv[1] != 0.0f && std::fabs(pv[3] / pv[1]) > 1.6f) ? g_wiiuPerspSqueeze : 1.0f;
}
#else
static inline float XSqueeze(const float*) { return 1.0f; }
#endif

extern "C" void WiiUTransformGXPosition(float x, float y, float z, float out[4]) {
    const float* m = PosMtxRow(g_lastVertexPnMtx);
    const float vx = m[0] * x + m[1] * y + m[2] * z + m[3];
    const float vy = m[4] * x + m[5] * y + m[6] * z + m[7];
    const float vz = m[8] * x + m[9] * y + m[10] * z + m[11];
    const float* pv = g_projectionVector;
    if (pv[0] == 0.0f) {
        const float sq = XSqueeze(pv);
        out[0] = (pv[1] * vx + pv[2] * vz) * sq;
        out[1] = pv[3] * vy + pv[4] * vz;
        out[2] = pv[5] * vz + pv[6];
        out[3] = -vz;
    } else {
        out[0] = pv[1] * vx + pv[2];
        out[1] = pv[3] * vy + pv[4];
        out[2] = pv[5] * vz + pv[6];
        out[3] = 1.0f;
    }
}

// Vertex cache hit path: transform cached model-space positions (3 floats each) with the current
// position matrix and projection, writing clip-space xyzw at `out` every `strideFloats` floats.
extern "C" void WiiUTransformGXPositionsCurrent(const float* raw, float* out, uint32_t strideFloats, uint32_t count) {
    g_vertexPnMtx = 0xFFFFFFFFu;
    g_lastVertexPnMtx = g_currentPnMtx;
    g_posMtxResolved = false;
    const float* m = PosMtxRow(g_currentPnMtx);
    const float m0 = m[0], m1 = m[1], m2 = m[2], m3 = m[3], m4 = m[4], m5 = m[5], m6 = m[6], m7 = m[7];
    const float m8 = m[8], m9 = m[9], m10 = m[10], m11 = m[11];
    const float* pv = g_projectionVector;
    const bool perspective = pv[0] == 0.0f;
    const float sq = perspective ? XSqueeze(pv) : 1.0f;
    const float p1 = pv[1] * sq, p2 = pv[2] * sq, p3 = pv[3], p4 = pv[4], p5 = pv[5], p6 = pv[6];
    for (uint32_t i = 0; i < count; ++i, raw += 3, out += strideFloats) {
        const float x = raw[0], y = raw[1], z = raw[2];
        const float vx = m0 * x + m1 * y + m2 * z + m3;
        const float vy = m4 * x + m5 * y + m6 * z + m7;
        const float vz = m8 * x + m9 * y + m10 * z + m11;
        if (perspective) {
            out[0] = p1 * vx + p2 * vz; out[1] = p3 * vy + p4 * vz; out[2] = p5 * vz + p6; out[3] = -vz;
        } else {
            out[0] = p1 * vx + p2; out[1] = p3 * vy + p4; out[2] = p5 * vz + p6; out[3] = 1.0f;
        }
        if (g_bboxActive) {
            const float cw = out[3];
            if (perspective && cw <= 1e-6f) continue;
            const float sx = g_viewportState[0] + (out[0] / cw + 1.0f) * 0.5f * g_viewportState[2];
            const float sy = g_viewportState[1] + (1.0f - out[1] / cw) * 0.5f * g_viewportState[3];
            if (!(sx == sx) || !(sy == sy)) continue;
            const int32_t ix = std::clamp(static_cast<int32_t>(sx), 0, 1023);
            const int32_t iy = std::clamp(static_cast<int32_t>(sy), 0, 1023);
            g_bbox[0] = std::min(g_bbox[0], ix); g_bbox[1] = std::max(g_bbox[1], ix);
            g_bbox[2] = std::min(g_bbox[2], iy); g_bbox[3] = std::max(g_bbox[3], iy);
        }
    }
}
extern "C" bool WiiUGXBBoxActive() { return g_bboxActive; }

// GPU-transform path of the vertex cache: the current position matrix and projection as one
// row-major 4x4 clip matrix (row w is (0, 0, 0, 1) for an orthographic projection). False while
// the game reads the software bounding box (that needs every vertex on the CPU).
extern "C" bool WiiUGetGXClipMatrix(float out[16]) {
#if defined(__WIIU__)
    const uint32_t frame = g_wiiuDiagT ? g_wiiuDiagT[4] : 0u;
    if (g_bboxActive && frame - g_bboxLastReadFrame < 120u) return false;
#endif
    const float* pv = g_projectionVector;
    g_vertexPnMtx = 0xFFFFFFFFu;
    g_lastVertexPnMtx = g_currentPnMtx;
    g_posMtxResolved = false;
    const float* m = PosMtxRow(g_currentPnMtx);
    if (pv[0] != 0.0f) {  // orthographic: P = [p1 0 0 p2; 0 p3 0 p4; 0 0 p5 p6; 0 0 0 1]
        for (int c = 0; c < 4; ++c) {
            const float r3 = c == 3 ? 1.0f : 0.0f;
            out[c]      = pv[1] * m[c] + pv[2] * r3;
            out[4 + c]  = pv[3] * m[4 + c] + pv[4] * r3;
            out[8 + c]  = pv[5] * m[8 + c] + pv[6] * r3;
            out[12 + c] = r3;
        }
        return true;
    }
    // P = [p1 0 p2 0; 0 p3 p4 0; 0 0 p5 p6; 0 0 -1 0], M = [m0..m11; 0 0 0 1]
    const float sq = XSqueeze(pv);
    for (int c = 0; c < 4; ++c) {
        const float r0 = m[c], r1 = m[4 + c], r2 = m[8 + c], r3 = c == 3 ? 1.0f : 0.0f;
        out[c]      = (pv[1] * r0 + pv[2] * r2) * sq;
        out[4 + c]  = pv[3] * r1 + pv[4] * r2;
        out[8 + c]  = pv[5] * r2 + pv[6] * r3;
        out[12 + c] = -r2;
    }
    return true;
}
extern "C" void WiiUGetGXCurrentPosMtx(float out[12]) { std::memcpy(out, PosMtxRow(g_currentPnMtx), 12 * sizeof(float)); }

extern "C" void WiiUTransformGXNormal(float x, float y, float z, float out[3]) {
    const float* m = NrmMtxRow(g_lastVertexPnMtx);
    out[0] = m[0] * x + m[1] * y + m[2] * z;
    out[1] = m[3] * x + m[4] * y + m[5] * z;
    out[2] = m[6] * x + m[7] * y + m[8] * z;
}

void SpmBBoxPosition(const float* p, int count) {
    if (SpmDumpFrame()) {
        static int n = 0;
        if (n++ < 80) {
            const float* m = PosMtxRow(g_currentPnMtx);
            const float x = p[0], y = p[1], z = count > 2 ? p[2] : 0.0f;
            const float vx = m[0] * x + m[1] * y + m[2] * z + m[3];
            const float vy = m[4] * x + m[5] * y + m[6] * z + m[7];
            const float vz = m[8] * x + m[9] * y + m[10] * z + m[11];
            RT_LOGF(RT_TAG_GX, "[drawdump] pos %.2f %.2f %.2f -> view %.2f %.2f %.2f mtx%u proj%.0f vp %.0f %.0f %.0f %.0f\n", x, y, z, vx, vy, vz,
                    g_currentPnMtx, g_projectionVector[0], g_viewportState[0], g_viewportState[1], g_viewportState[2], g_viewportState[3]);
        }
    }
    const uint32_t id = g_vertexPnMtx < 64u ? g_vertexPnMtx : g_currentPnMtx;
    g_vertexPnMtx = 0xFFFFFFFFu;
    g_lastVertexPnMtx = id;
    g_posMtxResolved = true;
    if (!g_bboxActive) return;
    const float* m = PosMtxRow(id);
    const float x = p[0], y = p[1], z = count > 2 ? p[2] : 0.0f;
    const float vx = m[0] * x + m[1] * y + m[2] * z + m[3];
    const float vy = m[4] * x + m[5] * y + m[6] * z + m[7];
    const float vz = m[8] * x + m[9] * y + m[10] * z + m[11];
    const float* pv = g_projectionVector;
    float cx, cy, w;
    if (pv[0] == 0.0f) {  // perspective
        cx = pv[1] * vx + pv[2] * vz; cy = pv[3] * vy + pv[4] * vz; w = -vz;
        if (w <= 1e-6f) return;
    } else {
        cx = pv[1] * vx + pv[2]; cy = pv[3] * vy + pv[4]; w = 1.0f;
    }
    const float sx = g_viewportState[0] + (cx / w + 1.0f) * 0.5f * g_viewportState[2];
    const float sy = g_viewportState[1] + (1.0f - cy / w) * 0.5f * g_viewportState[3];
    if (!(sx == sx) || !(sy == sy)) return;  // NaN
    const int32_t ix = std::clamp(static_cast<int32_t>(sx), 0, 1023);
    const int32_t iy = std::clamp(static_cast<int32_t>(sy), 0, 1023);
    g_bbox[0] = std::min(g_bbox[0], ix); g_bbox[1] = std::max(g_bbox[1], ix);
    g_bbox[2] = std::min(g_bbox[2], iy); g_bbox[3] = std::max(g_bbox[3], iy);
}

extern "C" void GX__LoadPosMtxImm_8017310c(uint32_t ma, uint32_t id) {
    const uint32_t* raw=(const uint32_t*)GuestToHostPtr(ma); float m[12];
    SwapBeF32ArrayToHost(raw, m, 12);
    std::memcpy(PosMtxRow(id), m, sizeof(m));
    GX_HLE_HOST_CALL(GXLoadPosMtxImm((float(*)[4])m, id));
}
PPC_NATIVE_OVERRIDE_VOID(80001260, GX__LoadPosMtxImm_8017310c, (uint32_t ma, uint32_t id), (ma, id));

extern "C" void GX__LoadPosMtxIndx_8017315c(uint32_t mi, uint32_t id) {
    const auto& arr=g_hleGxState.vtxArray[GX_POS_MTX_ARRAY];
    if(arr.base==0||arr.stride==0) return;
    const uint32_t* raw=(const uint32_t*)GuestToHostPtr(arr.base+mi*arr.stride, 48);
    if(raw){ float m[12]; SwapBeF32ArrayToHost(raw,m,12); std::memcpy(PosMtxRow(id), m, sizeof(m)); GX_HLE_HOST_CALL(GXLoadPosMtxImm((float(*)[4])m,id)); }
}
#if 0  // SPM: GXLoadPosMtxIndx: name not in SPM
PPC_NATIVE_OVERRIDE_VOID(80001264, GX__LoadPosMtxIndx_8017315c, (uint32_t mi, uint32_t id), (mi, id));
#endif

extern "C" void GX__LoadNrmMtxImm_80173188(uint32_t ma, uint32_t id) {
    const uint32_t* raw=(const uint32_t*)GuestToHostPtr(ma, 48); float m[12];
    SwapBeF32ArrayToHost(raw, m, 12);
#if defined(__WIIU__)
    float* n = NrmMtxRow(id);
    for (uint32_t row = 0; row < 3u; ++row)
        for (uint32_t col = 0; col < 3u; ++col)
            n[row * 3u + col] = m[row * 4u + col];
#endif
    GX_HLE_HOST_CALL(GXLoadNrmMtxImm((float(*)[4])m, id));
}
PPC_NATIVE_OVERRIDE_VOID(80001268, GX__LoadNrmMtxImm_80173188, (uint32_t ma, uint32_t id), (ma, id));

extern "C" void GX__LoadNrmMtxIndx3x3_801731e0(uint32_t mi, uint32_t id) {
    const auto& arr=g_hleGxState.vtxArray[GX_NRM_MTX_ARRAY];
    if(arr.base==0||arr.stride==0) return;
    const uint32_t* raw=(const uint32_t*)GuestToHostPtr(arr.base+mi*arr.stride, 36);
    if(raw){
        float src[9]{};
        float m[12]{};
        SwapBeF32ArrayToHost(raw, src, 9);
        for (uint32_t row = 0; row < 3; ++row) {
            for (uint32_t col = 0; col < 3; ++col) {
                m[row * 4 + col] = src[row * 3 + col];
            }
        }
#if defined(__WIIU__)
        std::memcpy(NrmMtxRow(id), src, sizeof(src));
#endif
        GX_HLE_HOST_CALL(GXLoadNrmMtxImm((float(*)[4])m, id));
    }
}
#if 0  // SPM: GXLoadNrmMtxIndx3x3: name not in SPM
PPC_NATIVE_OVERRIDE_VOID(8000126c, GX__LoadNrmMtxIndx3x3_801731e0, (uint32_t mi, uint32_t id), (mi, id));
#endif

extern "C" void GX__LoadTexMtxImm_80173234(uint32_t ma, uint32_t id, uint32_t t) {
    size_t c=(t==(uint32_t)GX_MTX3x4)?12:8;
    const uint32_t* raw=(const uint32_t*)GuestToHostPtr(ma,c*4); float l[12]={};
    SwapBeF32ArrayToHost(raw,l,c);
#if defined(__WIIU__)
    WiiU::GX2::CaptureTexMatrix(id, l, static_cast<uint32_t>(c));
#endif
    GX_HLE_HOST_CALL(GXLoadTexMtxImm((float (*)[4])l, id, (GXTexMtxType)t));
}
PPC_NATIVE_OVERRIDE_VOID(80001270, GX__LoadTexMtxImm_80173234, (uint32_t ma, uint32_t id, uint32_t t), (ma, id, t));

extern "C" void GX__SetCurrentMtx_80173214(uint32_t id) { g_currentPnMtx = id & 63u; GX_HLE_HOST_CALL(GXSetCurrentMtx(id)); }
// NO100F: the game's own SDK function runs (gxData dirty state is flushed by its __GXSetDirtyState)
// PPC_NATIVE_OVERRIDE_VOID(801029e0, GX__SetCurrentMtx_80173214, (uint32_t id), (id));

