// Minimal Wii U sink for the decoded immediate-mode GX vertex API.
// Positions are forwarded as decoded by the HLE. The GX transform/raster/TEV
// state mapping is a separate required layer before game rendering is accurate.
#include "gx2_renderer.h"
#include "native_log.h"
#include "wiiu/gx2_texgen_state.h"
#include "wiiu/gx2_lighting_state.h"

#include <dolphin/gx/GXEnum.h>
#include <dolphin/gx/GXStruct.h>
#include <dolphin/gx/GXGeometry.h>
#include <dolphin/gx/GXVert.h>

#include <algorithm>
#include <cstdint>
#include <cmath>
#include <vector>
#include <unordered_map>
#include <cstring>
#include <limits>
#include <coreinit/time.h>

extern "C" uint64_t g_wiiuProfTicks[5];
extern "C" uint64_t g_wiiuProfDl[8];
extern "C" uint32_t g_wiiuInDlDraw;  // [0] DL draw ticks, [1] DL verts, [2] EmitVertex ticks, [3] all verts  // gx_copy_wiiu.cpp: [4] = GXBegin..GXEnd minus Draw

extern "C" void WiiUTransformGXPosition(float x, float y, float z, float out[4]);
extern "C" void WiiUTransformGXNormal(float x, float y, float z, float out[3]);
extern "C" void WiiUTransformGXViewPosition(float x, float y, float z, float out[3]);
extern "C" void WiiUTransformGXPositionsCurrent(const float* raw, float* out, uint32_t strideFloats, uint32_t count);
extern "C" bool WiiUGXBBoxActive();
extern "C" bool WiiUGetGXClipMatrix(float out[16]);
extern "C" uint32_t g_wiiuGpuDraws;
extern "C" uint32_t g_wiiuRawReject[4];
extern "C" float g_wiiuPerspSqueeze;
bool WiiUDebugFlag(const char* name) __attribute__((weak));
extern "C" volatile uint32_t g_wiiuDiag[8];

namespace {
using WiiU::GX2Renderer::Vertex;
WiiU::GX2Renderer::VertexBuffer s_vertices;
std::vector<float> s_rawPositions;  // model-space xyz of each emitted vertex (vertex cache)
std::vector<float> s_rawColors;     // vertex colour (before lighting) of each emitted vertex
// Raw mode (WiiUSinkBeginRaw): this draw's vertices keep model-space positions and raw colours and
// are transformed and lit by the vertex shader with s_rawXf.
bool s_rawMode = false;
bool s_rawArmed = false;
float s_rawXf[WiiU::GX2Renderer::kXfFloats];
uint32_t s_gpuTexMask = 0;   // raw draw in progress: coords whose texgen the vertex shader applies
uint32_t s_hashGpuTexMask = 0;  // mask the last WiiUSinkVertexStateHash keyed on
GXPrimitive s_primitive = GX_TRIANGLES;
uint32_t s_expectedVertices = 0;
bool s_inBegin = false;
OSTime s_beginTime = 0;
bool s_hasPosition = false;
float s_position[4] = {0.0f, 0.0f, 0.0f, 1.0f};
float s_modelPosition[3] = {0.0f, 0.0f, 0.0f};
float s_rawPosition[3] = {0.0f, 0.0f, 0.0f};  // model-space position, texgen source GX_TG_POS
float s_color[4] = {1.0f, 1.0f, 1.0f, 1.0f};
float s_normal[3] = {0.0f, 0.0f, 1.0f};
float s_texCoords[8][2]{};
uint8_t s_texMatrixIndices[8]{};
bool s_texMatrixIndexValid[8]{};

float Clamp01(float value) { return std::max(0.0f, std::min(1.0f, value)); }

// Evaluates one GX lighting channel for the given components (RGB or alpha) in one pass:
// the normal is normalised and each light's direction/attenuation computed once per vertex.
void EvaluateLightingChannel(const WiiU::GX2::NativeChannel& channel, uint32_t first,
                             uint32_t count, float* out)
{
    float material[3], illumination[3];
    for (uint32_t c = 0; c < count; ++c) {
        const uint32_t comp = first + c;
        material[c] = channel.materialSource != 0u ? s_color[comp] : channel.material[comp];
    }
    if (!channel.enabled || channel.lightMask == 0u) {
        if (!channel.enabled) {
            for (uint32_t c = 0; c < count; ++c) out[c] = Clamp01(material[c]);
            return;
        }
    }
    for (uint32_t c = 0; c < count; ++c) {
        const uint32_t comp = first + c;
        illumination[c] = channel.ambientSource != 0u ? s_color[comp] : channel.ambient[comp];
    }
    if (channel.lightMask != 0u) {
        float nx = s_normal[0], ny = s_normal[1], nz = s_normal[2];
        const float lengthSquared = nx * nx + ny * ny + nz * nz;
        if (lengthSquared > 0.0f) {
            const float inv = 1.0f / std::sqrt(lengthSquared);
            nx *= inv; ny *= inv; nz *= inv;
        }
        for (uint32_t index = 0; index < WiiU::GX2::g_lights.size(); ++index) {
            if ((channel.lightMask & (1u << index)) == 0u) continue;
            const auto& light = WiiU::GX2::g_lights[index];
            if (!light.valid) continue;
            float lx = light.direction[0], ly = light.direction[1], lz = light.direction[2];
            float attenuation = 1.0f;
            if (channel.attenuationFn != 2u) {
                lx = light.position[0] - s_modelPosition[0];
                ly = light.position[1] - s_modelPosition[1];
                lz = light.position[2] - s_modelPosition[2];
                const float distance = std::sqrt(lx * lx + ly * ly + lz * lz);
                if (distance > 0.0f) { const float inv = 1.0f / distance; lx *= inv; ly *= inv; lz *= inv; }
                const float denominator = light.attnK[0] + light.attnK[1] * distance +
                                          light.attnK[2] * distance * distance;
                if (denominator > 0.0f) attenuation /= denominator;
                const float spot = std::max(0.0f, -(lx * light.direction[0] + ly * light.direction[1] +
                                                    lz * light.direction[2]));
                attenuation *= std::max(0.0f, light.attnA[0] + light.attnA[1] * spot +
                                               light.attnA[2] * spot * spot);
            } else {
                const float lengthSq = lx * lx + ly * ly + lz * lz;
                if (lengthSq > 0.0f) { const float inv = 1.0f / std::sqrt(lengthSq); lx *= inv; ly *= inv; lz *= inv; }
            }
            float diffuse = 1.0f;
            if (channel.diffuseFn != 0u) {
                diffuse = nx * lx + ny * ly + nz * lz;
                if (channel.diffuseFn == 2u) diffuse = std::max(0.0f, diffuse);
            }
            const float factor = diffuse * attenuation;
            for (uint32_t c = 0; c < count; ++c) illumination[c] += light.color[first + c] * factor;
        }
    }
    for (uint32_t c = 0; c < count; ++c) out[c] = Clamp01(material[c] * Clamp01(illumination[c]));
}

void ApplyNativeLighting(float out[4])
{
    EvaluateLightingChannel(WiiU::GX2::g_channels[0], 0u, 3u, out);
    EvaluateLightingChannel(WiiU::GX2::g_channels[2], 3u, 1u, out + 3);
}

// Regular texgens from TEX0..TEX7 through an S/T (or STQ without projection) texture matrix and no
// post-transform: the vertex shader applies the matrix (rows in FillGpuXf), so the vertex cache
// keeps raw coordinates and scrolling textures do not re-convert their vertices every frame.
uint32_t GpuTexGenMask()
{
    static const bool off = WiiUDebugFlag && WiiUDebugFlag("no_gpu_texmtx");
    if (off) return 0;
    uint32_t mask = 0;
    const uint32_t numTexGens = std::min(WiiU::GX2::g_numTexGens, WiiU::GX2::kMaxNativeTexGens);
    for (uint32_t coord = 0; coord < numTexGens; ++coord) {
        const auto& gen = WiiU::GX2::g_texGens[coord];
        if (!gen.valid || gen.type != 0u || gen.sourceRow < 5u || gen.sourceRow > 12u || gen.projection != 0u) continue;
        if (WiiU::GX2::g_dualTexTransEnabled && WiiU::GX2::g_postTexMatrices[coord].valid) continue;
        mask |= 1u << coord;
    }
    return mask;
}

// Two (s, t, 1, 0) rows per coord: the texture matrix for shader coords, identity otherwise.
void FillTexRows(float* rows, uint32_t mask)
{
    for (uint32_t coord = 0; coord < 8u; ++coord) {
        float* r = rows + coord * 8u;
        r[0] = 1; r[1] = 0; r[2] = 0; r[3] = 0; r[4] = 0; r[5] = 1; r[6] = 0; r[7] = 0;
        if (!(mask & (1u << coord))) continue;
        const uint32_t id = WiiU::GX2::g_texMatrixIndex[coord];
        if (id >= WiiU::GX2::g_texMatrices.size()) continue;
        const auto& m = WiiU::GX2::g_texMatrices[id];
        if (!m.valid || (m.components != 8u && m.components != 12u)) continue;
        for (uint32_t row = 0; row < 2u; ++row) {
            const float* v = &m.values[row * 4u];
            r[row * 4u + 0] = v[0];
            r[row * 4u + 1] = v[1];
            r[row * 4u + 2] = v[2] + v[3];  // input (s, t, 1, 1)
            r[row * 4u + 3] = 0.0f;
        }
    }
}

void EmitVertexImpl();
void EmitVertex()
{
    // No per-vertex timer: OSGetTime is a system call and sampling it cost more than it measured.
    ++g_wiiuProfDl[3];
    EmitVertexImpl();
}
extern "C" volatile uint32_t g_wiiuProfMode;
void EmitVertexImpl()
{
    if (g_wiiuProfMode & 1u) return;
    Vertex vertex{};
    float transformedNormal[3]{};
    float litColor[4];
    if (s_rawMode) {
        for (int i = 0; i < 4; ++i) litColor[i] = s_color[i];  // lit by the vertex shader
    } else {
        WiiUTransformGXNormal(s_normal[0], s_normal[1], s_normal[2], transformedNormal);
        const float originalNormal[3] = {s_normal[0], s_normal[1], s_normal[2]};
        for (uint32_t i = 0; i < 3u; ++i) s_normal[i] = transformedNormal[i];
        ApplyNativeLighting(litColor);
        for (uint32_t i = 0; i < 3u; ++i) s_normal[i] = originalNormal[i];
    }
    for (int i = 0; i < 4; ++i) {
        vertex.position[i] = s_position[i];
        vertex.color[i] = litColor[i];
    }
    for (int i = 0; i < 3; ++i) vertex.normal[i] = transformedNormal[i];
    for (int coord = 0; coord < 8; ++coord) {
        vertex.texCoords[coord][0] = s_texCoords[coord][0];
        vertex.texCoords[coord][1] = s_texCoords[coord][1];
    }

    // Translate the supported regular GX texgen path into the coordinate slots
    // consumed by TEV/GX2. GXTexCoordGen selects TEX0..TEX7 as source rows 5..12;
    // matrix IDs 30, 33, ... are GX_TEXMTX0, GX_TEXMTX1, ... .
    const uint32_t numTexGens = std::min(WiiU::GX2::g_numTexGens,
                                         WiiU::GX2::kMaxNativeTexGens);
    for (uint32_t coord = 0; coord < numTexGens; ++coord) {
        const auto& gen = WiiU::GX2::g_texGens[coord];
        if (!gen.valid) {
            continue;
        }
        // XF texgen as the hardware does it. Source rows: 0 position, 1 normal, 2 colours,
        // 3/4 binormals, 5..12 TEX0..TEX7. Types: 0 regular (matrix), 1 emboss, 2/3 colour (s=r, t=g).
        if (gen.type == 2u || gen.type == 3u) {
            vertex.texCoords[coord][0] = vertex.color[0];
            vertex.texCoords[coord][1] = vertex.color[1];
            continue;
        }
        if (gen.type == 1u) {
            // Emboss: the shifted coordinate of an earlier texgen. The light-dependent offset is
            // small; using the source coordinate keeps the bump texture aligned instead of garbage.
            const uint32_t from = gen.embossSource < coord ? gen.embossSource : 0u;
            vertex.texCoords[coord][0] = vertex.texCoords[from][0];
            vertex.texCoords[coord][1] = vertex.texCoords[from][1];
            continue;
        }
        if (s_gpuTexMask & (1u << coord)) {  // regular TEXn texgen: the vertex shader applies the matrix
            vertex.texCoords[coord][0] = s_texCoords[gen.sourceRow - 5u][0];
            vertex.texCoords[coord][1] = s_texCoords[gen.sourceRow - 5u][1];
            continue;
        }
        float input[4] = {0.0f, 0.0f, 1.0f, 1.0f};
        switch (gen.sourceRow) {
        case 0u: input[0] = s_rawPosition[0]; input[1] = s_rawPosition[1]; input[2] = s_rawPosition[2]; break;
        case 1u: input[0] = s_normal[0]; input[1] = s_normal[1]; input[2] = s_normal[2]; break;
        case 2u: input[0] = vertex.color[0]; input[1] = vertex.color[1]; input[2] = vertex.color[2]; break;
        case 3u: case 4u: input[0] = s_normal[0]; input[1] = s_normal[1]; input[2] = s_normal[2]; break;
        default:
            if (gen.sourceRow <= 12u) {
                input[0] = s_texCoords[gen.sourceRow - 5u][0];
                input[1] = s_texCoords[gen.sourceRow - 5u][1];
            }
            break;
        }
        if (gen.inputForm == 0u) input[2] = 1.0f;  // AB11
        float generatedS = input[0];
        float generatedT = input[1];
        float generatedQ = 1.0f;

        // The implicit GX matrix for texgen N is GX_TEXMTX0 + 3*N. Preserve
        // identity behavior when the guest has not loaded that matrix yet.
        const uint32_t matrixId = s_texMatrixIndexValid[coord]
                                      ? s_texMatrixIndices[coord]
                                      : WiiU::GX2::g_texMatrixIndex[coord];
        if (matrixId < WiiU::GX2::g_texMatrices.size()) {
            const auto& matrix = WiiU::GX2::g_texMatrices[matrixId];
            const bool hasSTMatrix = matrix.components == 8u && gen.projection == 0u;
            const bool hasSTQMatrix = matrix.components == 12u;
            if (matrix.valid && (hasSTMatrix || hasSTQMatrix)) {
                const auto dotRow = [&input, &matrix](uint32_t row) {
                    const uint32_t base = row * 4u;
                    return matrix.values[base] * input[0] +
                           matrix.values[base + 1u] * input[1] +
                           matrix.values[base + 2u] * input[2] +
                           matrix.values[base + 3u] * input[3];
                };
                generatedS = dotRow(0u);
                generatedT = dotRow(1u);
                if (gen.projection != 0u) {
                    generatedQ = dotRow(2u);
                }
            }
        }

        if (WiiU::GX2::g_dualTexTransEnabled) {
            const auto& post = WiiU::GX2::g_postTexMatrices[coord];
            if (post.valid) {
                if (post.normalize) {
                    const float lengthSquared = generatedS * generatedS +
                                                generatedT * generatedT +
                                                generatedQ * generatedQ;
                    if (lengthSquared > 0.0f) {
                        const float inverseLength = 1.0f / std::sqrt(lengthSquared);
                        generatedS *= inverseLength;
                        generatedT *= inverseLength;
                        generatedQ *= inverseLength;
                    }
                }

                const float input[4] = {generatedS, generatedT, generatedQ, 1.0f};
                const uint32_t row0 = post.index & 0x3fu;
                const uint32_t row1 = (row0 + 1u) & 0x3fu;
                const uint32_t row2 = (row0 + 2u) & 0x3fu;
                const auto dotPostRow = [&input](uint32_t row) {
                    const auto& values = WiiU::GX2::g_postTexMatrixRows[row];
                    return values[0] * input[0] + values[1] * input[1] +
                           values[2] * input[2] + values[3] * input[3];
                };
                generatedS = dotPostRow(row0);
                generatedT = dotPostRow(row1);
                generatedQ = dotPostRow(row2);
            }
        }

        if (generatedQ != 0.0f) {
            generatedS /= generatedQ;
            generatedT /= generatedQ;
        }
        vertex.texCoords[coord][0] = generatedS;
        vertex.texCoords[coord][1] = generatedT;
    }
    s_vertices.push_back(vertex);
    s_rawPositions.push_back(s_rawPosition[0]);
    s_rawPositions.push_back(s_rawPosition[1]);
    s_rawPositions.push_back(s_rawPosition[2]);
    for (int i = 0; i < 4; ++i) s_rawColors.push_back(s_color[i]);
}

extern "C" uint32_t g_wiiuDbgLastPosMtx;
extern "C" { float g_wiiuDbgRaw[12][4]; }
void SetPosition(float x, float y, float z, float w = 1.0f)
{
    if (!s_inBegin) return;
    if (s_hasPosition) {
        EmitVertex();
    }
    s_rawPosition[0] = x; s_rawPosition[1] = y; s_rawPosition[2] = z;
    if (s_rawMode) {
        s_position[0] = x; s_position[1] = y; s_position[2] = z; s_position[3] = 1.0f;
        s_hasPosition = true;
        return;
    }
    if (!(g_wiiuProfMode & 2u)) WiiUTransformGXViewPosition(x, y, z, s_modelPosition);
    {
        const size_t vi = s_vertices.size();
        if (vi < 12u) {
            g_wiiuDbgRaw[vi][0] = x; g_wiiuDbgRaw[vi][1] = y; g_wiiuDbgRaw[vi][2] = z;
            g_wiiuDbgRaw[vi][3] = static_cast<float>(g_wiiuDbgLastPosMtx);
        }
    }
    float clip[4] = {x, y, z, w};
    if (!(g_wiiuProfMode & 2u)) WiiUTransformGXPosition(x, y, z, clip);
    // Model coordinates beyond 1e15 are never real geometry: they are unset vertex data (often the
    // 0xDEADBEEF register sentinel of the translated code). The GameCube would draw whatever stale
    // value was there; a NaN makes the GPU drop the triangles instead of stretching them across the
    // screen.
    if (!(std::fabs(x) < 1e15f && std::fabs(y) < 1e15f && std::fabs(z) < 1e15f)) {
        const float nan = std::numeric_limits<float>::quiet_NaN();
        clip[0] = clip[1] = clip[2] = clip[3] = nan;
    }
    s_position[0] = clip[0]; s_position[1] = clip[1];
    s_position[2] = clip[2]; s_position[3] = clip[3];
    s_hasPosition = true;
}

void SetColor(uint8_t r, uint8_t g, uint8_t b, uint8_t a)
{
    s_color[0] = r / 255.0f; s_color[1] = g / 255.0f;
    s_color[2] = b / 255.0f; s_color[3] = a / 255.0f;
}

template <typename T> float Scalar(T value) { return static_cast<float>(value); }
} // namespace

// ---------------------------------------------------------------------------------------------
// Vertex cache. Most of a level is static display-list geometry that decodes to the same lit,
// texgen'd vertices every frame; only the position transform depends on the camera. The display
// list decoder hashes a draw's vertex bytes, the sink adds the per-vertex GX state below, and a
// hit replays the stored vertices with one tight position-transform loop. Draws whose vertices
// depend on matrices beyond the position (lit channels, per-vertex matrix indices) are not cached.
namespace {
struct CachedDraw {
    std::vector<Vertex> vertices;
    std::vector<float> raw;
    std::vector<float> rawColor;
    uint32_t lastFrame = 0;
    bool hasBadPositions = false;
    // GPU copy (model-space positions, raw colours, quads expanded) for DrawStatic, or null.
    Vertex* gpu = nullptr;
    uint32_t gpuCount = 0;
    GXPrimitive gpuPrimitive = GX_TRIANGLES;
    uint32_t gpuTexMask = 0;  // coords stored as raw TEXn (texture matrix applied by the shader)
};
void ReleaseGpu(CachedDraw& entry)
{
    WiiU::GX2Renderer::ReleaseStaticVertices(entry.gpu);
    entry.gpu = nullptr;
    entry.gpuCount = 0;
}

std::unordered_map<uint64_t, CachedDraw> s_drawCache;
void ClearDrawCache()
{
    for (auto& kv : s_drawCache) ReleaseGpu(kv.second);
    s_drawCache.clear();
}
uint64_t s_cacheArmedKey = 0;
size_t s_cachedVertexTotal = 0;
constexpr size_t kMaxCachedVertices = 300000;

inline void HashMix(uint64_t& h, uint32_t v) { h = (h ^ v) * 0x100000001B3ull; }
inline void HashFloats(uint64_t& h, const float* f, uint32_t n) {
    for (uint32_t i = 0; i < n; ++i) { uint32_t b; std::memcpy(&b, &f[i], 4); HashMix(h, b); }
}

uint32_t g_cacheDbg[8];  // verts: rearm-erase, mask mismatch, store refused, clears(count), stored, stored no gpu
void StoreCachedDraw(uint64_t key, uint32_t count)
{
    if (count == 0 || s_rawPositions.size() < size_t(count) * 3u) { g_cacheDbg[2] += count; return; }
    if (s_cachedVertexTotal + count > kMaxCachedVertices) {
        // Drop entries not used for a while; if that is not enough, start over.
        const uint32_t now = g_wiiuDiag[4];
        for (auto it = s_drawCache.begin(); it != s_drawCache.end();) {
            if (now - it->second.lastFrame > 4u) { s_cachedVertexTotal -= it->second.vertices.size(); ReleaseGpu(it->second); it = s_drawCache.erase(it); }
            else ++it;
        }
        if (s_cachedVertexTotal + count > kMaxCachedVertices) { ClearDrawCache(); s_cachedVertexTotal = 0; ++g_cacheDbg[3]; }
    }
    CachedDraw& entry = s_drawCache[key];
    s_cachedVertexTotal -= entry.vertices.size();
    entry.vertices.assign(s_vertices.begin(), s_vertices.begin() + count);
    entry.raw.assign(s_rawPositions.begin(), s_rawPositions.begin() + size_t(count) * 3u);
    if (s_rawColors.size() >= size_t(count) * 4u) entry.rawColor.assign(s_rawColors.begin(), s_rawColors.begin() + size_t(count) * 4u);
    else entry.rawColor.clear();
    entry.lastFrame = g_wiiuDiag[4];
    entry.hasBadPositions = false;
    for (float r : entry.raw) if (!(std::fabs(r) < 1e15f)) { entry.hasBadPositions = true; break; }
    s_cachedVertexTotal += count;
    entry.gpuTexMask = s_gpuTexMask;
    ReleaseGpu(entry);
    static const bool noGpu = WiiUDebugFlag && WiiUDebugFlag("no_gpu_transform");
    const bool listLike = s_primitive == GX_TRIANGLES || s_primitive == GX_TRIANGLESTRIP ||
                          s_primitive == GX_TRIANGLEFAN || s_primitive == GX_QUADS;
    if (!noGpu && listLike && !entry.hasBadPositions && entry.rawColor.size() >= size_t(count) * 4u) {
        const bool quads = s_primitive == GX_QUADS;
        const uint32_t gpuCount = quads ? (count / 4u) * 6u : count;
        Vertex* gpu = gpuCount != 0 ? WiiU::GX2Renderer::AllocateStaticVertices(gpuCount) : nullptr;
        if (gpu != nullptr) {
            const auto fill = [&](Vertex& out, uint32_t i) {
                out = entry.vertices[i];
                out.position[0] = entry.raw[i * 3u]; out.position[1] = entry.raw[i * 3u + 1u];
                out.position[2] = entry.raw[i * 3u + 2u]; out.position[3] = 1.0f;
                for (int c = 0; c < 4; ++c) out.color[c] = entry.rawColor[i * 4u + c];
            };
            if (quads) {
                static const uint32_t order[6] = {0, 1, 2, 0, 2, 3};
                for (uint32_t q = 0; q < count / 4u; ++q)
                    for (uint32_t k = 0; k < 6u; ++k) fill(gpu[q * 6u + k], q * 4u + order[k]);
            } else {
                for (uint32_t i = 0; i < count; ++i) fill(gpu[i], i);
            }
            WiiU::GX2Renderer::FinishStaticVertices(gpu, gpuCount);
            entry.gpu = gpu;
            entry.gpuCount = gpuCount;
            entry.gpuPrimitive = quads ? GX_TRIANGLES : s_primitive;
        }
    }
    g_cacheDbg[4] += count;
    if (entry.gpu == nullptr) {
        g_cacheDbg[5] += count;
        static uint32_t logged = 0;
        if (logged < 12) {
            ++logged;
            WiiUNativeLog("cachedbg: stored without gpu copy: prim %u count %u texmask %X bad %d rawColor %u",
                          static_cast<unsigned>(s_primitive), count, s_gpuTexMask, entry.hasBadPositions ? 1 : 0,
                          static_cast<unsigned>(entry.rawColor.size()));
        }
    }
}
} // namespace

// Hash of the GX state that shapes a vertex besides its own data and the position matrix, or 0 when
// the draw cannot be cached.
extern "C" uint64_t g_wiiuStateParts[4] = {};  // channels, texgen setup, tex matrices, post matrices
extern "C" uint64_t WiiUSinkVertexStateHash()
{
    uint64_t hc = 0xCBF29CE484222325ull, hg = hc, hm = hc, hp = hc;
    for (uint32_t c = 0; c < 4u; ++c) {
        const auto& ch = WiiU::GX2::g_channels[c];
        if (ch.enabled && ch.lightMask != 0u) return 0;  // lighting needs the normal/position matrices
        HashMix(hc, (ch.enabled ? 1u : 0u) | (ch.ambientSource << 1) | (ch.materialSource << 2) | (ch.diffuseFn << 3));

    }
    const uint32_t gpuMask = GpuTexGenMask();
    s_hashGpuTexMask = gpuMask;
    HashMix(hg, WiiU::GX2::g_numTexGens);
    HashMix(hg, 0x7E000000u | gpuMask);
    HashMix(hg, WiiU::GX2::g_dualTexTransEnabled ? 1u : 0u);
    const uint32_t numTexGens = std::min(WiiU::GX2::g_numTexGens, WiiU::GX2::kMaxNativeTexGens);
    for (uint32_t coord = 0; coord < numTexGens; ++coord) {
        const auto& gen = WiiU::GX2::g_texGens[coord];
        HashMix(hg, gen.raw);
        HashMix(hg, gen.valid ? 1u : 0u);
        HashMix(hg, gen.embossSource);
        const uint32_t id = WiiU::GX2::g_texMatrixIndex[coord];
        HashMix(hg, id);
        if (gpuMask & (1u << coord)) continue;  // applied by the vertex shader (FillGpuXf)
        {
            static uint32_t seen[48]; static uint32_t nSeen = 0;
            const uint32_t sig = (gen.type << 24) | (gen.sourceRow << 16) | (gen.projection << 12) | (gen.inputForm << 8) |
                                 (id < WiiU::GX2::g_texMatrices.size() ? WiiU::GX2::g_texMatrices[id].components : 0xFFu);
            bool known = false;
            for (uint32_t k = 0; k < nSeen; ++k) known |= seen[k] == sig;
            if (!known && nSeen < 48u) {
                seen[nSeen++] = sig;
                WiiUNativeLog("texgen-cpu: coord %u type %u src %u proj %u form %u comps %u id %u dual %d",
                              coord, gen.type, gen.sourceRow, gen.projection, gen.inputForm, sig & 0xFFu, id,
                              WiiU::GX2::g_dualTexTransEnabled ? 1 : 0);
            }
        }
        if (id < WiiU::GX2::g_texMatrices.size()) {
            const auto& m = WiiU::GX2::g_texMatrices[id];
            HashMix(hm, m.components | (m.valid ? 0x100u : 0u));
            HashFloats(hm, m.values.data(), 12);
        }
        if (WiiU::GX2::g_dualTexTransEnabled) {
            const auto& post = WiiU::GX2::g_postTexMatrices[coord];
            HashMix(hp, post.raw | (post.valid ? 0x10000u : 0u));
            if (post.valid) for (uint32_t r = 0; r < 3u; ++r) HashFloats(hp, WiiU::GX2::g_postTexMatrixRows[(post.index + r) & 0x3fu].data(), 4);
        }
    }
    // Unlit channel colours are re-evaluated on every replay (see ReplayChannelColors), so the
    // register colours stay out of the key - unless a texgen copies the colour into a coordinate.
    for (uint32_t coord = 0; coord < numTexGens; ++coord) {
        const auto& gen = WiiU::GX2::g_texGens[coord];
        if (gen.valid && (gen.type == 2u || gen.type == 3u)) {
            for (uint32_t c = 0; c < 4u; ++c) {
                HashFloats(hc, WiiU::GX2::g_channels[c].ambient.data(), 4);
                HashFloats(hc, WiiU::GX2::g_channels[c].material.data(), 4);
            }
            break;
        }
    }
    g_wiiuStateParts[0] = hc; g_wiiuStateParts[1] = hg; g_wiiuStateParts[2] = hm; g_wiiuStateParts[3] = hp;
    uint64_t h = hc;
    HashMix(h, uint32_t(hg)); HashMix(h, uint32_t(hg >> 32));
    HashMix(h, uint32_t(hm)); HashMix(h, uint32_t(hm >> 32));
    HashMix(h, uint32_t(hp)); HashMix(h, uint32_t(hp >> 32));
    return h | 1u;
}

// Current clip matrix (with the 16:9 squeeze) and colour-channel state as DrawStatic/DrawStream uniforms.
bool FillGpuXf(float* xf)
{
    if (!WiiUGetGXClipMatrix(xf)) return false;
    // Orthographic draws (projected shadows, 2D): the renderer squeezes the matrix for 16:9 as it
    // does the vertices of CPU-transformed draws. ortho_raw_off.flag: transform them on the CPU.
    const bool ortho = xf[12] == 0.0f && xf[13] == 0.0f && xf[14] == 0.0f && xf[15] == 1.0f;
    static const bool noOrtho = WiiUDebugFlag && WiiUDebugFlag("ortho_raw_off");
    if (ortho && noOrtho) return false;
    static const bool wide = !(WiiUDebugFlag && WiiUDebugFlag("aspect_4x3"));
    // Same as ApplyWidescreenToVertices: only orthographic (2D) draws are squeezed; perspective
    // cameras already project for 16:9 (row w = (0, 0, -1, 0) vs (0, 0, 0, 1)).
    static const bool squeezePerspective = WiiUDebugFlag && WiiUDebugFlag("wide_squeeze");
    // Perspective matrices are already squeezed by XSqueeze in gx_transform.cpp.
    if (wide && squeezePerspective && !ortho) for (int c = 0; c < 4; ++c) xf[c] *= 0.75f;
    const auto& rgb = WiiU::GX2::g_channels[0];
    const auto& alpha = WiiU::GX2::g_channels[2];
    for (int c = 0; c < 3; ++c) {
        xf[16 + c] = rgb.material[c];
        xf[20 + c] = rgb.ambient[c];
        xf[24 + c] = rgb.materialSource != 0u ? 1.0f : 0.0f;
        xf[28 + c] = rgb.ambientSource != 0u ? 1.0f : 0.0f;
        xf[32 + c] = rgb.enabled ? 1.0f : 0.0f;
    }
    xf[19] = alpha.material[3];
    xf[23] = alpha.ambient[3];
    xf[27] = alpha.materialSource != 0u ? 1.0f : 0.0f;
    xf[31] = alpha.ambientSource != 0u ? 1.0f : 0.0f;
    xf[35] = alpha.enabled ? 1.0f : 0.0f;
    FillTexRows(xf + 36, GpuTexGenMask());
    return true;
}

// Replays a cached draw if `key` is known; otherwise arms the next GXEnd to store its result.
extern "C" uint64_t g_wiiuProfFine[12];
extern "C" bool WiiUSinkTryCachedDraw(uint64_t key, GXPrimitive primitive, uint16_t vertexCount)
{
    auto it = s_drawCache.find(key);
    if (it == s_drawCache.end()) {
        // Store a draw only the second time its key is seen (within a few frames). Animated
        // geometry hashes differently every frame: storing it (heap copies plus a GPU buffer) cost
        // the console ~20 ms a frame for entries that were never replayed.
        static std::unordered_map<uint64_t, uint32_t> s_seenOnce;
        static const bool storeFirst = WiiUDebugFlag && WiiUDebugFlag("cache_store_first");
        const uint32_t now = g_wiiuDiag[4];
        if (storeFirst) { s_cacheArmedKey = key; return false; }
        if (s_seenOnce.size() > 16384u) s_seenOnce.clear();
        // The second sighting must be in a later frame: a mesh drawn twice in one frame (model and
        // its shadow) is not a sign that it will look the same next frame.
        auto [seen, fresh] = s_seenOnce.try_emplace(key, now);
        s_cacheArmedKey = 0;
        if (!fresh) {
            if (now != seen->second && now - seen->second <= 8u) {
                s_seenOnce.erase(seen);
                s_cacheArmedKey = key;
            } else if (now - seen->second > 8u) {
                seen->second = now;
            }
        }
        return false;
    }
    CachedDraw& entry = it->second;
    entry.lastFrame = g_wiiuDiag[4];
    float xf[WiiU::GX2Renderer::kXfFloats];
    if (entry.gpuTexMask != 0 && entry.gpu == nullptr) {  // CPU replay cannot apply the shader's texgen
        g_cacheDbg[0] += vertexCount;
        s_cachedVertexTotal -= entry.vertices.size();
        s_drawCache.erase(it);
        s_cacheArmedKey = key;
        return false;
    }
    if (entry.gpu != nullptr && FillGpuXf(xf)) {
        WiiU::GX2Renderer::DrawStatic(entry.gpu, entry.gpuCount, entry.gpuPrimitive, xf);
        ++g_wiiuGpuDraws;
        return true;
    }
    const uint32_t count = std::min<uint32_t>(entry.vertices.size(), vertexCount);
    // Only the clip positions change between replays: rewrite them in the stored vertices.
    Vertex* v = entry.vertices.data();
    WiiUTransformGXPositionsCurrent(entry.raw.data(), v->position, sizeof(Vertex) / sizeof(float), count);
    if (entry.hasBadPositions) {
        for (uint32_t i = 0; i < count; ++i) {
            const float* r = &entry.raw[size_t(i) * 3u];
            if (!(std::fabs(r[0]) < 1e15f && std::fabs(r[1]) < 1e15f && std::fabs(r[2]) < 1e15f)) {
                const float nan = std::numeric_limits<float>::quiet_NaN();
                for (float& f : v[i].position) f = nan;
            }
        }
    }
    if (entry.rawColor.size() >= size_t(count) * 4u) {
        const auto& rgb = WiiU::GX2::g_channels[0];
        const auto& alpha = WiiU::GX2::g_channels[2];
        const float* rc = entry.rawColor.data();
        for (uint32_t i = 0; i < count; ++i, rc += 4) {
            float* out = v[i].color;
            for (uint32_t c = 0; c < 3u; ++c) {
                const float mat = rgb.materialSource != 0u ? rc[c] : rgb.material[c];
                out[c] = rgb.enabled ? Clamp01(mat * Clamp01(rgb.ambientSource != 0u ? rc[c] : rgb.ambient[c])) : Clamp01(mat);
            }
            const float mat = alpha.materialSource != 0u ? rc[3] : alpha.material[3];
            out[3] = alpha.enabled ? Clamp01(mat * Clamp01(alpha.ambientSource != 0u ? rc[3] : alpha.ambient[3])) : Clamp01(mat);
        }
    }
    if (count != 0) WiiU::GX2Renderer::Draw(v, count, primitive);
    return true;
}

extern "C" void WiiUSinkCancelCache() { s_cacheArmedKey = 0; }

// Arms raw mode for the next GXBegin..GXEnd when the vertex shader can do this draw's transform
// and colour: lighting off, and no texgen that reads the lit colour.
// The caller guarantees there is no per-vertex matrix index.
extern "C" bool WiiUSinkBeginRaw()
{
    static const bool off = WiiUDebugFlag && WiiUDebugFlag("no_raw_mode");
    if (off) return false;
    for (uint32_t c = 0; c < 4u; ++c) {
        const auto& ch = WiiU::GX2::g_channels[c];
        if (ch.enabled && ch.lightMask != 0u) { g_wiiuRawReject[0] += 1u; return false; }
    }
    const uint32_t numTexGens = std::min(WiiU::GX2::g_numTexGens, WiiU::GX2::kMaxNativeTexGens);
    for (uint32_t coord = 0; coord < numTexGens; ++coord) {
        const auto& gen = WiiU::GX2::g_texGens[coord];
        if (gen.valid && (gen.type == 2u || gen.type == 3u || gen.sourceRow == 2u)) { g_wiiuRawReject[1] += 1u; return false; }
    }
    if (!FillGpuXf(s_rawXf)) { g_wiiuRawReject[2] += 1u; return false; }
    s_rawArmed = true;
    return true;
}

extern "C" void GXEnd();

extern "C" void GXBegin(GXPrimitive primitive, GXVtxFmt, uint16_t vertexCount)
{
    s_rawMode = s_rawArmed;
    s_rawArmed = false;
    s_gpuTexMask = s_rawMode ? GpuTexGenMask() : 0u;
    s_primitive = primitive;
    s_expectedVertices = vertexCount;
    s_vertices.clear();
    // A reused buffer far larger than this draw needs gives its memory back.
    if (s_vertices.capacity() > 2u * vertexCount + 512u) WiiU::GX2Renderer::VertexBuffer().swap(s_vertices);
    s_vertices.reserve(vertexCount);
    s_rawPositions.clear();
    s_rawColors.clear();
    s_hasPosition = false;
    for (bool& valid : s_texMatrixIndexValid) valid = false;
    s_inBegin = true;
    s_beginTime = OSGetTime();
}

extern "C" void GXEnd(void)
{
    if (!s_inBegin) return;
    if (s_hasPosition) {
        EmitVertex();
    }
    g_wiiuProfTicks[4] += static_cast<uint64_t>(OSGetTime() - s_beginTime);
    const uint32_t count = std::min<uint32_t>(s_vertices.size(), s_expectedVertices);
    const OSTime storeStart = OSGetTime();
    if (s_cacheArmedKey != 0 && (s_rawMode ? s_gpuTexMask : 0u) == s_hashGpuTexMask) {
        StoreCachedDraw(s_cacheArmedKey, count);
        s_cacheArmedKey = 0;
    } else if (s_cacheArmedKey != 0) {
        g_cacheDbg[1] += count;
    }
    {
        static uint32_t lastLog = 0;
        const uint32_t f = g_wiiuDiag[4];
        if (f >= lastLog + 300u) {
            lastLog = f;
            WiiUNativeLog("cachedbg: frame %u per frame verts: rearm-erase %u mask-mismatch %u store-refused %u stored %u (no gpu %u) | clears %u | entries %u total %u",
                          f, g_cacheDbg[0] / 300u, g_cacheDbg[1] / 300u, g_cacheDbg[2] / 300u, g_cacheDbg[4] / 300u,
                          g_cacheDbg[5] / 300u, g_cacheDbg[3], static_cast<unsigned>(s_drawCache.size()),
                          static_cast<unsigned>(s_cachedVertexTotal));
            for (auto& v : g_cacheDbg) v = 0;
        }
    }
    const OSTime drawStart = OSGetTime();
    g_wiiuProfFine[8] += static_cast<uint64_t>(drawStart - storeStart);
    if (count != 0) {
        // owned_off.flag: copy the vertices into the command list as before.
        static const bool copy = WiiUDebugFlag && WiiUDebugFlag("owned_off");
        if (!copy) WiiU::GX2Renderer::DrawOwned(s_vertices, count, s_primitive, s_rawMode ? s_rawXf : nullptr);
        else if (s_rawMode) WiiU::GX2Renderer::DrawStream(s_vertices.data(), count, s_primitive, s_rawXf);
        else WiiU::GX2Renderer::Draw(s_vertices.data(), count, s_primitive);
    }
    g_wiiuProfFine[11] += static_cast<uint64_t>(OSGetTime() - drawStart);
    s_rawMode = false;
    s_gpuTexMask = 0;
    s_vertices.clear();
    s_hasPosition = false;
    s_inBegin = false;
}

// Direct raw decode (gx_dl.cpp): the display-list decoder writes a raw draw's vertices straight
// into s_vertices instead of calling GXPosition/GXColor/GXTexCoord per attribute. Only when every
// texgen is applied by the vertex shader (or copies another coordinate), so EmitVertexImpl's raw
// path reduces to copies. texSrc[c] = which current TEXn coordinate lands in vertex coord c.
// color/tex receive the current state and get the last vertex's values back at the end.
static_assert(sizeof(Vertex) == 27 * sizeof(float), "gx_dl.cpp RawDirectVertex mirrors this layout");
// texKind[c]: 0 = copy current TEX texSrc[c]; 2 = copy the finished coordinate texSrc[c] (emboss);
// 1/3/4 = texMat[c] (3x4: (a, b, c, 1) -> S, T, Q, then S/Q, T/Q) applied to TEX texSrc[c] as
// (s, t, 1), to the normal (3) or to the model position (4) as (x, y, z or 1). Coordinates are
// produced in order 0..7, as EmitVertexImpl does. normal receives the current GX normal.
// `coords` receives how many texture coordinates the draw uses; the buffer comes back zeroed.
extern "C" void* WiiUSinkRawColumnsBegin(uint32_t count, uint8_t* texKind, uint8_t* texSrc, float* texMat,
                                         float* color, float* tex, float* normal, uint32_t* coords)
{
    static const bool off = WiiUDebugFlag && WiiUDebugFlag("no_raw_direct");
    static uint32_t stat[4], lastLog;  // direct, not raw/state, colour texgen, cpu texgen (verts)
    if (g_wiiuDiag[4] >= lastLog + 300u) {
        lastLog = g_wiiuDiag[4];
        WiiUNativeLog("rawdirect: per frame verts direct %u notraw %u colortexgen %u unsupported texgen %u",
                      stat[0] / 300u, stat[1] / 300u, stat[2] / 300u, stat[3] / 300u);
        for (auto& v : stat) v = 0;
    }
    if (off || !s_inBegin || !s_rawMode || s_hasPosition || !s_vertices.empty() || count == 0) { stat[1] += count; return nullptr; }
    for (uint32_t c = 0; c < 8u; ++c) { texKind[c] = 0; texSrc[c] = static_cast<uint8_t>(c); }
    const uint32_t numTexGens = std::min(WiiU::GX2::g_numTexGens, WiiU::GX2::kMaxNativeTexGens);
    *coords = std::min<uint32_t>(std::max<uint32_t>(numTexGens, 1u), 8u);
    for (uint32_t coord = 0; coord < numTexGens && coord < 8u; ++coord) {
        const auto& gen = WiiU::GX2::g_texGens[coord];
        if (!gen.valid) continue;
        if (gen.type == 2u || gen.type == 3u) { stat[2] += count; return nullptr; }
        if (gen.type == 1u) {
            texKind[coord] = 2;
            texSrc[coord] = static_cast<uint8_t>(gen.embossSource < coord ? gen.embossSource : 0u);
            continue;
        }
        uint8_t kind = 1;
        if (gen.sourceRow == 0u) kind = 4;
        else if (gen.sourceRow == 1u || gen.sourceRow == 3u || gen.sourceRow == 4u) kind = 3;
        else if (gen.sourceRow < 5u || gen.sourceRow > 12u) { stat[3] += count; return nullptr; }
        if (kind == 1) texSrc[coord] = static_cast<uint8_t>(gen.sourceRow - 5u);
        else texSrc[coord] = gen.inputForm == 0u ? 1u : 0u;  // 1: z input is 1 (AB11)
        if (kind == 1 && (s_gpuTexMask & (1u << coord))) continue;  // the vertex shader applies the matrix
        // Compose the texture matrix and the post matrix for input (s, t, 1, 1): A is 3x4 (rows S, T, Q).
        float A[3][4] = {{1, 0, 0, 0}, {0, 1, 0, 0}, {0, 0, 0, 1}};
        const uint32_t matrixId = WiiU::GX2::g_texMatrixIndex[coord];  // no per-vertex index in raw draws
        if (matrixId < WiiU::GX2::g_texMatrices.size()) {
            const auto& m = WiiU::GX2::g_texMatrices[matrixId];
            const bool hasST = m.components == 8u && gen.projection == 0u;
            const bool hasSTQ = m.components == 12u;
            if (m.valid && (hasST || hasSTQ)) {
                for (int k = 0; k < 4; ++k) { A[0][k] = m.values[k]; A[1][k] = m.values[4 + k]; }
                if (gen.projection != 0u) for (int k = 0; k < 4; ++k) A[2][k] = m.values[8 + k];
            }
        }
        float P[3][4] = {{1, 0, 0, 0}, {0, 1, 0, 0}, {0, 0, 1, 0}};
        if (WiiU::GX2::g_dualTexTransEnabled) {
            const auto& post = WiiU::GX2::g_postTexMatrices[coord];
            if (post.valid) {
                if (post.normalize) { stat[3] += count; return nullptr; }
                const uint32_t row0 = post.index & 0x3fu;
                for (uint32_t r = 0; r < 3u; ++r) {
                    const auto& values = WiiU::GX2::g_postTexMatrixRows[(row0 + r) & 0x3fu];
                    for (int k = 0; k < 4; ++k) P[r][k] = values[k];
                }
            }
        }
        float* C = texMat + coord * 12u;
        for (int r = 0; r < 3; ++r)
            for (int k = 0; k < 4; ++k) {
                float v = k == 3 ? P[r][3] : 0.0f;
                for (int j = 0; j < 3; ++j) v += P[r][j] * A[j][k];
                C[r * 4 + k] = v;
            }
        texKind[coord] = kind;
    }
    for (int i = 0; i < 4; ++i) color[i] = s_color[i];
    for (int c = 0; c < 8; ++c) { tex[c * 2] = s_texCoords[c][0]; tex[c * 2 + 1] = s_texCoords[c][1]; }
    for (int i = 0; i < 3; ++i) normal[i] = s_normal[i];
    // The buffer usually comes back from the render thread (core 2), so it is not in this core's
    // cache: claim whole cache lines with dcbz instead of reading them in before overwriting them.
    // Only lines that lie entirely inside the buffer are touched. dcbz_off.flag skips this.
    static const bool noDcbz = WiiUDebugFlag && WiiUDebugFlag("dcbz_off");
    s_vertices.reserve(count);
    uint8_t* const begin = reinterpret_cast<uint8_t*>(s_vertices.data());
    const uint32_t bytes = count * static_cast<uint32_t>(sizeof(Vertex));
    if (noDcbz) std::memset(begin, 0, bytes);
    else {
        uint8_t* const end = begin + bytes;
        uint8_t* line = reinterpret_cast<uint8_t*>((reinterpret_cast<uintptr_t>(begin) + 31u) & ~uintptr_t(31));
        std::memset(begin, 0, static_cast<size_t>(line - begin));  // a vertex is longer than a line
        for (; line + 32u <= end; line += 32u) __asm__ volatile("dcbz 0,%0" : : "r"(line) : "memory");
        std::memset(line, 0, static_cast<size_t>(end - line));
    }
    s_vertices.resize(count);
    stat[0] += count;
    return s_vertices.data();
}
extern "C" void* WiiUSinkRawDirectBegin(uint32_t count, uint8_t* texKind, uint8_t* texSrc, float* texMat,
                                         float* color, float* tex, float* normal)
{
    uint32_t coords;
    return WiiUSinkRawColumnsBegin(count, texKind, texSrc, texMat, color, tex, normal, &coords);
}
extern "C" const float* WiiUSinkRawVertices(uint32_t* count) { *count = s_vertices.size(); return s_vertices.empty() ? nullptr : s_vertices[0].position; }
extern "C" void WiiUSinkRawReset() { s_vertices.clear(); }
extern "C" void WiiUSinkRawDirectEnd(uint32_t count, const float* color, const float* tex, bool ok)
{
    if (!ok) { s_vertices.clear(); return; }
    for (int i = 0; i < 4; ++i) s_color[i] = color[i];
    for (int c = 0; c < 8; ++c) { s_texCoords[c][0] = tex[c * 2]; s_texCoords[c][1] = tex[c * 2 + 1]; }
    const Vertex* v = s_vertices.data();
    if (count != 0) for (int i = 0; i < 3; ++i) s_rawPosition[i] = v[count - 1].position[i];
    g_wiiuProfDl[3] += count;
    if (s_cacheArmedKey != 0) {  // the vertex cache keeps model positions and raw colours
        s_rawPositions.resize(size_t(count) * 3u);
        s_rawColors.resize(size_t(count) * 4u);
        for (uint32_t i = 0; i < count; ++i) {
            for (int k = 0; k < 3; ++k) s_rawPositions[size_t(i) * 3u + k] = v[i].position[k];
            for (int k = 0; k < 4; ++k) s_rawColors[size_t(i) * 4u + k] = v[i].color[k];
        }
    }
    s_hasPosition = false;
}

extern "C" void GXPosition3f32(float x, float y, float z) { SetPosition(x, y, z); }
extern "C" void GXPosition2f32(float x, float y) { SetPosition(x, y, 0.0f); }
extern "C" void GXPosition3u16(uint16_t x, uint16_t y, uint16_t z) { SetPosition(Scalar(x), Scalar(y), Scalar(z)); }
extern "C" void GXPosition3s16(int16_t x, int16_t y, int16_t z) { SetPosition(Scalar(x), Scalar(y), Scalar(z)); }
extern "C" void GXPosition3u8(uint8_t x, uint8_t y, uint8_t z) { SetPosition(Scalar(x), Scalar(y), Scalar(z)); }
extern "C" void GXPosition3s8(int8_t x, int8_t y, int8_t z) { SetPosition(Scalar(x), Scalar(y), Scalar(z)); }
extern "C" void GXPosition2u16(uint16_t x, uint16_t y) { SetPosition(Scalar(x), Scalar(y), 0.0f); }
extern "C" void GXPosition2s16(int16_t x, int16_t y) { SetPosition(Scalar(x), Scalar(y), 0.0f); }
extern "C" void GXPosition2u8(uint8_t x, uint8_t y) { SetPosition(Scalar(x), Scalar(y), 0.0f); }
extern "C" void GXPosition2s8(int8_t x, int8_t y) { SetPosition(Scalar(x), Scalar(y), 0.0f); }

extern "C" void GXColor4u8(uint8_t r, uint8_t g, uint8_t b, uint8_t a) { SetColor(r, g, b, a); }
extern "C" void GXColor3u8(uint8_t r, uint8_t g, uint8_t b) { SetColor(r, g, b, 255); }
extern "C" void GXNormal3f32(float x, float y, float z) { s_normal[0] = x; s_normal[1] = y; s_normal[2] = z; }
extern "C" void GXNormal3u16(uint16_t x, uint16_t y, uint16_t z) { s_normal[0] = Scalar(x); s_normal[1] = Scalar(y); s_normal[2] = Scalar(z); }
extern "C" void GXNormal3s16(int16_t x, int16_t y, int16_t z) { s_normal[0] = Scalar(x); s_normal[1] = Scalar(y); s_normal[2] = Scalar(z); }
extern "C" void GXNormal3u8(uint8_t x, uint8_t y, uint8_t z) { s_normal[0] = Scalar(x); s_normal[1] = Scalar(y); s_normal[2] = Scalar(z); }
extern "C" void GXNormal3s8(int8_t x, int8_t y, int8_t z) { s_normal[0] = Scalar(x); s_normal[1] = Scalar(y); s_normal[2] = Scalar(z); }
extern "C" void WiiUSetGXTexCoord(uint32_t coord, float s, float t)
{
    if (coord >= 8) return;
    s_texCoords[coord][0] = s;
    s_texCoords[coord][1] = t;
}
extern "C" void GXTexCoord1f32(float s) { WiiUSetGXTexCoord(0, s, 0.0f); }
extern "C" void GXTexCoord2f32(float s, float t) { WiiUSetGXTexCoord(0, s, t); }
extern "C" void GXTexCoord1u16(uint16_t s) { WiiUSetGXTexCoord(0, Scalar(s), 0.0f); }
extern "C" void GXTexCoord1s16(int16_t s) { WiiUSetGXTexCoord(0, Scalar(s), 0.0f); }
extern "C" void GXTexCoord1u8(uint8_t s) { WiiUSetGXTexCoord(0, Scalar(s), 0.0f); }
extern "C" void GXTexCoord1s8(int8_t s) { WiiUSetGXTexCoord(0, Scalar(s), 0.0f); }
extern "C" void GXTexCoord2u16(uint16_t s, uint16_t t) { WiiUSetGXTexCoord(0, Scalar(s), Scalar(t)); }
extern "C" void GXTexCoord2s16(int16_t s, int16_t t) { WiiUSetGXTexCoord(0, Scalar(s), Scalar(t)); }
extern "C" void GXTexCoord2u8(uint8_t s, uint8_t t) { WiiUSetGXTexCoord(0, Scalar(s), Scalar(t)); }
extern "C" void GXTexCoord2s8(int8_t s, int8_t t) { WiiUSetGXTexCoord(0, Scalar(s), Scalar(t));}
extern "C" void GXMatrixIndex1u8(GXAttr attr, uint8_t value)
{
    if (!s_inBegin) return;
    if (attr == GX_VA_PNMTXIDX) {
        // The next vertex's position matrix is about to replace the current one: finish the
        // previous vertex first so its normal is transformed with its own matrix.
        if (s_hasPosition) { EmitVertex(); s_hasPosition = false; }
        return;
    }
    if (attr < GX_VA_TEX0MTXIDX || attr > GX_VA_TEX7MTXIDX) return;

    // Matrix-index attributes precede position in the packed GX vertex stream.
    // Finish the previous vertex before the next vertex's matrix indices replace
    // its state; SetPosition will then begin the next vertex as usual.
    if (s_hasPosition) {
        EmitVertex();
        s_hasPosition = false;
    }
    const uint32_t coord = static_cast<uint32_t>(attr - GX_VA_TEX0MTXIDX);
    s_texMatrixIndices[coord] = value;
    s_texMatrixIndexValid[coord] = true;
}

