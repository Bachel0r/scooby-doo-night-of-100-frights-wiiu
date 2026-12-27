#include "game_data_path.h"
#include "gx2_renderer.h"
#include "button_icons_wiiu.h"
#include <cstdint>
extern "C" volatile uint32_t g_wiiuPhase[8], g_wiiuPhaseCount[8];  // live state report, native_entry.cpp
#include "gx2_presentation.h"

#include "gx2_shader_compiler.h"
#include "wiiu/gx2_texture_cache.h"
#include "native_log.h"
#include "wiiu/gx2_tev_state.h"
#include "wiiu/gx2_lighting_state.h"
#include "wiiu/gx2_texgen_state.h"

#include <gx2/draw.h>
extern "C" void GX2SampleBottomGPUCycle(int64_t* out);  // not in the headers
extern "C" int64_t GX2GPUTimeToCPUTime(int64_t time);
#include <gx2/event.h>
#include <gx2/sampler.h>
#include <gx2/state.h>
#include <gx2/shaders.h>
#include <gx2/surface.h>
#include <gx2/texture.h>
#include <gx2/mem.h>
#include <gx2/registers.h>
#include <gx2r/buffer.h>
#include <gx2r/surface.h>
#include <gx2r/draw.h>
#include <whb/gfx.h>
#include <coreinit/cache.h>
#include <coreinit/memdefaultheap.h>
#include <coreinit/time.h>
#include <coreinit/thread.h>
extern "C" void WiiUStopAtExit(OSThread* thread);  // native_game_main.cpp
extern "C" void WiiUEndsAtExit(OSThread* thread);
void WiiUHoldForPictures(bool hold);
extern "C" volatile uint32_t g_wiiuQuitting;
extern "C" volatile uint32_t g_wiiuInBackground;
#include <coreinit/semaphore.h>
#include <coreinit/mutex.h>

#include <algorithm>
#include <cstdio>
#include <unordered_set>
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>
#include <cstddef>
#include <cstring>
#include <array>
#include <string>
#include <vector>
#include <unordered_map>

extern "C" void WiiUGetGXViewport(float out[6]);
extern "C" float g_wiiuDbgRaw[12][4];
extern "C" volatile uint32_t g_wiiuDrawLogWindow;  // gx_copy_wiiu.cpp: >0 logs every draw
extern "C" volatile uint32_t g_wiiuSuppressDraws;
extern "C" uint64_t g_wiiuProfTicks[5];
extern "C" uint32_t g_wiiuProfCounts[2];  // gx_copy_wiiu.cpp: >0 drops draws (offscreen pass)
extern "C" uint64_t g_wiiuRenderBusyTicks = 0;  // render thread time (prof)
extern "C" uint64_t g_wiiuRenderWaitTicks = 0;  // game thread waiting for it
extern "C" void WiiUGetGXScissor(int32_t out[4]);
extern "C" void WiiUGetGXDepthMode(uint32_t out[3]);
extern "C" void WiiUGetGXPixelMode(uint32_t out[6]);
extern "C" void WiiUGetGXAlphaCompare(uint32_t out[5]);
extern "C" void WiiUGetGXCullMode(uint32_t* out);
extern "C" void WiiUGetGXFog(uint32_t* type, float out[8]);

extern "C" volatile uint32_t g_wiiuDiag[8] __attribute__((weak));

namespace WiiU::GX2Renderer {
namespace {
constexpr const char* kVertexShader = R"(
#version 400 core
layout(location = 0) in vec4 aPosition;
layout(std140) uniform XfBlock { vec4 uXf[25]; };
vec4 XfPos(vec4 p) { return vec4(dot(uXf[0], p), dot(uXf[1], p), dot(uXf[2], p), dot(uXf[3], p)); }
vec2 XfTex(int n, vec2 t) { vec4 v = vec4(t, 1.0, 0.0); return vec2(dot(uXf[9 + 2 * n], v), dot(uXf[10 + 2 * n], v)); }
vec4 XfColor(vec4 c) {
    vec4 mat = mix(uXf[4], c, uXf[6]);
    vec4 amb = clamp(mix(uXf[5], c, uXf[7]), 0.0, 1.0);
    return clamp(mat * mix(vec4(1.0), amb, uXf[8]), 0.0, 1.0);
}
layout(location = 1) in vec4 aColor;
out vec4 vColor;
void main() {
    gl_Position = XfPos(aPosition);
    vColor = XfColor(aColor);
}
)";

constexpr const char* kPixelShader = R"(
#version 400 core
in vec4 vColor;
out vec4 oColor;
void main() {
    oColor = vColor;
}
)";

constexpr const char* kTexturedVertexShader = R"(
#version 400 core
layout(location = 0) in vec4 aPosition;
layout(std140) uniform XfBlock { vec4 uXf[25]; };
vec4 XfPos(vec4 p) { return vec4(dot(uXf[0], p), dot(uXf[1], p), dot(uXf[2], p), dot(uXf[3], p)); }
vec2 XfTex(int n, vec2 t) { vec4 v = vec4(t, 1.0, 0.0); return vec2(dot(uXf[9 + 2 * n], v), dot(uXf[10 + 2 * n], v)); }
vec4 XfColor(vec4 c) {
    vec4 mat = mix(uXf[4], c, uXf[6]);
    vec4 amb = clamp(mix(uXf[5], c, uXf[7]), 0.0, 1.0);
    return clamp(mat * mix(vec4(1.0), amb, uXf[8]), 0.0, 1.0);
}
layout(location = 1) in vec4 aColor;
layout(location = 2) in vec2 aTexCoord;
out vec4 vColor;
out vec2 vTexCoord;
void main() {
    gl_Position = XfPos(aPosition);
    vColor = XfColor(aColor);
    vTexCoord = XfTex(0, aTexCoord);
}
)";

constexpr const char* kTexturedPixelShader = R"(
#version 400 core
in vec4 vColor;
in vec2 vTexCoord;
uniform sampler2D uTexture;
out vec4 oColor;
void main() {
    oColor = texture(uTexture, vTexCoord) * vColor;
}
)";
constexpr const char* kTwoStageModulateVertexShader = R"(
#version 400 core
layout(location = 0) in vec4 aPosition;
layout(std140) uniform XfBlock { vec4 uXf[25]; };
vec4 XfPos(vec4 p) { return vec4(dot(uXf[0], p), dot(uXf[1], p), dot(uXf[2], p), dot(uXf[3], p)); }
vec2 XfTex(int n, vec2 t) { vec4 v = vec4(t, 1.0, 0.0); return vec2(dot(uXf[9 + 2 * n], v), dot(uXf[10 + 2 * n], v)); }
vec4 XfColor(vec4 c) {
    vec4 mat = mix(uXf[4], c, uXf[6]);
    vec4 amb = clamp(mix(uXf[5], c, uXf[7]), 0.0, 1.0);
    return clamp(mat * mix(vec4(1.0), amb, uXf[8]), 0.0, 1.0);
}
layout(location = 1) in vec4 aColor;
layout(location = 2) in vec2 aTexCoord0;
layout(location = 3) in vec2 aTexCoord1;
out vec4 vColor;
out vec2 vTexCoord0;
out vec2 vTexCoord1;
void main() {
    gl_Position = XfPos(aPosition);
    vColor = XfColor(aColor);
    vTexCoord0 = XfTex(0, aTexCoord0);
    vTexCoord1 = XfTex(1, aTexCoord1);
}
)";
constexpr const char* kTwoStageModulatePixelShader = R"(
#version 400 core
in vec4 vColor;
in vec2 vTexCoord0;
in vec2 vTexCoord1;
uniform sampler2D uTexture0;
uniform sampler2D uTexture1;
out vec4 oColor;
void main() {
    vec4 stage0 = texture(uTexture0, vTexCoord0) * vColor;
    oColor = texture(uTexture1, vTexCoord1) * stage0;
}
)";

constexpr const char* kThreeStageModulateVertexShader = R"(
#version 400 core
layout(location = 0) in vec4 aPosition;
layout(std140) uniform XfBlock { vec4 uXf[25]; };
vec4 XfPos(vec4 p) { return vec4(dot(uXf[0], p), dot(uXf[1], p), dot(uXf[2], p), dot(uXf[3], p)); }
vec2 XfTex(int n, vec2 t) { vec4 v = vec4(t, 1.0, 0.0); return vec2(dot(uXf[9 + 2 * n], v), dot(uXf[10 + 2 * n], v)); }
vec4 XfColor(vec4 c) {
    vec4 mat = mix(uXf[4], c, uXf[6]);
    vec4 amb = clamp(mix(uXf[5], c, uXf[7]), 0.0, 1.0);
    return clamp(mat * mix(vec4(1.0), amb, uXf[8]), 0.0, 1.0);
}
layout(location = 1) in vec4 aColor;
layout(location = 2) in vec2 aTexCoord0;
layout(location = 3) in vec2 aTexCoord1;
layout(location = 4) in vec2 aTexCoord2;
out vec4 vColor;
out vec2 vTexCoord0;
out vec2 vTexCoord1;
out vec2 vTexCoord2;
void main() {
    gl_Position = XfPos(aPosition);
    vColor = XfColor(aColor);
    vTexCoord0 = XfTex(0, aTexCoord0);
    vTexCoord1 = XfTex(1, aTexCoord1);
    vTexCoord2 = XfTex(2, aTexCoord2);
}
)";
constexpr const char* kThreeStageModulatePixelShader = R"(
#version 400 core
in vec4 vColor;
in vec2 vTexCoord0;
in vec2 vTexCoord1;
in vec2 vTexCoord2;
uniform sampler2D uTexture0;
uniform sampler2D uTexture1;
uniform sampler2D uTexture2;
out vec4 oColor;
void main() {
    vec4 stage0 = texture(uTexture0, vTexCoord0) * vColor;
    vec4 stage1 = texture(uTexture1, vTexCoord1) * stage0;
    oColor = texture(uTexture2, vTexCoord2) * stage1;
}
)";

constexpr const char* kFourStageModulateVertexShader = R"(
#version 400 core
layout(location = 0) in vec4 aPosition;
layout(std140) uniform XfBlock { vec4 uXf[25]; };
vec4 XfPos(vec4 p) { return vec4(dot(uXf[0], p), dot(uXf[1], p), dot(uXf[2], p), dot(uXf[3], p)); }
vec2 XfTex(int n, vec2 t) { vec4 v = vec4(t, 1.0, 0.0); return vec2(dot(uXf[9 + 2 * n], v), dot(uXf[10 + 2 * n], v)); }
vec4 XfColor(vec4 c) {
    vec4 mat = mix(uXf[4], c, uXf[6]);
    vec4 amb = clamp(mix(uXf[5], c, uXf[7]), 0.0, 1.0);
    return clamp(mat * mix(vec4(1.0), amb, uXf[8]), 0.0, 1.0);
}
layout(location = 1) in vec4 aColor;
layout(location = 2) in vec2 aTexCoord0;
layout(location = 3) in vec2 aTexCoord1;
layout(location = 4) in vec2 aTexCoord2;
layout(location = 5) in vec2 aTexCoord3;
out vec4 vColor;
out vec2 vTexCoord0;
out vec2 vTexCoord1;
out vec2 vTexCoord2;
out vec2 vTexCoord3;
void main() {
    gl_Position = XfPos(aPosition);
    vColor = XfColor(aColor);
    vTexCoord0 = XfTex(0, aTexCoord0);
    vTexCoord1 = XfTex(1, aTexCoord1);
    vTexCoord2 = XfTex(2, aTexCoord2);
    vTexCoord3 = XfTex(3, aTexCoord3);
}
)";
constexpr const char* kFourStageModulatePixelShader = R"(
#version 400 core
in vec4 vColor;
in vec2 vTexCoord0;
in vec2 vTexCoord1;
in vec2 vTexCoord2;
in vec2 vTexCoord3;
uniform sampler2D uTexture0;
uniform sampler2D uTexture1;
uniform sampler2D uTexture2;
uniform sampler2D uTexture3;
out vec4 oColor;
void main() {
    vec4 stage0 = texture(uTexture0, vTexCoord0) * vColor;
    vec4 stage1 = texture(uTexture1, vTexCoord1) * stage0;
    vec4 stage2 = texture(uTexture2, vTexCoord2) * stage1;
    oColor = texture(uTexture3, vTexCoord3) * stage2;
}
)";

constexpr const char* kDecalPixelShader = R"(
#version 400 core
in vec4 vColor;
in vec2 vTexCoord;
uniform sampler2D uTexture;
out vec4 oColor;
void main() {
    vec4 texel = texture(uTexture, vTexCoord);
    oColor = vec4(vColor.rgb * (1.0 - texel.a) + texel.rgb * texel.a, vColor.a);
}
)";
constexpr const char* kBlendPixelShader = R"(
#version 400 core
in vec4 vColor;
in vec2 vTexCoord;
uniform sampler2D uTexture;
out vec4 oColor;
void main() {
    vec4 texel = texture(uTexture, vTexCoord);
    oColor = vec4(vColor.rgb * (vec3(1.0) - texel.rgb) + texel.rgb, vColor.a * texel.a);
}
)";
constexpr const char* kReplacePixelShader = R"(
#version 400 core
in vec4 vColor;
in vec2 vTexCoord;
uniform sampler2D uTexture;
out vec4 oColor;
void main() {
    oColor = texture(uTexture, vTexCoord);
}
)";
constexpr const char* kPassColorPixelShader = R"(
#version 400 core
in vec4 vColor;
out vec4 oColor;
void main() {
    oColor = vColor;
}
)";

WHBGfxShaderGroup g_shaderGroup{};
GX2RBuffer g_vertexBuffer{};

// GPU lifetime. GX2 executes a frame's command buffer after the CPU has queued
// it, so memory a queued draw reads must not be rewritten or freed before the
// GPU has run. WHBGfxBeginRender waits until the previous swap has flipped, so
// anything last used two presented frames ago is safe to reuse.
//  - Vertices: a ring of kVertexRingSegments per-frame segments; every draw gets
//    its own range (the old single buffer was rewritten by each draw).
//  - Textures: replaced surfaces and upload staging surfaces are retired and
//    destroyed two frames later (they used to be destroyed at once, so earlier
//    draws sampled the next texture, and every upload waited with GX2DrawDone).
constexpr uint32_t kVertexRingSegments = 3;
constexpr uint32_t kVertexRingSegmentBytes = 16u * 1024u * 1024u;
uint8_t* g_vertexRing = nullptr;
uint32_t g_vertexRingSegment = 0;
uint32_t g_vertexRingOffset = 0;
uint32_t g_vertexRingFrame = 0xFFFFFFFFu;
uint32_t g_vertexRingOverflows = 0;
// GPU timestamp of the last command submitted for each frame. On the console the GPU runs
// behind the CPU, so memory retired in frame F is only freed once the GPU has passed F.
OSTime g_frameEndStamp[16]{};
bool GpuDoneWithFrame(uint32_t frame)
{
    return GX2GetRetiredTimeStamp() >= g_frameEndStamp[frame % 16u];
}
struct RetiredSurface { GX2Surface surface; uint32_t frame; void* block; };  // block: plain memory instead of GX2R's
std::vector<RetiredSurface> g_retiredSurfaces;

void RetireSurface(const GX2Surface& surface, void* block = nullptr)
{
    g_retiredSurfaces.push_back({surface, WiiU::GX2Presentation::RenderedFrames(), block});
}

void CollectRetiredSurfaces(bool all)
{
    const uint32_t now = WiiU::GX2Presentation::RenderedFrames();
    size_t kept = 0;
    for (size_t i = 0; i < g_retiredSurfaces.size(); ++i) {
        auto& retired = g_retiredSurfaces[i];
        if (all || (now - retired.frame >= 2u && GpuDoneWithFrame(retired.frame))) {
            if (retired.block != nullptr) MEMFreeToDefaultHeap(retired.block);
            else GX2RDestroySurfaceEx(&retired.surface, GX2R_RESOURCE_BIND_NONE);
        } else {
            g_retiredSurfaces[kept++] = retired;
        }
    }
    g_retiredSurfaces.resize(kept);
}

// Vertex-shader transform/colour uniforms (uXf, see the shader sources). Ordinary draws send
// clip-space positions and final colours: identity and pass-through. Static draws (vertex cache)
// send model-space positions and raw vertex colours plus the current matrix and channel state.
constexpr float kXfIdentity[kXfFloats] = {
    1, 0, 0, 0,  0, 1, 0, 0,  0, 0, 1, 0,  0, 0, 0, 1,   // clip = position
    0, 0, 0, 0,  0, 0, 0, 0,                             // material, ambient (unused)
    1, 1, 1, 1,  1, 1, 1, 1,                             // material and ambient from the vertex
    0, 0, 0, 0,                                          // channels off: colour = clamp(vertex)
    // texture coordinate rows (s, t, 1, 0) per coord: identity
    1, 0, 0, 0,  0, 1, 0, 0,  1, 0, 0, 0,  0, 1, 0, 0,  1, 0, 0, 0,  0, 1, 0, 0,  1, 0, 0, 0,  0, 1, 0, 0,
    1, 0, 0, 0,  0, 1, 0, 0,  1, 0, 0, 0,  0, 1, 0, 0,  1, 0, 0, 0,  0, 1, 0, 0,  1, 0, 0, 0,  0, 1, 0, 0};
// Uniform blocks are read by the GPU little-endian, so the values are byte-swapped (as the Hit and
// Run port does). ub_noswap.flag uploads them unswapped (debug).
bool UniformBlockSwap()
{
    static const bool noSwap = WiiUDebugFlag && WiiUDebugFlag("ub_noswap");
    return !noSwap;
}

struct XfUniformSlot { const GX2VertexShader* shader; int32_t offset; int32_t blockLocation; uint32_t blockSize; };
std::vector<XfUniformSlot> g_xfSlots;
const float* g_staticXf = nullptr;  // set while DrawStatic is drawing
bool g_streamInPlace = false;       // the stream vertices are flushed and stay put until the GPU is done
bool g_streamDraw = false;          // DrawStream: g_staticXf applies, but vertices are copied per frame
uint8_t* AllocateFrameVertices(uint32_t bytes);

void SetXfUniforms(const GX2VertexShader* shader, const float* values)
{
    if (shader == nullptr) return;
    const XfUniformSlot* found = nullptr;
    for (const auto& slot : g_xfSlots) if (slot.shader == shader) { found = &slot; break; }
    if (found == nullptr) {
        XfUniformSlot slot{shader, -1, -1, 0};
        GX2UniformVar* var = GX2GetVertexUniformVar(shader, "uXf");
        if (var == nullptr) var = GX2GetVertexUniformVar(shader, "uXf[0]");
        if (var != nullptr) {
            slot.offset = static_cast<int32_t>(var->offset);
            if (var->block >= 0 && static_cast<uint32_t>(var->block) < shader->uniformBlockCount) {
                const GX2UniformBlock& block = shader->uniformBlocks[var->block];
                slot.blockLocation = static_cast<int32_t>(block.offset);
                slot.blockSize = block.size;
            }
        }
        if (slot.blockLocation < 0) {
            if (GX2UniformBlock* block = GX2GetVertexUniformBlock(shader, "XfBlock")) {
                slot.blockLocation = static_cast<int32_t>(block->offset);
                slot.blockSize = block->size;
                if (slot.offset < 0) slot.offset = 0;
                if (var != nullptr && var->block < 0) slot.offset = 0;
            }
        }
        WiiUNativeLog("gx2: shader %p mode=%u uXf offset=%d block=%d loc=%d size=%u", shader,
                      static_cast<unsigned>(shader->mode), slot.offset, var ? var->block : -9,
                      slot.blockLocation, slot.blockSize);
        g_xfSlots.push_back(slot);
        found = &g_xfSlots.back();
    }
    if (found->offset < 0) return;
    if (found->blockLocation < 0) {
        GX2SetVertexUniformReg(static_cast<uint32_t>(found->offset), kXfFloats, values);
        return;
    }
    // Uniform-block shaders: the block lives in GPU memory, little-endian.
    const uint32_t size = std::max<uint32_t>(found->blockSize, (static_cast<uint32_t>(found->offset) + kXfFloats) * 4u);
    uint8_t* raw = AllocateFrameVertices(size + GX2_UNIFORM_BLOCK_ALIGNMENT);
    if (raw == nullptr) return;
    uint8_t* block = reinterpret_cast<uint8_t*>((reinterpret_cast<uintptr_t>(raw) + GX2_UNIFORM_BLOCK_ALIGNMENT - 1u) &
                                                ~static_cast<uintptr_t>(GX2_UNIFORM_BLOCK_ALIGNMENT - 1u));
    const bool noSwap = !UniformBlockSwap();
    uint32_t* words = reinterpret_cast<uint32_t*>(block) + found->offset;
    for (uint32_t i = 0; i < kXfFloats; ++i) {
        uint32_t bits; std::memcpy(&bits, &values[i], 4);
        words[i] = noSwap ? bits : __builtin_bswap32(bits);
    }
    GX2Invalidate(static_cast<GX2InvalidateMode>(GX2_INVALIDATE_MODE_CPU | GX2_INVALIDATE_MODE_UNIFORM_BLOCK), block, size);
    GX2SetVertexUniformBlock(static_cast<uint32_t>(found->blockLocation), size, block);
}

// Pixel-shader TEV constants of generated programs (TevBlock uTev[9]): colour registers 1-3,
// konst colours K0-K3, fog start/end/near/far and fog colour. Kept out of the shader source so a
// changing tint or fog does not compile a new program. fog_legacy.flag restores the old fog values
// (floats truncated to integers and divided by 255, as the baked-in constants were).
struct TevUniformSlot { const GX2PixelShader* shader; int32_t offset; int32_t blockLocation; uint32_t blockSize; };
std::vector<TevUniformSlot> g_tevSlots;
constexpr uint32_t kTevFloats = 9u * 4u;
void SetTevUniforms(const GX2PixelShader* shader, const float* values)
{
    if (shader == nullptr || values == nullptr) return;
    const TevUniformSlot* found = nullptr;
    for (const auto& slot : g_tevSlots) if (slot.shader == shader) { found = &slot; break; }
    if (found == nullptr) {
        TevUniformSlot slot{shader, -1, -1, 0};
        if (GX2UniformBlock* block = GX2GetPixelUniformBlock(shader, "TevBlock")) {
            slot.blockLocation = static_cast<int32_t>(block->offset);
            slot.blockSize = block->size;
            slot.offset = 0;
        } else {
            GX2UniformVar* var = GX2GetPixelUniformVar(shader, "uTev");
            if (var == nullptr) var = GX2GetPixelUniformVar(shader, "uTev[0]");
            if (var != nullptr) slot.offset = static_cast<int32_t>(var->offset);
        }
        static int logged = 0;
        if (logged++ < 8) WiiUNativeLog("gx2: pixel shader %p TevBlock offset=%d loc=%d size=%u", shader,
                                        slot.offset, slot.blockLocation, slot.blockSize);
        g_tevSlots.push_back(slot);
        found = &g_tevSlots.back();
    }
    if (found->offset < 0) return;  // the program reads no TEV constant
    if (found->blockLocation < 0) {
        GX2SetPixelUniformReg(static_cast<uint32_t>(found->offset), kTevFloats, values);
        return;
    }
    const uint32_t size = std::max<uint32_t>(found->blockSize, kTevFloats * 4u);
    uint8_t* raw = AllocateFrameVertices(size + GX2_UNIFORM_BLOCK_ALIGNMENT);
    if (raw == nullptr) return;
    uint8_t* block = reinterpret_cast<uint8_t*>((reinterpret_cast<uintptr_t>(raw) + GX2_UNIFORM_BLOCK_ALIGNMENT - 1u) &
                                                ~static_cast<uintptr_t>(GX2_UNIFORM_BLOCK_ALIGNMENT - 1u));
    uint32_t* words = reinterpret_cast<uint32_t*>(block);
    std::memset(block, 0, size);
    for (uint32_t i = 0; i < kTevFloats; ++i) {
        uint32_t bits; std::memcpy(&bits, &values[i], 4);
        words[i] = UniformBlockSwap() ? __builtin_bswap32(bits) : bits;
    }
    GX2Invalidate(static_cast<GX2InvalidateMode>(GX2_INVALIDATE_MODE_CPU | GX2_INVALIDATE_MODE_UNIFORM_BLOCK), block, size);
    GX2SetPixelUniformBlock(static_cast<uint32_t>(found->blockLocation), size, block);
}

// Long-lived vertex buffers of the vertex cache. Freed two presented frames after release, like
// retired surfaces, because queued draws may still read them.
struct RetiredBuffer { void* memory; uint32_t frame; };
std::vector<RetiredBuffer> g_retiredBuffers;
void CollectRetiredBuffers()
{
    const uint32_t now = WiiU::GX2Presentation::RenderedFrames();
    size_t kept = 0;
    for (size_t i = 0; i < g_retiredBuffers.size(); ++i) {
        if (now - g_retiredBuffers[i].frame >= 2u && GpuDoneWithFrame(g_retiredBuffers[i].frame)) MEMFreeToDefaultHeap(g_retiredBuffers[i].memory);
        else g_retiredBuffers[kept++] = g_retiredBuffers[i];
    }
    g_retiredBuffers.resize(kept);
}

// Reserves bytes for one draw's vertices in this frame's ring segment.
uint8_t* AllocateFrameVertices(uint32_t bytes)
{
    if (g_vertexRing == nullptr) {
        g_vertexRing = static_cast<uint8_t*>(MEMAllocFromDefaultHeapEx(
            kVertexRingSegments * kVertexRingSegmentBytes, GX2_VERTEX_BUFFER_ALIGNMENT));
        if (g_vertexRing == nullptr) return nullptr;
    }
    const uint32_t frame = WiiU::GX2Presentation::RenderedFrames();
    if (frame != g_vertexRingFrame) {
        g_vertexRingFrame = frame;
        g_vertexRingSegment = (g_vertexRingSegment + 1u) % kVertexRingSegments;
        g_vertexRingOffset = 0;
    }
    const uint32_t aligned = (bytes + 63u) & ~63u;
    if (aligned > kVertexRingSegmentBytes) return nullptr;
    if (g_vertexRingOffset + aligned > kVertexRingSegmentBytes) {
        // Segment full within one frame: wait for the GPU, then reuse it.
        if (g_vertexRingOverflows++ < 8) WiiUNativeLog("gx2: vertex ring segment full; waiting for GPU");
        GX2Flush();
        GX2DrawDone();
        g_vertexRingOffset = 0;
    }
    uint8_t* out = g_vertexRing + g_vertexRingSegment * kVertexRingSegmentBytes + g_vertexRingOffset;
    g_vertexRingOffset += aligned;
    return out;
}
GX2ShaderCompiler::Program g_program{};
GX2ShaderCompiler::Program g_texturedProgram{};
GX2ShaderCompiler::Program g_twoStageModulateProgram{};
GX2ShaderCompiler::Program g_threeStageModulateProgram{};
GX2ShaderCompiler::Program g_fourStageModulateProgram{};
struct GeneratedTevProgram {
    GX2ShaderCompiler::Program program{};
    WHBGfxShaderGroup group{};
    std::array<uint32_t, 16> texCoords{};
    std::array<uint32_t, 16> modes{};
    uint64_t stateSignature = 0;
    uint32_t stageCount = 0;
    bool ready = false;
};
std::vector<GeneratedTevProgram> g_generatedTevPrograms{};
std::array<GX2ShaderCompiler::Program, 4> g_texturedPresetPrograms{};
WHBGfxShaderGroup g_texturedShaderGroup{};
WHBGfxShaderGroup g_twoStageModulateShaderGroup{};
WHBGfxShaderGroup g_threeStageModulateShaderGroup{};
WHBGfxShaderGroup g_fourStageModulateShaderGroup{};
struct NativeTextureSlot {
    GX2Texture texture{};
    GX2Sampler sampler{};
    uint32_t generation = 0;
    bool valid = false;
    bool borrowed = false;  // texture belongs to g_efbCopies or g_textureCache; never retire it here
    uint64_t key = 0;       // cache key bound (colour-indexed images change it with the palette)
};
// GPU results of GXCopyTex, indexed like WiiU::GX2::g_nativeEfbCopyAddrs.
struct EfbCopyTexture {
    GX2Texture texture{};
    GX2ColorBuffer target{};  // same surface, so the copy can be drawn into it
    bool valid = false;
};
std::array<EfbCopyTexture, 8> g_efbCopies{};
// Every distinct texture the game uses, uploaded once and kept (keyed by NativeTextureKey).
// Re-creating a surface on every GXLoadTexObj made Cemu (and the GPU caches) see new
// textures at recycled addresses, which showed as textures swapping all over the screen.
struct CachedTexture {
    GX2Texture texture{};
    uint32_t lastFrame = 0;
    uint32_t bytes = 0;
    bool hd = false;
    bool cutOut = false;  // clear and solid parts
    bool solid = false;   // no see-through part at all
    uint64_t contentKey = 0;  // finds its high-resolution version
    struct HdLoaded* shared = nullptr;  // the high-resolution picture this shows; its memory belongs to g_hdPool
};
std::unordered_map<uint64_t, CachedTexture> g_textureCache;
uint64_t g_textureCacheBytes = 0;
constexpr uint64_t kTextureCacheBudget = 160ull * 1024ull * 1024ull;
std::array<NativeTextureSlot, 8> g_nativeTextureSlots{};
uint32_t g_vertexCapacity = 0;
bool g_initialized = false;

constexpr size_t kGeneratedTevProgramCacheLimit = 512u;

void FreeShaderGroupFetch(WHBGfxShaderGroup& group)
{
    // CafeGLSL owns the vertex and pixel shaders. Clear those pointers so WHB
    // releases only the fetch-shader allocation it created for this group.
    group.vertexShader = nullptr;
    group.pixelShader = nullptr;
    WHBGfxFreeShaderGroup(&group);
    group = {};
}

void FreeGeneratedTevProgram(GeneratedTevProgram& generated)
{
    // A later program may be allocated at the same address: forget the uniform slots found for this one.
    const void* vs = generated.program.vertex;
    const void* ps = generated.program.pixel;
    g_xfSlots.erase(std::remove_if(g_xfSlots.begin(), g_xfSlots.end(), [vs](const XfUniformSlot& s) { return s.shader == vs; }), g_xfSlots.end());
    g_tevSlots.erase(std::remove_if(g_tevSlots.begin(), g_tevSlots.end(), [ps](const TevUniformSlot& s) { return s.shader == ps; }), g_tevSlots.end());
    FreeShaderGroupFetch(generated.group);
    GX2ShaderCompiler::Free(generated.program);
    generated = {};
}

// ---- Render thread -------------------------------------------------------------------------
// The game thread records each frame's renderer work into a command list (draws with a snapshot
// of the GX state they need, texture uploads, EFB copies, present). A render thread on core 2
// owns GX2 and executes the previous frame's list while the game computes the next one.
// render_thread_off.flag executes the list on the game thread instead (same code path).
struct ImageMeta {
    uint64_t cacheKey;
    uint32_t width, height, wrapS, wrapT, minFilter, magFilter, maxAniso, generation;
    int32_t efbIndex;
    bool valid, efb;
};
struct DrawState {
    float viewport[6];
    int32_t scissor[4];
    uint32_t depth[3], pixel[6], alpha[5], cull, fogType;
    float fog[8];
    float xf[kXfFloats];
    ImageMeta images[8];
    WiiU::GX2::TevState tev;  // only stages [0, max(stageCount, 1)) are filled
};
constexpr uint32_t kDrawStateBytes = (sizeof(DrawState) + 31u) & ~31u;
const DrawState* g_ds = nullptr;  // render thread: state of the draw being executed
// Cut-out pictures (leaves, grass, webs) in two passes, after FrightWorks: 1 = the solid part, in
// place; 2 = the faint part, later and without depth, so it hides nothing behind it. 0 = one pass.
int g_cutPass = 0;

// 16:9 output: the 640x480 guest frame is stretched over the whole TV buffer, and each draw's
// clip-space X is scaled by 3/4 so geometry keeps its true proportions. Perspective draws gain a
// wider field of view; small 2D draws (HUD, text, menu items) end up centred in 4:3 proportions;
// full-screen 2D quads (backgrounds, fades) stay full width. aspect_4x3.flag restores pillarboxing.
extern "C" { float g_wiiuPerspSqueeze = 1.0f; }
bool WidescreenEnabled()
{
    static const bool enabled = !(WiiUDebugFlag && WiiUDebugFlag("aspect_4x3"));
    return enabled;
}

// Full-width 2D: a textured picture (title/menu background) keeps its 4:3 shape with black side
// bars; a plain colour (fade, flash) or a small tiled/tint texture (the pause screen dims the
// scene with a 16x16 texture) still covers the whole screen.
bool FullWidth2DCoversScreen()
{
    const uint32_t map = g_ds->tev.stages[0].texMap;
    return !(map < 8u && g_ds->images[map].valid &&
             (g_ds->images[map].width > 64u || g_ds->images[map].height > 64u));
}

// The same squeeze for an orthographic draw transformed by the vertex shader: on its matrix.
void ApplyWidescreenToOrthoXf(float* xf, const Vertex* vertices, uint32_t count)
{
    if (!WidescreenEnabled() || count == 0) return;
    float minX = 1e9f, maxX = -1e9f;
    for (uint32_t i = 0; i < count; ++i) {
        const float* p = vertices[i].position;
        const float x = xf[0] * p[0] + xf[1] * p[1] + xf[2] * p[2] + xf[3];
        minX = std::min(minX, x);
        maxX = std::max(maxX, x);
    }
    if (minX <= -0.97f && maxX >= 0.97f && FullWidth2DCoversScreen()) return;
    for (int c = 0; c < 4; ++c) xf[c] *= 0.75f;
}

void ApplyWidescreenToVertices(Vertex* vertices, uint32_t count)
{
    if (!WidescreenEnabled() || count == 0) return;
    bool ortho = true;
    float minX = 1e9f, maxX = -1e9f;
    for (uint32_t i = 0; i < count; ++i) {
        const float w = vertices[i].position[3];
        if (w != 1.0f) { ortho = false; break; }
        minX = std::min(minX, vertices[i].position[0]);
        maxX = std::max(maxX, vertices[i].position[0]);
    }
    // Perspective draws: the game's cameras already project for 16:9 (WiiUCameraSetViewWindow),
    // unless wide_squeeze.flag asks for the old squeeze of the 4:3 projection.
    static const bool squeezePerspective = WiiUDebugFlag && WiiUDebugFlag("wide_squeeze");
    if (!ortho && !squeezePerspective) return;  // squeezed in the transform (gx_transform.cpp XSqueeze)
    if (ortho && minX <= -0.97f && maxX >= 0.97f && FullWidth2DCoversScreen()) return;
    for (uint32_t i = 0; i < count; ++i) vertices[i].position[0] *= 0.75f;
}

bool ApplyGameViewportAndScissor()
{
    GX2ColorBuffer* target = WHBGfxGetTVColourBuffer();
    if (target == nullptr || target->surface.width == 0 || target->surface.height == 0) {
        return false;
    }

    constexpr float kGuestWidth = 640.0f;
    constexpr float kGuestHeight = 480.0f;
    const float fitScale = std::min(static_cast<float>(target->surface.width) / kGuestWidth,
                                    static_cast<float>(target->surface.height) / kGuestHeight);
    const bool wide = WidescreenEnabled();
    const float scaleX = wide ? static_cast<float>(target->surface.width) / kGuestWidth : fitScale;
    const float scale = wide ? static_cast<float>(target->surface.height) / kGuestHeight : fitScale;
    const float offsetX = (static_cast<float>(target->surface.width) - kGuestWidth * scaleX) * 0.5f;
    const float offsetY = (static_cast<float>(target->surface.height) - kGuestHeight * scale) * 0.5f;

    float guestViewport[6]{};
    std::memcpy(guestViewport, g_ds->viewport, sizeof(guestViewport));
    float x = guestViewport[0], y = guestViewport[1];
    float width = guestViewport[2], height = guestViewport[3];
    float nearZ = guestViewport[4], farZ = guestViewport[5];
    if (width <= 0.0f || height <= 0.0f) {
        x = 0.0f; y = 0.0f; width = kGuestWidth; height = kGuestHeight;
        nearZ = 0.0f; farZ = 1.0f;
    }

    GX2SetViewport(offsetX + x * scaleX, offsetY + y * scale,
                   width * scaleX, height * scale, nearZ, farZ);

    int32_t guestScissor[4]{};
    std::memcpy(guestScissor, g_ds->scissor, sizeof(guestScissor));
    int32_t sx = guestScissor[0], sy = guestScissor[1];
    int32_t sw = guestScissor[2], sh = guestScissor[3];
    if (sw <= 0 || sh <= 0) {
        sx = 0; sy = 0; sw = static_cast<int32_t>(kGuestWidth); sh = static_cast<int32_t>(kGuestHeight);
    }
    const int32_t targetX = static_cast<int32_t>(offsetX + static_cast<float>(sx) * scaleX);
    const int32_t targetY = static_cast<int32_t>(offsetY + static_cast<float>(sy) * scale);
    const int32_t targetW = static_cast<int32_t>(static_cast<float>(sw) * scaleX);
    const int32_t targetH = static_cast<int32_t>(static_cast<float>(sh) * scale);
    GX2SetScissor(static_cast<uint32_t>(std::max(0, targetX)),
                  static_cast<uint32_t>(std::max(0, targetY)),
                  static_cast<uint32_t>(std::max(0, std::min(targetW, static_cast<int32_t>(target->surface.width)))),
                  static_cast<uint32_t>(std::max(0, std::min(targetH, static_cast<int32_t>(target->surface.height)))));
    return true;
}

bool EnsureVertexCapacity(uint32_t needed)
{
    if (needed <= g_vertexCapacity) {
        return true;
    }

    uint32_t capacity = std::max(64u, g_vertexCapacity);
    while (capacity < needed) {
        if (capacity > 0x7FFFFFFFu / 2u) {
            return false;
        }
        capacity *= 2u;
    }

    if (g_vertexCapacity != 0) {
        GX2RDestroyBufferEx(&g_vertexBuffer, GX2R_RESOURCE_BIND_NONE);
        g_vertexBuffer = {};
    }

    g_vertexBuffer.flags = GX2R_RESOURCE_BIND_VERTEX_BUFFER |
                           GX2R_RESOURCE_USAGE_CPU_READ |
                           GX2R_RESOURCE_USAGE_CPU_WRITE |
                           GX2R_RESOURCE_USAGE_GPU_READ;
    g_vertexBuffer.elemSize = sizeof(Vertex);
    g_vertexBuffer.elemCount = capacity;
    if (!GX2RCreateBuffer(&g_vertexBuffer)) {
        g_vertexBuffer = {};
        g_vertexCapacity = 0;
        return false;
    }
    g_vertexCapacity = capacity;
    return true;
}

OSMutex g_evictedMutex;
std::vector<uint64_t> g_evictedKeys;  // render thread -> game thread: keys no longer on the GPU
void QueueEvictedKey(uint64_t key)
{
    OSLockMutex(&g_evictedMutex);
    g_evictedKeys.push_back(key);
    OSUnlockMutex(&g_evictedMutex);
}

// A picture made on the PC, in GPU memory (see HdThreadMain). Textures with the same content share one.
struct HdLoaded {
    enum State : uint32_t { Queued, Reading, Ready, Failed };
    const struct HdPicture* picture = nullptr;
    GX2Surface surface{};
    void* block = nullptr;
    volatile uint32_t state = Queued;
    uint32_t users = 0;  // textures showing it or waiting for it; render thread
    bool keep = false;   // belongs to the level being played
};
void ReleaseTexture(CachedTexture& entry)
{
    if (entry.shared != nullptr) { --entry.shared->users; entry.shared = nullptr; }  // freed by ShowHdPictures
    else RetireSurface(entry.texture.surface);
}

// Free textures not used for a couple of frames until `incoming` more bytes fit the budget.
void EvictTextureCache(uint32_t incoming)
{
    if (g_textureCacheBytes + incoming <= kTextureCacheBudget) return;
    const uint32_t now = WiiU::GX2Presentation::RenderedFrames();
    std::vector<std::pair<uint32_t, uint64_t>> candidates;
    for (const auto& [key, entry] : g_textureCache)
        if (entry.lastFrame + 2u < now) candidates.emplace_back(entry.lastFrame, key);
    std::sort(candidates.begin(), candidates.end());
    const uint64_t target = kTextureCacheBudget * 3u / 4u;
    for (const auto& [frame, key] : candidates) {
        if (g_textureCacheBytes + incoming <= target) break;
        auto it = g_textureCache.find(key);
        ReleaseTexture(it->second);
        g_textureCacheBytes -= it->second.bytes;
        QueueEvictedKey(key);
        g_textureCache.erase(it);
    }
}

// High-resolution pictures (hd.bin next to the wuhb, made on the PC from a texture pack). When the game opens a
// level's file, a thread on core 2 starts reading that level's pictures into GPU memory, so they are there when the
// level is first drawn; the first frame waits for the rest (WaitForHdPictures). A picture that is not there yet is
// swapped in when it arrives, and the game's own is shown until then. no_hd.flag: off.
extern "C" volatile uint32_t g_wiiuHdOn, g_wiiuFxaaOn;  // the options menu (settings_wiiu.cpp)
constexpr char kHdPackName[] = "/hd.bin";
struct HdPicture { uint64_t key; uint16_t w, h; uint8_t bc, levels; uint16_t pad; uint32_t sector, image, mips, pad2; };
static_assert(sizeof(HdPicture) == 32);
std::vector<HdPicture> g_hdPictures;  // sorted by key; fixed once the thread runs
int g_hdFile = -1;  // the loader thread's after start; plain reads, straight into place
OSMutex g_hdMutex;  // the pool's shape and the two queues
std::unordered_map<uint64_t, HdLoaded> g_hdPool;  // by content key; entries stay in place
std::vector<HdLoaded*> g_hdUrgent, g_hdAhead;  // being looked at now; for the level
size_t g_hdAheadNext = 0;
volatile uint32_t g_hdAheadLeft = 0;
std::vector<std::pair<uint64_t, HdLoaded*>> g_hdWaiting;  // render thread: textures showing the game's own until it is here
constexpr uint32_t kHdStackBytes = 32u * 1024u;
alignas(16) uint8_t g_hdStack[kHdStackBytes];
OSThread g_hdThread;
uint32_t g_hdShown = 0, g_hdAtOnce = 0;
volatile uint32_t g_hdFailed = 0;

// Which pictures each level holds (make: hd-teksturer/verktoy/nivaaer.py).
struct HdLevel { uint32_t name, first, count; };
struct HdLevelHead { uint32_t magic, levels, pictures, check; };
alignas(8) constexpr uint8_t kHdLevels[] = {
#include "hd_levels.inc"
};
constexpr uint32_t kBootLevel = 0x424F4F54u;  // "BOOT": pictures used everywhere
volatile uint32_t g_hdLevel = 0;      // the level file the game read last
volatile uint32_t g_hdLevelHere = 0;  // the one fetched
volatile uint32_t g_hdWaitLeft = 0;   // ms the picture may stand still for it
bool g_hdLevelsFit = false;           // the list was made for this hd.bin

const HdLevel* FindHdLevel(uint32_t name)
{
    const auto* head = reinterpret_cast<const HdLevelHead*>(kHdLevels);
    const auto* level = reinterpret_cast<const HdLevel*>(head + 1);
    for (uint32_t i = 0; i < head->levels; ++i) if (level[i].name == name) return &level[i];
    return nullptr;
}

// Loader thread: a new level's list. What only the last level had goes when nothing shows it any more.
void StartHdLevel(uint32_t name)
{
    const auto* head = reinterpret_cast<const HdLevelHead*>(kHdLevels);
    const auto* number = reinterpret_cast<const uint16_t*>(reinterpret_cast<const HdLevel*>(head + 1) + head->levels);
    uint32_t bytes = 0;
    OSLockMutex(&g_hdMutex);
    for (auto& [key, hd] : g_hdPool) hd.keep = false;
    g_hdAhead.clear();
    g_hdAheadNext = 0;
    const uint32_t names[2] = {kBootLevel, name};
    for (uint32_t n = 0; n < (name == kBootLevel ? 1u : 2u); ++n) {
        const HdLevel* level = FindHdLevel(names[n]);
        for (uint32_t i = 0; level != nullptr && i < level->count; ++i) {
            const HdPicture& p = g_hdPictures[number[level->first + i]];
            HdLoaded& hd = g_hdPool[p.key];
            hd.picture = &p;
            if (hd.state == HdLoaded::Queued && !hd.keep) { g_hdAhead.push_back(&hd); bytes += p.image + p.mips; }
            hd.keep = true;
        }
    }
    g_hdAheadLeft = static_cast<uint32_t>(g_hdAhead.size());
    static uint32_t last = 0;
    g_hdWaitLeft = name != last ? 6000u : 0u;  // not when it was only turned on again in the options
    last = name;
    g_hdLevelHere = name;
    OSUnlockMutex(&g_hdMutex);
    WiiUNativeLog("hd: level %c%c%c%c, fetching %u pictures, %u KB", int(name >> 24), int(name >> 16 & 255), int(name >> 8 & 255), int(name & 255),
                  unsigned(g_hdAheadLeft), unsigned(bytes >> 10));
}

void LoadHdPicture(HdLoaded& hd)
{
    const HdPicture& p = *hd.picture;
    GX2Surface& s = hd.surface;
    s = {};
    s.dim = GX2_SURFACE_DIM_TEXTURE_2D;
    s.width = p.w; s.height = p.h; s.depth = 1; s.mipLevels = p.levels;
    s.format = p.bc == 3u ? GX2_SURFACE_FORMAT_UNORM_BC3 : GX2_SURFACE_FORMAT_UNORM_BC1;
    s.aa = GX2_AA_MODE1X; s.use = GX2_SURFACE_USE_TEXTURE; s.tileMode = GX2_TILE_MODE_TILED_1D_THIN1;
    GX2CalcSurfaceSizeAndAlignment(&s);
    bool ok = s.imageSize == p.image && s.mipmapSize == p.mips;  // the file is laid out for the sizes GX2 uses
    if (!ok) {
        if (g_hdFailed < 8u) WiiUNativeLog("hd: %ux%u bc%u: GX2 wants %u+%u bytes, the file has %u+%u", p.w, p.h, p.bc, s.imageSize, s.mipmapSize, p.image, p.mips);
    } else {
        const uint32_t align = std::max<uint32_t>(s.alignment, 0x100u), mipsAt = (p.image + align - 1u) & ~(align - 1u);
        hd.block = MEMAllocFromDefaultHeapEx(mipsAt + p.mips, static_cast<int32_t>(align));
        ok = hd.block != nullptr;
        if (!ok) { if (g_hdFailed < 8u) WiiUNativeLog("hd: no memory for %ux%u", p.w, p.h); }
        else {
            s.image = hd.block;
            s.mipmaps = p.mips != 0 ? static_cast<uint8_t*>(hd.block) + mipsAt : nullptr;
            ok = lseek(g_hdFile, static_cast<off_t>(p.sector) * 512, SEEK_SET) >= 0;
        }
    }
    const auto read = [&](void* to, uint32_t bytes) {
        auto* at = static_cast<uint8_t*>(to);
        // Short reads: the game's own loading gets its turn in between.
        for (uint32_t done = 0; done < bytes && ok; ) {
            while (g_wiiuInBackground && !g_wiiuQuitting) OSSleepTicks(OSMillisecondsToTicks(20));
            if (g_wiiuQuitting) { ok = false; break; }
            const uint32_t n = std::min<uint32_t>(bytes - done, 128u * 1024u);
            ok = ::read(g_hdFile, at + done, n) == static_cast<ssize_t>(n);
            done += n;
        }
        if (ok) DCFlushRange(to, bytes);
    };
    if (ok) read(s.image, p.image);
    if (ok && p.mips != 0) read(s.mipmaps, p.mips);
    if (!ok) ++g_hdFailed;
    __sync_synchronize();
    hd.state = ok ? HdLoaded::Ready : HdLoaded::Failed;
}

int HdThreadMain(int, void*)
{
    OSTime started = 0;
    while (!g_wiiuQuitting) {
        HdLoaded* hd = nullptr;
        if (!g_wiiuInBackground) {
            const uint32_t level = g_hdLevel;
            if (g_hdLevelsFit && g_wiiuHdOn != 0 && level != 0 && level != g_hdLevelHere) { StartHdLevel(level); started = OSGetTime(); }
            OSLockMutex(&g_hdMutex);
            while (hd == nullptr && !g_hdUrgent.empty()) {
                hd = g_hdUrgent.front();
                g_hdUrgent.erase(g_hdUrgent.begin());
                if (hd->state != HdLoaded::Queued) hd = nullptr;
            }
            const bool urgent = hd != nullptr;
            while (hd == nullptr && g_hdAheadNext < g_hdAhead.size()) {
                hd = g_hdAhead[g_hdAheadNext++];
                if (hd->state != HdLoaded::Queued) hd = nullptr;
            }
            const bool ahead = hd != nullptr && !urgent;
            const uint32_t left = static_cast<uint32_t>(g_hdAhead.size() - g_hdAheadNext) + (ahead ? 1u : 0u);
            const bool finished = g_hdAheadLeft != 0 && left == 0;
            if (hd != nullptr) hd->state = HdLoaded::Reading;
            g_hdAheadLeft = left;
            OSUnlockMutex(&g_hdMutex);
            if (finished) WiiUNativeLog("hd: level here after %u ms", static_cast<unsigned>(OSTicksToMilliseconds(OSGetTime() - started)));
        }
        if (hd == nullptr) { OSSleepTicks(OSMillisecondsToTicks(20)); continue; }
        LoadHdPicture(*hd);
        static const bool slow = WiiUDebugFlag && WiiUDebugFlag("hd_slow");  // Cemu only: about the console's speed
        if (slow) OSSleepTicks(OSMillisecondsToTicks(70));
    }
    return 0;
}

bool HdPack()
{
    static bool tried = false;
    if (tried) return !g_hdPictures.empty();
    tried = true;
    g_hdFile = ::open((std::string(WiiUDataFolder()) + kHdPackName).c_str(), O_RDONLY);
    if (g_hdFile < 0) { WiiUNativeLog("hd: no hd.bin"); return false; }
    const uint64_t size = static_cast<uint64_t>(lseek(g_hdFile, 0, SEEK_END));
    lseek(g_hdFile, 0, SEEK_SET);
    uint32_t head[4] = {};
    auto* block = static_cast<uint8_t*>(MEMAllocFromDefaultHeapEx(512u, 64));
    bool ok = block != nullptr && ::read(g_hdFile, block, 512u) == 512;
    if (ok) std::memcpy(head, block, sizeof(head));
    if (block != nullptr) MEMFreeToDefaultHeap(block);
    ok = ok && head[0] == 0x4E484431u && head[1] != 0 && head[1] <= 8192u;
    if (ok) {
        const uint32_t bytes = head[1] * static_cast<uint32_t>(sizeof(HdPicture)), whole = (sizeof(head) + bytes + 511u) & ~511u;
        block = static_cast<uint8_t*>(MEMAllocFromDefaultHeapEx(whole, 64));
        ok = block != nullptr && lseek(g_hdFile, 0, SEEK_SET) == 0 && ::read(g_hdFile, block, whole) == static_cast<ssize_t>(whole);
        g_hdPictures.resize(head[1]);
        if (ok) std::memcpy(g_hdPictures.data(), block + sizeof(head), bytes);
        if (block != nullptr) MEMFreeToDefaultHeap(block);
        for (size_t i = 0; ok && i < g_hdPictures.size(); ++i) {
            const HdPicture& p = g_hdPictures[i];
            ok = (i == 0 || g_hdPictures[i - 1].key < p.key) && (p.bc == 1u || p.bc == 3u) && p.w != 0 && p.h != 0 && p.w <= 1024u && p.h <= 1024u &&
                 p.levels >= 1u && p.levels <= 11u && p.sector * 512ull + p.image + p.mips <= size;
        }
    }
    if (ok) {
        const auto* list = reinterpret_cast<const HdLevelHead*>(kHdLevels);
        uint32_t check = 0;
        for (const HdPicture& p : g_hdPictures) check ^= static_cast<uint32_t>(p.key >> 32) ^ static_cast<uint32_t>(p.key);
        g_hdLevelsFit = list->magic == 0x4E484C31u && list->pictures == head[1] && list->check == check;
        if (!g_hdLevelsFit) WiiUNativeLog("hd: another hd.bin than the level list was made for: nothing is fetched ahead");
        OSInitMutex(&g_hdMutex);
        ok = OSCreateThread(&g_hdThread, HdThreadMain, 0, nullptr, g_hdStack + kHdStackBytes, kHdStackBytes, 20, OS_THREAD_ATTRIB_AFFINITY_CPU2);
    }
    WiiUNativeLog("hd: %u pictures%s", ok ? head[1] : 0u, ok ? "" : " (hd.bin is damaged)");
    if (!ok) { g_hdPictures.clear(); ::close(g_hdFile); g_hdFile = -1; return false; }
    OSSetThreadName(&g_hdThread, "scooby-hd");
    WiiUEndsAtExit(&g_hdThread);
    OSResumeThread(&g_hdThread);
    return true;
}

void SeeThroughParts(const std::vector<uint8_t>& rgba, CachedTexture& entry)
{
    uint32_t clear = 0, solid = 0, all = 0, full = 0;
    for (size_t i = 3; i < rgba.size(); i += 4, ++all) { clear += rgba[i] < 16u; solid += rgba[i] > 200u; full += rgba[i] >= 250u; }
    entry.cutOut = clear * 20u > all && solid * 20u > all;  // over 5 % of each
    entry.solid = full == all;
}

// Render thread: a new level's first pictures. The loading picture stays up, and the game stands still, until the rest are here.
void WaitForHdPictures()
{
    const OSTime start = OSGetTime();
    uint32_t waited = 0;
    WiiUHoldForPictures(true);
    while (g_hdAheadLeft != 0 && waited < g_hdWaitLeft && !g_wiiuInBackground && !g_wiiuQuitting && g_wiiuHdOn != 0) {
        OSSleepTicks(OSMillisecondsToTicks(4));
        waited = static_cast<uint32_t>(OSTicksToMilliseconds(OSGetTime() - start));
    }
    WiiUHoldForPictures(false);
    g_hdWaitLeft = 0;  // once a level
    WiiUNativeLog("hd: the picture waited %u ms, %u still to come", unsigned(waited), unsigned(g_hdAheadLeft));
}

// Render thread: the picture for this content, if it is in memory.
HdLoaded* ReadyHdPicture(uint64_t contentKey)
{
    if (contentKey == 0 || g_wiiuHdOn == 0 || g_hdPictures.empty()) return nullptr;
    OSLockMutex(&g_hdMutex);
    const auto it = g_hdPool.find(contentKey);
    HdLoaded* hd = it != g_hdPool.end() ? &it->second : nullptr;
    OSUnlockMutex(&g_hdMutex);
    if (hd == nullptr) return nullptr;
    if (hd->state <= HdLoaded::Reading && hd->keep && g_hdWaitLeft != 0) WaitForHdPictures();
    return hd->state == HdLoaded::Ready ? hd : nullptr;
}

// Render thread: `entry` shows this picture from now on.
void UseHdPicture(CachedTexture& entry, HdLoaded* hd)
{
    const GX2Surface& s = hd->surface;
    GX2Invalidate(GX2_INVALIDATE_MODE_TEXTURE, s.image, s.imageSize);
    if (s.mipmapSize != 0) GX2Invalidate(GX2_INVALIDATE_MODE_TEXTURE, s.mipmaps, s.mipmapSize);
    entry.texture = {};
    entry.texture.surface = s;
    entry.texture.viewNumMips = s.mipLevels;
    entry.texture.viewNumSlices = 1;
    entry.texture.compMap = 0x00010203u;
    GX2InitTextureRegs(&entry.texture);
    entry.bytes = s.imageSize + s.mipmapSize;
    entry.hd = true;
    entry.shared = hd;
    ++hd->users;
    g_textureCacheBytes += entry.bytes;
    ++g_hdShown;
}

// Render thread, just after the game's own picture went up.
void RequestHdPicture(uint64_t cacheKey, uint64_t contentKey)
{
    if (contentKey == 0 || g_wiiuHdOn == 0 || !HdPack()) return;
    const auto found = std::lower_bound(g_hdPictures.begin(), g_hdPictures.end(), contentKey,
                                        [](const HdPicture& p, uint64_t key) { return p.key < key; });
    if (found == g_hdPictures.end() || found->key != contentKey) return;
    for (const auto& waiting : g_hdWaiting) if (waiting.first == cacheKey) return;
    OSLockMutex(&g_hdMutex);
    HdLoaded& hd = g_hdPool[contentKey];
    hd.picture = &*found;
    if (hd.state == HdLoaded::Queued) g_hdUrgent.push_back(&hd);
    ++hd.users;
    OSUnlockMutex(&g_hdMutex);
    g_hdWaiting.emplace_back(cacheKey, &hd);
}

// Render thread, between two frames.
void ShowHdPictures()
{
    // Turned on or off in the options: on asks for the large pictures again; off asks the game for its own pictures,
    // which take the place of the large ones as they arrive (UploadTexture).
    if (g_wiiuHdOn != 0 && !HdPack()) return;
    static uint32_t was = g_wiiuHdOn;
    if (const uint32_t on = g_wiiuHdOn; on != was) {
        was = on;
        std::vector<std::pair<uint64_t, uint64_t>> keys;
        for (const auto& [key, entry] : g_textureCache)
            if (entry.contentKey != 0 && entry.hd != (on != 0)) keys.emplace_back(key, entry.contentKey);
        for (const auto& [key, content] : keys) if (on != 0) RequestHdPicture(key, content); else QueueEvictedKey(key);
        if (on == 0 && !g_hdPictures.empty()) {
            OSLockMutex(&g_hdMutex);
            for (auto& [key, hd] : g_hdPool) hd.keep = false;
            g_hdAhead.clear(); g_hdAheadNext = 0; g_hdAheadLeft = 0;
            g_hdLevelHere = 0;  // fetched again when it is turned on
            OSUnlockMutex(&g_hdMutex);
        }
        WiiUNativeLog("hd: turned %s, %u textures", on != 0 ? "on" : "off", unsigned(keys.size()));
    }
    if (g_hdPictures.empty()) return;
    const bool waited = !g_hdWaiting.empty();
    for (size_t i = 0; i < g_hdWaiting.size(); ) {
        const auto [cacheKey, hd] = g_hdWaiting[i];
        if (hd->state <= HdLoaded::Reading) { ++i; continue; }
        g_hdWaiting.erase(g_hdWaiting.begin() + static_cast<std::ptrdiff_t>(i));
        --hd->users;
        const auto it = g_textureCache.find(cacheKey);
        if (hd->state != HdLoaded::Ready || it == g_textureCache.end() || it->second.hd || g_wiiuHdOn == 0) continue;
        CachedTexture& entry = it->second;
        ReleaseTexture(entry);
        g_textureCacheBytes -= entry.bytes;
        UseHdPicture(entry, hd);
        for (auto& slot : g_nativeTextureSlots) if (slot.valid && slot.borrowed && slot.key == cacheKey) slot = {};
    }
    // Once a second: free what neither the level nor any texture needs.
    static uint32_t frames = 0;
    if (++frames % 30u == 0u) {
        OSLockMutex(&g_hdMutex);
        for (auto it = g_hdPool.begin(); it != g_hdPool.end(); ) {
            HdLoaded& hd = it->second;
            if (hd.keep || hd.users != 0 || hd.state == HdLoaded::Reading ||
                std::find(g_hdUrgent.begin(), g_hdUrgent.end(), &hd) != g_hdUrgent.end() ||
                std::find(g_hdAhead.begin() + static_cast<std::ptrdiff_t>(g_hdAheadNext), g_hdAhead.end(), &hd) != g_hdAhead.end()) { ++it; continue; }
            if (hd.block != nullptr) RetireSurface(hd.surface, hd.block);
            it = g_hdPool.erase(it);
        }
        OSUnlockMutex(&g_hdMutex);
        CollectRetiredSurfaces(false);
    }
    static uint32_t logged = 0;
    if (g_hdWaiting.empty() && g_hdAheadLeft == 0 && (waited || frames % 300u == 0u) && g_hdShown != logged) {
        logged = g_hdShown;
        uint64_t pool = 0;
        OSLockMutex(&g_hdMutex);
        for (const auto& [key, hd] : g_hdPool) if (hd.block != nullptr) pool += hd.picture->image + hd.picture->mips;
        OSUnlockMutex(&g_hdMutex);
        WiiUNativeLog("hd: %u shown so far, %u of them at once, %u failed, textures use %u MB, pictures in memory %u MB", g_hdShown, g_hdAtOnce,
                      unsigned(g_hdFailed), unsigned(g_textureCacheBytes >> 20), unsigned(pool >> 20));
    }
}

struct TexUpload {
    uint64_t key = 0;
    uint64_t contentKey = 0;  // 0: no high-resolution version is looked for
    uint32_t width = 0, height = 0;
    std::vector<uint8_t> rgba;
    std::vector<std::vector<uint8_t>> mips;
};

// Render thread: put the decoded pixels the game thread queued for `up.key` on the GPU.
uint32_t g_ftDrawCmds = 0, g_ftDrawn = 0, g_ftUploads = 0, g_ftUploadFails = 0, g_ftClears = 0;
uint32_t g_ftBigUploads = 0, g_ftBigBlack = 0;
bool UploadTexture(TexUpload& up)
{
    if (const auto old = g_textureCache.find(up.key); old != g_textureCache.end()) {
        if (!old->second.hd || g_wiiuHdOn != 0) return true;
        if (up.rgba.empty()) return true;  // the large one stays until the game's own is here
        ReleaseTexture(old->second);
        g_textureCacheBytes -= old->second.bytes;
        g_textureCache.erase(old);
        for (auto& slot : g_nativeTextureSlots) if (slot.valid && slot.borrowed && slot.key == up.key) slot = {};
    }
    if (up.rgba.empty()) { QueueEvictedKey(up.key); return false; }
    if (HdLoaded* hd = ReadyHdPicture(up.contentKey)) {  // here already: the game's own never shows
        CachedTexture entry{};
        entry.contentKey = up.contentKey;
        SeeThroughParts(up.rgba, entry);
        entry.lastFrame = WiiU::GX2Presentation::RenderedFrames();
        EvictTextureCache(hd->picture->image + hd->picture->mips);
        UseHdPicture(entry, hd);
        g_textureCache.emplace(up.key, entry);
        ++g_hdAtOnce;
        return true;
    }
    if (up.width >= 512u) {  // frame_trace: is a big (movie) frame black before it reaches the GPU?
        ++g_ftBigUploads;
        bool any = false;
        for (size_t i = 0; i + 3 < up.rgba.size() && !any; i += 4u * 997u)
            any = (up.rgba[i] | up.rgba[i + 1] | up.rgba[i + 2]) != 0;
        if (!any) ++g_ftBigBlack;
    }
    CollectRetiredSurfaces(false);
    const uint32_t mipLevels = 1u + static_cast<uint32_t>(up.mips.size());
    GX2Surface surface{};
    surface.dim = GX2_SURFACE_DIM_TEXTURE_2D;
    surface.width = up.width;
    surface.height = up.height;
    surface.depth = 1;
    surface.mipLevels = mipLevels;
    surface.format = GX2_SURFACE_FORMAT_UNORM_R8_G8_B8_A8;
    surface.aa = GX2_AA_MODE1X;
    surface.use = GX2_SURFACE_USE_TEXTURE;
    surface.tileMode = GX2_TILE_MODE_DEFAULT;
    GX2CalcSurfaceSizeAndAlignment(&surface);
    if (!GX2RCreateSurface(
            &surface, static_cast<GX2RResourceFlags>(GX2R_RESOURCE_BIND_TEXTURE |
                GX2R_RESOURCE_USAGE_GPU_READ | GX2R_RESOURCE_USAGE_GPU_WRITE))) {
        QueueEvictedKey(up.key);
        return false;
    }

    std::vector<GX2Surface> stagingSurfaces;
    stagingSurfaces.reserve(mipLevels);
    bool uploadOk = true;
    for (uint32_t level = 0; level < mipLevels && uploadOk; ++level) {
        const uint32_t levelWidth = std::max(1u, up.width >> level);
        const uint32_t levelHeight = std::max(1u, up.height >> level);
        const auto& pixels = level == 0u ? up.rgba : up.mips[level - 1u];
        if (pixels.size() != static_cast<size_t>(levelWidth) * levelHeight * 4u) {
            uploadOk = false;
            break;
        }

        GX2Surface staging{};
        staging.dim = GX2_SURFACE_DIM_TEXTURE_2D;
        staging.width = levelWidth;
        staging.height = levelHeight;
        staging.depth = 1;
        staging.mipLevels = 1;
        staging.format = GX2_SURFACE_FORMAT_UNORM_R8_G8_B8_A8;
        staging.aa = GX2_AA_MODE1X;
        staging.use = GX2_SURFACE_USE_TEXTURE;
        staging.tileMode = GX2_TILE_MODE_LINEAR_ALIGNED;
        GX2CalcSurfaceSizeAndAlignment(&staging);
        if (staging.pitch < levelWidth || !GX2RCreateSurface(
                &staging, static_cast<GX2RResourceFlags>(GX2R_RESOURCE_BIND_TEXTURE |
                    GX2R_RESOURCE_USAGE_CPU_WRITE | GX2R_RESOURCE_USAGE_GPU_READ))) {
            uploadOk = false;
            break;
        }

        auto* destination = static_cast<uint8_t*>(
            GX2RLockSurfaceEx(&staging, 0, GX2R_RESOURCE_BIND_NONE));
        if (destination == nullptr) {
            GX2RDestroySurfaceEx(&staging, GX2R_RESOURCE_BIND_NONE);
            uploadOk = false;
            break;
        }
        for (uint32_t y = 0; y < levelHeight; ++y) {
            std::memcpy(destination + static_cast<size_t>(y) * staging.pitch * 4u,
                        pixels.data() + static_cast<size_t>(y) * levelWidth * 4u,
                        static_cast<size_t>(levelWidth) * 4u);
        }
        GX2RUnlockSurfaceEx(&staging, 0, GX2R_RESOURCE_BIND_NONE);
        GX2CopySurface(&staging, 0, 0, &surface, level, 0);
        stagingSurfaces.push_back(staging);
    }

    // The copies above run later on the GPU; keep their sources alive until then.
    for (auto& staging : stagingSurfaces) {
        RetireSurface(staging);
    }
    if (!uploadOk) {
        RetireSurface(surface);
        QueueEvictedKey(up.key);
        return false;
    }

    // The GPU wrote the texture through its colour path (GX2CopySurface) into memory that may have
    // held another texture a moment ago: flush that and drop stale texture-cache lines, or the
    // console samples old data (Cemu has no such caches).
    GX2Invalidate(static_cast<GX2InvalidateMode>(GX2_INVALIDATE_MODE_COLOR_BUFFER | GX2_INVALIDATE_MODE_TEXTURE),
                  surface.image, surface.imageSize);
    if (surface.mipmaps != nullptr && surface.mipmapSize != 0)
        GX2Invalidate(static_cast<GX2InvalidateMode>(GX2_INVALIDATE_MODE_COLOR_BUFFER | GX2_INVALIDATE_MODE_TEXTURE),
                      surface.mipmaps, surface.mipmapSize);
    CachedTexture entry{};
    entry.texture.surface = surface;
    entry.texture.viewFirstMip = 0;
    entry.texture.viewNumMips = mipLevels;
    entry.texture.viewFirstSlice = 0;
    entry.texture.viewNumSlices = 1;
    entry.texture.compMap = 0x00010203u; // identity R,G,B,A swizzle (GX2 component selectors X=0 Y=1 Z=2 W=3)
    GX2InitTextureRegs(&entry.texture);
    entry.bytes = surface.imageSize + surface.mipmapSize;
    EvictTextureCache(entry.bytes);
    g_textureCacheBytes += entry.bytes;
    entry.lastFrame = WiiU::GX2Presentation::RenderedFrames();
    entry.contentKey = up.contentKey;
    SeeThroughParts(up.rgba, entry);
    g_textureCache.emplace(up.key, entry);
    RequestHdPicture(up.key, up.contentKey);
    return true;
}

bool EnsureNativeTexture(uint32_t map)
{
    if (map >= 8u || g_ds == nullptr) return false;
    const ImageMeta& image = g_ds->images[map];
    auto& slot = g_nativeTextureSlots[map];
    if (!image.valid) return false;
    if (image.efb) {
        const int index = image.efbIndex;
        if (index < 0 || !g_efbCopies[index].valid) return false;
        const auto& copy = g_efbCopies[index];
        if (slot.valid && slot.borrowed && slot.generation == image.generation &&
            slot.texture.surface.image == copy.texture.surface.image) return true;
        if (slot.valid && !slot.borrowed) RetireSurface(slot.texture.surface);
        slot = {};
        slot.texture = copy.texture;
        const auto wrapOf = [](uint32_t wrap) {
            return wrap == GX_REPEAT ? GX2_TEX_CLAMP_MODE_WRAP
                 : wrap == GX_MIRROR ? GX2_TEX_CLAMP_MODE_MIRROR : GX2_TEX_CLAMP_MODE_CLAMP;
        };
        GX2InitSampler(&slot.sampler, GX2_TEX_CLAMP_MODE_CLAMP, GX2_TEX_XY_FILTER_MODE_LINEAR);
        GX2InitSamplerClamping(&slot.sampler, wrapOf(image.wrapS), wrapOf(image.wrapT),
                               GX2_TEX_CLAMP_MODE_CLAMP);
        slot.generation = image.generation;
        slot.borrowed = true;
        slot.valid = true;
        return true;
    }
    if (slot.valid && slot.generation == image.generation && slot.key == image.cacheKey) {
        auto hit = g_textureCache.find(image.cacheKey);
        if (hit != g_textureCache.end()) {
            hit->second.lastFrame = WiiU::GX2Presentation::RenderedFrames();
            return true;
        }
    }
    CollectRetiredSurfaces(false);
    if (slot.valid && !slot.borrowed) RetireSurface(slot.texture.surface);
    slot = {};
    auto found = g_textureCache.find(image.cacheKey);
    if (found == g_textureCache.end()) return false;
    found->second.lastFrame = WiiU::GX2Presentation::RenderedFrames();
    slot.texture = found->second.texture;
    slot.borrowed = true;
    slot.key = image.cacheKey;
    const uint32_t mipLevels = slot.texture.surface.mipLevels;
    const auto mapWrap = [](uint32_t wrap) {
        switch (wrap) {
        case GX_REPEAT: return GX2_TEX_CLAMP_MODE_WRAP;
        case GX_MIRROR: return GX2_TEX_CLAMP_MODE_MIRROR;
        case GX_CLAMP:
        default: return GX2_TEX_CLAMP_MODE_CLAMP;
        }
    };
    const GX2TexClampMode wrapS = mapWrap(image.wrapS);
    const GX2TexClampMode wrapT = mapWrap(image.wrapT);
    const bool hd = found->second.hd;  // has mip levels the game's picture lacks: always use them
    const GX2TexXYFilterMode minFilter =
        hd || image.minFilter == GX_LINEAR || image.minFilter == GX_LIN_MIP_NEAR ||
        image.minFilter == GX_LIN_MIP_LIN
            ? GX2_TEX_XY_FILTER_MODE_LINEAR : GX2_TEX_XY_FILTER_MODE_POINT;
    const GX2TexXYFilterMode magFilter = image.magFilter == GX_LINEAR
        ? GX2_TEX_XY_FILTER_MODE_LINEAR : GX2_TEX_XY_FILTER_MODE_POINT;
    GX2TexMipFilterMode mipFilter = GX2_TEX_MIP_FILTER_MODE_NONE;
    if (mipLevels > 1u) {
        if (hd || image.minFilter == GX_NEAR_MIP_LIN || image.minFilter == GX_LIN_MIP_LIN)
            mipFilter = GX2_TEX_MIP_FILTER_MODE_LINEAR;
        else if (image.minFilter == GX_NEAR_MIP_NEAR || image.minFilter == GX_LIN_MIP_NEAR)
            mipFilter = GX2_TEX_MIP_FILTER_MODE_POINT;
    }
    GX2TexAnisoRatio aniso = GX2_TEX_ANISO_RATIO_NONE;
    if (image.maxAniso == GX_ANISO_2) aniso = GX2_TEX_ANISO_RATIO_2_TO_1;
    else if (image.maxAniso >= GX_ANISO_4) aniso = GX2_TEX_ANISO_RATIO_4_TO_1;
    GX2InitSampler(&slot.sampler, GX2_TEX_CLAMP_MODE_CLAMP, minFilter);
    GX2InitSamplerClamping(&slot.sampler, wrapS, wrapT, GX2_TEX_CLAMP_MODE_CLAMP);
    GX2InitSamplerXYFilter(&slot.sampler, magFilter, minFilter, aniso);
    GX2InitSamplerZMFilter(&slot.sampler, GX2_TEX_Z_FILTER_MODE_NONE, mipFilter);
    static const bool noMips = WiiUDebugFlag && WiiUDebugFlag("no_mips");
    GX2InitSamplerLOD(&slot.sampler, 0.0f, noMips ? 0.0f : static_cast<float>(mipLevels - 1u), 0.0f);
    slot.generation = image.generation;
    slot.valid = true;
    return true;
}

bool MapPrimitive(GXPrimitive primitive, GX2PrimitiveMode& mode, bool& expandQuads)
{
    expandQuads = false;
    switch (primitive) {
    case GX_QUADS:
        mode = GX2_PRIMITIVE_MODE_TRIANGLES;
        expandQuads = true;
        return true;
    case GX_TRIANGLES:
        mode = GX2_PRIMITIVE_MODE_TRIANGLES;
        return true;
    case GX_TRIANGLESTRIP:
        mode = GX2_PRIMITIVE_MODE_TRIANGLE_STRIP;
        return true;
    case GX_TRIANGLEFAN:
        mode = GX2_PRIMITIVE_MODE_TRIANGLE_FAN;
        return true;
    case GX_LINES:
        mode = GX2_PRIMITIVE_MODE_LINES;
        return true;
    case GX_LINESTRIP:
        mode = GX2_PRIMITIVE_MODE_LINE_STRIP;
        return true;
    case GX_POINTS:
        mode = GX2_PRIMITIVE_MODE_POINTS;
        return true;
    default:
        return false;
    }
}

uint32_t RecognizeTevPreset(const WiiU::GX2::TevStageState& stage, uint32_t stageIndex)
{
    if (stage.colorOp != GX_TEV_ADD || stage.colorBias != GX_TB_ZERO ||
        stage.colorScale != GX_CS_SCALE_1 || stage.colorClamp != GX_TRUE ||
        stage.colorOut != GX_TEVPREV || stage.alphaOp != GX_TEV_ADD ||
        stage.alphaBias != GX_TB_ZERO || stage.alphaScale != GX_CS_SCALE_1 ||
        stage.alphaClamp != GX_TRUE || stage.alphaOut != GX_TEVPREV) {
        return 0xFFFFFFFFu;
    }

    const uint32_t colorInput = stageIndex == 0u ? GX_CC_RASC : GX_CC_CPREV;
    const uint32_t alphaInput = stageIndex == 0u ? GX_CA_RASA : GX_CA_APREV;
    const auto colorIs = [&](uint32_t a, uint32_t b, uint32_t c, uint32_t d) {
        return stage.colorIn[0] == a && stage.colorIn[1] == b &&
               stage.colorIn[2] == c && stage.colorIn[3] == d;
    };
    const auto alphaIs = [&](uint32_t a, uint32_t b, uint32_t c, uint32_t d) {
        return stage.alphaIn[0] == a && stage.alphaIn[1] == b &&
               stage.alphaIn[2] == c && stage.alphaIn[3] == d;
    };

    if (colorIs(GX_CC_ZERO, GX_CC_TEXC, colorInput, GX_CC_ZERO) &&
        alphaIs(GX_CA_ZERO, GX_CA_TEXA, alphaInput, GX_CA_ZERO)) {
        return GX_MODULATE;
    }
    if (colorIs(colorInput, GX_CC_TEXC, GX_CC_TEXA, GX_CC_ZERO) &&
        alphaIs(GX_CA_ZERO, GX_CA_ZERO, GX_CA_ZERO, alphaInput)) {
        return GX_DECAL;
    }
    if (colorIs(colorInput, GX_CC_ONE, GX_CC_TEXC, GX_CC_ZERO) &&
        alphaIs(GX_CA_ZERO, GX_CA_TEXA, alphaInput, GX_CA_ZERO)) {
        return GX_BLEND;
    }
    if (colorIs(GX_CC_ZERO, GX_CC_ZERO, GX_CC_ZERO, GX_CC_TEXC) &&
        alphaIs(GX_CA_ZERO, GX_CA_ZERO, GX_CA_ZERO, GX_CA_TEXA)) {
        return GX_REPLACE;
    }
    if (colorIs(GX_CC_ZERO, GX_CC_ZERO, GX_CC_ZERO, colorInput) &&
        alphaIs(GX_CA_ZERO, GX_CA_ZERO, GX_CA_ZERO, alphaInput)) {
        return GX_PASSCLR;
    }
    return 0xFFFFFFFFu;
}

std::string TevSwizzle(const uint32_t* channels)
{
    static constexpr char kComponents[] = "rgba";
    std::string result;
    result.reserve(4u);
    for (uint32_t component = 0; component < 4u; ++component) {
        const uint32_t selected = channels[component] < 4u ? channels[component] : component;
        result.push_back(kComponents[selected]);
    }
    return result;
}

bool IsIdentityTevSwizzle(const uint32_t* channels)
{
    return channels[0] == 0u && channels[1] == 1u &&
           channels[2] == 2u && channels[3] == 3u;
}

constexpr uint32_t kExplicitTevArithmeticMode = 0x100u;

bool TevStageUsesTexture(const WiiU::GX2::TevStageState& stage)
{
    for (uint32_t input : stage.colorIn) {
        if (input == GX_CC_TEXC || input == GX_CC_TEXA) return true;
    }
    for (uint32_t input : stage.alphaIn) {
        if (input == GX_CA_TEXA) return true;
    }
    return false;
}

bool SupportsExplicitTevArithmetic(const WiiU::GX2::TevStageState& stage)
{
    const bool regularColor = stage.colorOp == GX_TEV_ADD || stage.colorOp == GX_TEV_SUB;
    const bool compareColor = stage.colorOp >= GX_TEV_COMP_R8_GT &&
                              stage.colorOp <= GX_TEV_COMP_RGB8_EQ;
    const bool regularAlpha = stage.alphaOp == GX_TEV_ADD || stage.alphaOp == GX_TEV_SUB;
    const bool compareAlpha = stage.alphaOp == GX_TEV_COMP_A8_GT ||
                              stage.alphaOp == GX_TEV_COMP_A8_EQ;
    if ((!regularColor && !compareColor) || (!regularAlpha && !compareAlpha) ||
        (regularColor && (stage.colorBias >= GX_MAX_TEVBIAS ||
                          stage.colorScale >= GX_MAX_TEVSCALE)) ||
        (regularAlpha && (stage.alphaBias >= GX_MAX_TEVBIAS ||
                          stage.alphaScale >= GX_MAX_TEVSCALE)) ||
        stage.colorOut >= GX_MAX_TEVREG || stage.alphaOut >= GX_MAX_TEVREG) {
        return false;
    }
    for (uint32_t input : stage.colorIn) {
        if (input > GX_CC_ZERO) return false;
    }
    for (uint32_t input : stage.alphaIn) {
        if (input > GX_CA_ZERO) return false;
    }
    return true;
}

std::string TevRegisterName(uint32_t id)
{
    switch (id) {
    case GX_TEVPREV: return "accumulated";
    case GX_TEVREG0: return "tevReg0";
    case GX_TEVREG1: return "tevReg1";
    case GX_TEVREG2: return "tevReg2";
    default: return {};
    }
}

std::string TevFloat(uint32_t value)
{
    return std::to_string(static_cast<float>(value) / 255.0f);
}

std::string TevKonstColor(uint32_t selector)
{
    if (selector <= GX_TEV_KCSEL_1_8) {
        return "vec3(" + std::to_string(static_cast<float>(8u - selector) / 8.0f) + ")";
    }
    if (selector >= GX_TEV_KCSEL_K0 && selector <= GX_TEV_KCSEL_K3) {
        return "uTev[" + std::to_string(3u + selector - GX_TEV_KCSEL_K0) + "].rgb";
    }
    if (selector >= GX_TEV_KCSEL_K0_R && selector <= GX_TEV_KCSEL_K3_A) {
        const uint32_t offset = selector - GX_TEV_KCSEL_K0_R;
        const uint32_t reg = offset & 3u;
        const uint32_t component = offset >> 2u;
        return "vec3(uTev[" + std::to_string(3u + reg) + "]." + "rgba"[component] + ")";
    }
    return {};
}

std::string TevKonstAlpha(uint32_t selector)
{
    if (selector <= GX_TEV_KASEL_1_8) {
        return std::to_string(static_cast<float>(8u - selector) / 8.0f);
    }
    if (selector >= GX_TEV_KASEL_K0_R && selector <= GX_TEV_KASEL_K3_A) {
        const uint32_t offset = selector - GX_TEV_KASEL_K0_R;
        const uint32_t reg = offset & 3u;
        const uint32_t component = offset >> 2u;
        return "uTev[" + std::to_string(3u + reg) + "]." + "rgba"[component];
    }
    return {};
}

std::string TevColorSource(uint32_t source, const std::string& texel,
                           const std::string& konst)
{
    switch (source) {
    case GX_CC_CPREV: return "accumulated.rgb";
    case GX_CC_APREV: return "vec3(accumulated.a)";
    case GX_CC_C0: return "tevReg0.rgb";
    case GX_CC_A0: return "vec3(tevReg0.a)";
    case GX_CC_C1: return "tevReg1.rgb";
    case GX_CC_A1: return "vec3(tevReg1.a)";
    case GX_CC_C2: return "tevReg2.rgb";
    case GX_CC_A2: return "vec3(tevReg2.a)";
    case GX_CC_TEXC: return texel + ".rgb";
    case GX_CC_TEXA: return "vec3(" + texel + ".a)";
    case GX_CC_RASC: return "raster.rgb";
    case GX_CC_RASA: return "vec3(raster.a)";
    case GX_CC_ONE: return "vec3(1.0)";
    case GX_CC_HALF: return "vec3(0.5)";
    case GX_CC_KONST: return konst;
    case GX_CC_ZERO: return "vec3(0.0)";
    default: return {};
    }
}

std::string TevAlphaSource(uint32_t source, const std::string& texel,
                           const std::string& konst)
{
    switch (source) {
    case GX_CA_APREV: return "accumulated.a";
    case GX_CA_A0: return "tevReg0.a";
    case GX_CA_A1: return "tevReg1.a";
    case GX_CA_A2: return "tevReg2.a";
    case GX_CA_TEXA: return texel + ".a";
    case GX_CA_RASA: return "raster.a";
    case GX_CA_KONST: return konst;
    case GX_CA_ZERO: return "0.0";
    default: return {};
    }
}

std::string TevBias(uint32_t bias)
{
    if (bias == GX_TB_ADDHALF) return " + 0.5";
    if (bias == GX_TB_SUBHALF) return " - 0.5";
    return {};
}

std::string TevScale(uint32_t scale)
{
    if (scale == GX_CS_SCALE_2) return " * 2.0";
    if (scale == GX_CS_SCALE_4) return " * 4.0";
    if (scale == GX_CS_DIVIDE_2) return " * 0.5";
    return {};
}

bool AppendExplicitTevArithmetic(std::string& shader,
                                 const WiiU::GX2::TevStageState& stage,
                                 const std::string& texel)
{
    const std::string konstColor = TevKonstColor(stage.konstColorSel);
    const std::string konstAlpha = TevKonstAlpha(stage.konstAlphaSel);
    const std::string colorA = TevColorSource(stage.colorIn[0], texel, konstColor);
    const std::string colorB = TevColorSource(stage.colorIn[1], texel, konstColor);
    const std::string colorC = TevColorSource(stage.colorIn[2], texel, konstColor);
    const std::string colorD = TevColorSource(stage.colorIn[3], texel, konstColor);
    const std::string alphaA = TevAlphaSource(stage.alphaIn[0], texel, konstAlpha);
    const std::string alphaB = TevAlphaSource(stage.alphaIn[1], texel, konstAlpha);
    const std::string alphaC = TevAlphaSource(stage.alphaIn[2], texel, konstAlpha);
    const std::string alphaD = TevAlphaSource(stage.alphaIn[3], texel, konstAlpha);
    const std::string colorOut = TevRegisterName(stage.colorOut);
    const std::string alphaOut = TevRegisterName(stage.alphaOut);
    if (colorA.empty() || colorB.empty() || colorC.empty() || colorD.empty() ||
        alphaA.empty() || alphaB.empty() || alphaC.empty() || alphaD.empty() ||
        colorOut.empty() || alphaOut.empty()) {
        return false;
    }

    std::string colorExpression;
    if (stage.colorOp == GX_TEV_ADD || stage.colorOp == GX_TEV_SUB) {
        const char* colorOperator = stage.colorOp == GX_TEV_SUB ? " - " : " + ";
        colorExpression = "((" + colorD + colorOperator +
            "mix(" + colorA + ", " + colorB + ", " + colorC + "))" +
            TevBias(stage.colorBias) + ")" + TevScale(stage.colorScale);
    } else {
        const std::string a8 = "round(clamp(" + colorA + ", 0.0, 1.0) * 255.0)";
        const std::string b8 = "round(clamp(" + colorB + ", 0.0, 1.0) * 255.0)";
        const bool equal = (stage.colorOp & 1u) != 0u;
        const uint32_t mode = (stage.colorOp - GX_TEV_COMP_R8_GT) >> 1u;
        std::string comparison;
        if (mode == 0u) {
            comparison = a8 + ".r " + (equal ? "==" : ">") + " " + b8 + ".r";
            colorExpression = colorD + " + (" + comparison + " ? " + colorC + " : vec3(0.0))";
        } else if (mode == 1u || mode == 2u) {
            const char* weights = mode == 1u ? "vec3(1.0, 256.0, 0.0)"
                                             : "vec3(1.0, 256.0, 65536.0)";
            comparison = "dot(" + a8 + ", " + weights + ") " + (equal ? "==" : ">") +
                         " dot(" + b8 + ", " + weights + ")";
            colorExpression = colorD + " + (" + comparison + " ? " + colorC + " : vec3(0.0))";
        } else {
            const char* function = equal ? "equal" : "greaterThan";
            colorExpression = colorD + " + mix(vec3(0.0), " + colorC + ", " +
                              function + "(" + a8 + ", " + b8 + "))";
        }
    }

    std::string alphaExpression;
    if (stage.alphaOp == GX_TEV_ADD || stage.alphaOp == GX_TEV_SUB) {
        const char* alphaOperator = stage.alphaOp == GX_TEV_SUB ? " - " : " + ";
        alphaExpression = "((" + alphaD + alphaOperator +
            "mix(" + alphaA + ", " + alphaB + ", " + alphaC + "))" +
            TevBias(stage.alphaBias) + ")" + TevScale(stage.alphaScale);
    } else {
        const std::string a8 = "round(clamp(" + alphaA + ", 0.0, 1.0) * 255.0)";
        const std::string b8 = "round(clamp(" + alphaB + ", 0.0, 1.0) * 255.0)";
        const char* comparison = stage.alphaOp == GX_TEV_COMP_A8_EQ ? " == " : " > ";
        alphaExpression = alphaD + " + (" + a8 + comparison + b8 +
                          " ? " + alphaC + " : 0.0)";
    }
    shader += "    { vec3 tevColor = " + colorExpression + ";\n";
    shader += "      float tevAlpha = " + alphaExpression + ";\n";
    if (stage.colorClamp == GX_TRUE) shader += "      tevColor = clamp(tevColor, 0.0, 1.0);\n";
    if (stage.alphaClamp == GX_TRUE) shader += "      tevAlpha = clamp(tevAlpha, 0.0, 1.0);\n";
    shader += "      " + colorOut + ".rgb = tevColor;\n";
    shader += "      " + alphaOut + ".a = tevAlpha; }\n";
    return true;
}

bool EnsureGeneratedTevProgram(uint32_t stageCount, const uint32_t* texCoords,
                               const uint32_t* modes,
                               const uint32_t textureSwizzles[16][4],
                               const uint32_t rasterSwizzles[16][4],
                               uint64_t stateSignature,
                               GeneratedTevProgram*& outProgram)
{
    outProgram = nullptr;
    if (stageCount < 1u || stageCount > 16u || texCoords == nullptr || modes == nullptr ||
        textureSwizzles == nullptr || rasterSwizzles == nullptr) {
        return false;
    }
    for (auto& generated : g_generatedTevPrograms) {
        bool stateMatches = generated.ready && generated.stageCount == stageCount &&
                            generated.stateSignature == stateSignature;
        for (uint32_t stage = 0; stateMatches && stage < stageCount; ++stage) {
            stateMatches = generated.texCoords[stage] == texCoords[stage] &&
                           generated.modes[stage] == modes[stage];
        }
        if (stateMatches) {
            outProgram = &generated;
            return true;
        }
    }

    std::string vertexSource =
        "#version 400 core\n"
        "layout(location = 0) in vec4 aPosition;\n"
        "layout(std140) uniform XfBlock { vec4 uXf[25]; };\n"
        "vec4 XfPos(vec4 p) { return vec4(dot(uXf[0], p), dot(uXf[1], p), dot(uXf[2], p), dot(uXf[3], p)); }\n"
        "vec2 XfTex(int n, vec2 t) { vec4 v = vec4(t, 1.0, 0.0); return vec2(dot(uXf[9 + 2 * n], v), dot(uXf[10 + 2 * n], v)); }\n"
        "vec4 XfColor(vec4 c) {\n"
        "    vec4 mat = mix(uXf[4], c, uXf[6]);\n"
        "    vec4 amb = clamp(mix(uXf[5], c, uXf[7]), 0.0, 1.0);\n"
        "    return clamp(mat * mix(vec4(1.0), amb, uXf[8]), 0.0, 1.0);\n"
        "}\n"
        "layout(location = 1) in vec4 aColor;\n"
        "out vec4 vColor;\n"
        "out float vFogDepth;\n";
    std::string vertexMain = "void main() {\n    gl_Position = XfPos(aPosition);\n    vColor = XfColor(aColor);\n    vFogDepth = gl_Position.z / max(abs(gl_Position.w), 0.000001);\n";
    std::string pixelSource =
        "#version 400 core\n"
        "in vec4 vColor;\n"
        "in float vFogDepth;\n"
        "out vec4 oColor;\n"
        "layout(std140) uniform TevBlock { vec4 uTev[9]; };\n";
    for (uint32_t coord = 0; coord < 8u; ++coord) {
        vertexSource += "layout(location = " + std::to_string(2u + coord) +
            ") in vec2 aTexCoord" + std::to_string(coord) + ";\n";
        vertexSource += "out vec2 vTexCoord" + std::to_string(coord) + ";\n";
        pixelSource += "in vec2 vTexCoord" + std::to_string(coord) + ";\n";
        vertexMain += "    vTexCoord" + std::to_string(coord) +
            " = XfTex(" + std::to_string(coord) + ", aTexCoord" + std::to_string(coord) + ");\n";
    }
    vertexMain += "}\n";
    vertexSource += vertexMain;
    for (uint32_t stage = 0; stage < stageCount; ++stage) {
        if (modes[stage] != GX_PASSCLR &&
            (modes[stage] != kExplicitTevArithmeticMode ||
             TevStageUsesTexture(g_ds->tev.stages[stage]))) {
            pixelSource += "uniform sampler2D uTexture" + std::to_string(stage) + ";\n";
        }
    }
    pixelSource += "void main() {\n    vec4 raster = vColor." +
        TevSwizzle(rasterSwizzles[0]) + ";\n";
    pixelSource += "    vec4 accumulated = raster;\n";
    for (uint32_t reg = 1u; reg < 4u; ++reg) {  // colour registers come from TevBlock (SetTevUniforms)
        pixelSource += "    vec4 tevReg" + std::to_string(reg - 1u) + " = uTev[" + std::to_string(reg - 1u) + "];\n";
    }
    for (uint32_t stage = 0; stage < stageCount; ++stage) {
        pixelSource += "    raster = vColor." + TevSwizzle(rasterSwizzles[stage]) + ";\n";
        const std::string stageId = std::to_string(stage);
        const std::string coordId = std::to_string(texCoords[stage]);
        const std::string sample = "texture(uTexture" + stageId + ", vTexCoord" +
            coordId + ")." + TevSwizzle(textureSwizzles[stage]);
        switch (modes[stage]) {
        case GX_MODULATE:
            pixelSource += "    accumulated *= " + sample + ";\n";
            break;
        case GX_DECAL:
            pixelSource += "    { vec4 texel = " + sample +
                "; accumulated.rgb = mix(accumulated.rgb, texel.rgb, texel.a); }\n";
            break;
        case GX_BLEND:
            pixelSource += "    { vec4 texel = " + sample +
                "; accumulated.rgb = accumulated.rgb * (vec3(1.0) - texel.rgb) + texel.rgb; accumulated.a *= texel.a; }\n";
            break;
        case GX_REPLACE:
            pixelSource += "    accumulated = " + sample + ";\n";
            break;
        case GX_PASSCLR:
            break;
        case kExplicitTevArithmeticMode:
            if (!AppendExplicitTevArithmetic(pixelSource,
                    g_ds->tev.stages[stage],
                    TevStageUsesTexture(g_ds->tev.stages[stage])
                        ? sample : "vec4(0.0)")) {
                return false;
            }
            break;
        default:
            return false;
        }
    }
    uint32_t currentFogType = GX_FOG_NONE;
    float currentFog[8]{};
    currentFogType = g_ds->fogType;
    std::memcpy(currentFog, g_ds->fog, sizeof(currentFog));
    if (currentFogType != GX_FOG_NONE) {
        const uint32_t fogFunction = currentFogType & 7u;
        const bool orthographic = (currentFogType & 8u) != 0u;
        const std::string nearZ = "uTev[7].z";
        const std::string farZ = "uTev[7].w";
        const std::string startZ = "uTev[7].x";
        const std::string endZ = "uTev[7].y";
        pixelSource += "    float fogNdc = clamp(vFogDepth, 0.0, 1.0);\n";
        if (orthographic) {
            pixelSource += "    float fogEye = " + nearZ + " + fogNdc * (" + farZ + " - " + nearZ + ");\n";
        } else {
            pixelSource += "    float fogEye = (" + nearZ + " * " + farZ + ") / max(" +
                farZ + " - fogNdc * (" + farZ + " - " + nearZ + "), 0.000001);\n";
        }
        pixelSource += "    float fogLinear = clamp((fogEye - " + startZ + ") / max(" +
            endZ + " - " + startZ + ", 0.000001), 0.0, 1.0);\n";
        if (fogFunction == 4u) pixelSource += "    float fogAmount = 1.0 - exp2(-8.0 * fogLinear);\n";
        else if (fogFunction == 5u) pixelSource += "    float fogAmount = 1.0 - exp2(-8.0 * fogLinear * fogLinear);\n";
        else if (fogFunction == 6u) pixelSource += "    float fogAmount = exp2(-8.0 * (1.0 - fogLinear));\n";
        else if (fogFunction == 7u) pixelSource += "    float fogAmount = exp2(-8.0 * (1.0 - fogLinear) * (1.0 - fogLinear));\n";
        else pixelSource += "    float fogAmount = fogLinear;\n";
        pixelSource += "    accumulated.rgb = mix(accumulated.rgb, uTev[8].rgb, clamp(fogAmount, 0.0, 1.0));\n";
    }
    pixelSource += "    oColor = accumulated;\n}\n";

    char diagnostic[1024]{};
    GX2ShaderCompiler::Program program{};
    if (!GX2ShaderCompiler::Compile(vertexSource.c_str(), pixelSource.c_str(),
                                    program, diagnostic, sizeof(diagnostic))) {
        return false;
    }
    GeneratedTevProgram generated{};
    generated.program = program;
    generated.stageCount = stageCount;
    for (uint32_t stage = 0; stage < stageCount; ++stage) {
        generated.texCoords[stage] = texCoords[stage];
        generated.modes[stage] = modes[stage];
    }
    generated.stateSignature = stateSignature;

    std::memset(&generated.group, 0, sizeof(generated.group));
    generated.group.vertexShader = generated.program.vertex;
    generated.group.pixelShader = generated.program.pixel;
    GX2Invalidate(GX2_INVALIDATE_MODE_CPU_SHADER, generated.program.vertex->program,
                  generated.program.vertex->size);
    GX2Invalidate(GX2_INVALIDATE_MODE_CPU_SHADER, generated.program.pixel->program,
                  generated.program.pixel->size);
    WHBGfxInitShaderAttribute(&generated.group, "aPosition", 0, 0,
                              GX2_ATTRIB_FORMAT_FLOAT_32_32_32_32);
    WHBGfxInitShaderAttribute(&generated.group, "aColor", 1, 0,
                              GX2_ATTRIB_FORMAT_FLOAT_32_32_32_32);
    for (uint32_t coord = 0; coord < 8u; ++coord) {
        const std::string name = "aTexCoord" + std::to_string(coord);
        WHBGfxInitShaderAttribute(&generated.group, name.c_str(), 2u + coord, 0,
                                  GX2_ATTRIB_FORMAT_FLOAT_32_32);
    }
    WHBGfxInitFetchShader(&generated.group);
    generated.ready = true;
    if (g_generatedTevPrograms.size() >= kGeneratedTevProgramCacheLimit) {
        FreeGeneratedTevProgram(g_generatedTevPrograms.front());
        g_generatedTevPrograms.erase(g_generatedTevPrograms.begin());
    }
    g_generatedTevPrograms.push_back(generated);
    outProgram = &g_generatedTevPrograms.back();
    return true;
}
} // namespace

bool Initialize()
{
    if (g_initialized) {
        return true;
    }
    if (!GX2ShaderCompiler::Initialize()) {
        return false;
    }

    char diagnostic[1024]{};
    if (!GX2ShaderCompiler::Compile(kVertexShader, kPixelShader, g_program,
                                    diagnostic, sizeof(diagnostic))) {
        GX2ShaderCompiler::Shutdown();
        return false;
    }

    std::memset(&g_shaderGroup, 0, sizeof(g_shaderGroup));
    g_shaderGroup.vertexShader = g_program.vertex;
    g_shaderGroup.pixelShader = g_program.pixel;
    GX2Invalidate(GX2_INVALIDATE_MODE_CPU_SHADER, g_program.vertex->program,
                  g_program.vertex->size);
    GX2Invalidate(GX2_INVALIDATE_MODE_CPU_SHADER, g_program.pixel->program,
                  g_program.pixel->size);
    WHBGfxInitShaderAttribute(&g_shaderGroup, "aPosition", 0, 0,
                              GX2_ATTRIB_FORMAT_FLOAT_32_32_32_32);
    WHBGfxInitShaderAttribute(&g_shaderGroup, "aColor", 1, 0,
                              GX2_ATTRIB_FORMAT_FLOAT_32_32_32_32);
    WHBGfxInitFetchShader(&g_shaderGroup);

    if (!GX2ShaderCompiler::Compile(kTexturedVertexShader, kTexturedPixelShader, g_texturedProgram,
                                    diagnostic, sizeof(diagnostic))) {
        GX2ShaderCompiler::Free(g_program);
        GX2ShaderCompiler::Shutdown();
        return false;
    }
    std::memset(&g_texturedShaderGroup, 0, sizeof(g_texturedShaderGroup));
    g_texturedShaderGroup.vertexShader = g_texturedProgram.vertex;
    g_texturedShaderGroup.pixelShader = g_texturedProgram.pixel;
    GX2Invalidate(GX2_INVALIDATE_MODE_CPU_SHADER, g_texturedProgram.vertex->program,
                  g_texturedProgram.vertex->size);
    GX2Invalidate(GX2_INVALIDATE_MODE_CPU_SHADER, g_texturedProgram.pixel->program,
                  g_texturedProgram.pixel->size);
    WHBGfxInitShaderAttribute(&g_texturedShaderGroup, "aPosition", 0, 0,
                              GX2_ATTRIB_FORMAT_FLOAT_32_32_32_32);
    WHBGfxInitShaderAttribute(&g_texturedShaderGroup, "aColor", 1, 0,
                              GX2_ATTRIB_FORMAT_FLOAT_32_32_32_32);
    WHBGfxInitShaderAttribute(&g_texturedShaderGroup, "aTexCoord", 2, 0,
                              GX2_ATTRIB_FORMAT_FLOAT_32_32);
    WHBGfxInitFetchShader(&g_texturedShaderGroup);
    const char* presetShaders[] = {kDecalPixelShader, kBlendPixelShader, kReplacePixelShader, kPassColorPixelShader};
    for (size_t i=0; i<g_texturedPresetPrograms.size(); ++i) {
        if (!GX2ShaderCompiler::Compile(kTexturedVertexShader, presetShaders[i],
                g_texturedPresetPrograms[i], diagnostic, sizeof(diagnostic))) {
            for (auto& program : g_texturedPresetPrograms) GX2ShaderCompiler::Free(program);
            GX2ShaderCompiler::Free(g_texturedProgram);
            GX2ShaderCompiler::Free(g_program);
            GX2ShaderCompiler::Shutdown();
            return false;
        }
        GX2Invalidate(GX2_INVALIDATE_MODE_CPU_SHADER, g_texturedPresetPrograms[i].vertex->program,
                      g_texturedPresetPrograms[i].vertex->size);
        GX2Invalidate(GX2_INVALIDATE_MODE_CPU_SHADER, g_texturedPresetPrograms[i].pixel->program,
                      g_texturedPresetPrograms[i].pixel->size);
    }
    if (!GX2ShaderCompiler::Compile(kTwoStageModulateVertexShader, kTwoStageModulatePixelShader,
                                    g_twoStageModulateProgram, diagnostic, sizeof(diagnostic))) {
        for (auto& program : g_texturedPresetPrograms) GX2ShaderCompiler::Free(program);
        GX2ShaderCompiler::Free(g_texturedProgram);
        GX2ShaderCompiler::Free(g_program);
        GX2ShaderCompiler::Shutdown();
        return false;
    }
    std::memset(&g_twoStageModulateShaderGroup, 0, sizeof(g_twoStageModulateShaderGroup));
    g_twoStageModulateShaderGroup.vertexShader = g_twoStageModulateProgram.vertex;
    g_twoStageModulateShaderGroup.pixelShader = g_twoStageModulateProgram.pixel;
    GX2Invalidate(GX2_INVALIDATE_MODE_CPU_SHADER, g_twoStageModulateProgram.vertex->program,
                  g_twoStageModulateProgram.vertex->size);
    GX2Invalidate(GX2_INVALIDATE_MODE_CPU_SHADER, g_twoStageModulateProgram.pixel->program,
                  g_twoStageModulateProgram.pixel->size);
    WHBGfxInitShaderAttribute(&g_twoStageModulateShaderGroup, "aPosition", 0, 0,
                              GX2_ATTRIB_FORMAT_FLOAT_32_32_32_32);
    WHBGfxInitShaderAttribute(&g_twoStageModulateShaderGroup, "aColor", 1, 0,
                              GX2_ATTRIB_FORMAT_FLOAT_32_32_32_32);
    WHBGfxInitShaderAttribute(&g_twoStageModulateShaderGroup, "aTexCoord0", 2, 0,
                              GX2_ATTRIB_FORMAT_FLOAT_32_32);
    WHBGfxInitShaderAttribute(&g_twoStageModulateShaderGroup, "aTexCoord1", 3, 0,
                              GX2_ATTRIB_FORMAT_FLOAT_32_32);
    WHBGfxInitFetchShader(&g_twoStageModulateShaderGroup);
    if (!GX2ShaderCompiler::Compile(kThreeStageModulateVertexShader, kThreeStageModulatePixelShader,
                                    g_threeStageModulateProgram, diagnostic, sizeof(diagnostic))) {
        GX2ShaderCompiler::Free(g_twoStageModulateProgram);
        for (auto& program : g_texturedPresetPrograms) GX2ShaderCompiler::Free(program);
        GX2ShaderCompiler::Free(g_texturedProgram);
        GX2ShaderCompiler::Free(g_program);
        GX2ShaderCompiler::Shutdown();
        return false;
    }
    std::memset(&g_threeStageModulateShaderGroup, 0, sizeof(g_threeStageModulateShaderGroup));
    g_threeStageModulateShaderGroup.vertexShader = g_threeStageModulateProgram.vertex;
    g_threeStageModulateShaderGroup.pixelShader = g_threeStageModulateProgram.pixel;
    GX2Invalidate(GX2_INVALIDATE_MODE_CPU_SHADER, g_threeStageModulateProgram.vertex->program,
                  g_threeStageModulateProgram.vertex->size);
    GX2Invalidate(GX2_INVALIDATE_MODE_CPU_SHADER, g_threeStageModulateProgram.pixel->program,
                  g_threeStageModulateProgram.pixel->size);
    WHBGfxInitShaderAttribute(&g_threeStageModulateShaderGroup, "aPosition", 0, 0,
                              GX2_ATTRIB_FORMAT_FLOAT_32_32_32_32);
    WHBGfxInitShaderAttribute(&g_threeStageModulateShaderGroup, "aColor", 1, 0,
                              GX2_ATTRIB_FORMAT_FLOAT_32_32_32_32);
    WHBGfxInitShaderAttribute(&g_threeStageModulateShaderGroup, "aTexCoord0", 2, 0,
                              GX2_ATTRIB_FORMAT_FLOAT_32_32);
    WHBGfxInitShaderAttribute(&g_threeStageModulateShaderGroup, "aTexCoord1", 3, 0,
                              GX2_ATTRIB_FORMAT_FLOAT_32_32);
    WHBGfxInitShaderAttribute(&g_threeStageModulateShaderGroup, "aTexCoord2", 4, 0,
                              GX2_ATTRIB_FORMAT_FLOAT_32_32);
    WHBGfxInitFetchShader(&g_threeStageModulateShaderGroup);

    if (!GX2ShaderCompiler::Compile(kFourStageModulateVertexShader, kFourStageModulatePixelShader,
                                    g_fourStageModulateProgram, diagnostic, sizeof(diagnostic))) {
        GX2ShaderCompiler::Free(g_threeStageModulateProgram);
        GX2ShaderCompiler::Free(g_twoStageModulateProgram);
        for (auto& program : g_texturedPresetPrograms) GX2ShaderCompiler::Free(program);
        GX2ShaderCompiler::Free(g_texturedProgram);
        GX2ShaderCompiler::Free(g_program);
        GX2ShaderCompiler::Shutdown();
        return false;
    }
    std::memset(&g_fourStageModulateShaderGroup, 0, sizeof(g_fourStageModulateShaderGroup));
    g_fourStageModulateShaderGroup.vertexShader = g_fourStageModulateProgram.vertex;
    g_fourStageModulateShaderGroup.pixelShader = g_fourStageModulateProgram.pixel;
    GX2Invalidate(GX2_INVALIDATE_MODE_CPU_SHADER, g_fourStageModulateProgram.vertex->program,
                  g_fourStageModulateProgram.vertex->size);
    GX2Invalidate(GX2_INVALIDATE_MODE_CPU_SHADER, g_fourStageModulateProgram.pixel->program,
                  g_fourStageModulateProgram.pixel->size);
    WHBGfxInitShaderAttribute(&g_fourStageModulateShaderGroup, "aPosition", 0, 0,
                              GX2_ATTRIB_FORMAT_FLOAT_32_32_32_32);
    WHBGfxInitShaderAttribute(&g_fourStageModulateShaderGroup, "aColor", 1, 0,
                              GX2_ATTRIB_FORMAT_FLOAT_32_32_32_32);
    WHBGfxInitShaderAttribute(&g_fourStageModulateShaderGroup, "aTexCoord0", 2, 0,
                              GX2_ATTRIB_FORMAT_FLOAT_32_32);
    WHBGfxInitShaderAttribute(&g_fourStageModulateShaderGroup, "aTexCoord1", 3, 0,
                              GX2_ATTRIB_FORMAT_FLOAT_32_32);
    WHBGfxInitShaderAttribute(&g_fourStageModulateShaderGroup, "aTexCoord2", 4, 0,
                              GX2_ATTRIB_FORMAT_FLOAT_32_32);
    WHBGfxInitShaderAttribute(&g_fourStageModulateShaderGroup, "aTexCoord3", 5, 0,
                              GX2_ATTRIB_FORMAT_FLOAT_32_32);
    WHBGfxInitFetchShader(&g_fourStageModulateShaderGroup);

    GX2SetShaderMode(GX2_SHADER_MODE_UNIFORM_BLOCK);
    g_initialized = true;
    return true;
}

void Shutdown()
{
    if (!g_initialized) {
        return;
    }

    if (g_vertexCapacity != 0) {
        GX2RDestroyBufferEx(&g_vertexBuffer, GX2R_RESOURCE_BIND_NONE);
    }
    GX2DrawDone();
    CollectRetiredSurfaces(true);
    for (auto& texture : g_nativeTextureSlots) {
        if (texture.valid && !texture.borrowed)
            GX2RDestroySurfaceEx(&texture.texture.surface, GX2R_RESOURCE_BIND_NONE);
        texture = {};
    }
    for (auto& [key, entry] : g_textureCache) {
        if (entry.shared == nullptr) GX2RDestroySurfaceEx(&entry.texture.surface, GX2R_RESOURCE_BIND_NONE);
        (void)key;
    }
    g_textureCache.clear();
    g_textureCacheBytes = 0;
    WiiU::GX2::g_nativeUploadedTextureKeys.clear();
    if (g_vertexRing != nullptr) {
        MEMFreeToDefaultHeap(g_vertexRing);
        g_vertexRing = nullptr;
    }
    g_vertexBuffer = {};
    g_vertexCapacity = 0;
    FreeShaderGroupFetch(g_shaderGroup);
    FreeShaderGroupFetch(g_texturedShaderGroup);
    FreeShaderGroupFetch(g_twoStageModulateShaderGroup);
    FreeShaderGroupFetch(g_threeStageModulateShaderGroup);
    FreeShaderGroupFetch(g_fourStageModulateShaderGroup);
    for (auto& program : g_texturedPresetPrograms) GX2ShaderCompiler::Free(program);
    for (auto& generated : g_generatedTevPrograms) {
        FreeGeneratedTevProgram(generated);
    }
    g_generatedTevPrograms.clear();
    GX2ShaderCompiler::Free(g_fourStageModulateProgram);
    GX2ShaderCompiler::Free(g_threeStageModulateProgram);
    GX2ShaderCompiler::Free(g_twoStageModulateProgram);
    GX2ShaderCompiler::Free(g_texturedProgram);
    GX2ShaderCompiler::Free(g_program);
    GX2ShaderCompiler::Shutdown();
    g_initialized = false;
}

// frame_trace.flag: per presented frame, what the render thread did (console debugging).
bool DrawImpl(const Vertex* vertices, uint32_t vertexCount, GXPrimitive primitive);

extern "C" uint32_t g_wiiuSkipDrawFirst, g_wiiuSkipDrawLast, g_wiiuFrameDrawIndex, g_wiiuDumpDraw, g_wiiuInDlDraw;
bool DrawImpl(const Vertex* vertices, uint32_t vertexCount, GXPrimitive primitive)
{
    if (!g_initialized || vertices == nullptr || vertexCount == 0 || g_ds == nullptr) {
        return false;
    }

    GX2PrimitiveMode mode{};
    bool expandQuads = false;
    if (!MapPrimitive(primitive, mode, expandQuads)) {
        return false;
    }

    std::vector<Vertex> expanded;
    const Vertex* upload = vertices;
    uint32_t uploadCount = vertexCount;
    const bool gpuTransform = g_staticXf != nullptr;            // model-space positions, clipped by the GPU
    const bool isStatic = gpuTransform && !g_streamDraw;        // long-lived buffer, already expanded
    if (isStatic) expandQuads = false;
    if (expandQuads) {
        const uint32_t quadCount = vertexCount / 4u;
        if (quadCount == 0) {
            return false;
        }
        expanded.reserve(static_cast<size_t>(quadCount) * 6u);
        for (uint32_t quad = 0; quad < quadCount; ++quad) {
            const Vertex* q = vertices + quad * 4u;
            expanded.push_back(q[0]);
            expanded.push_back(q[1]);
            expanded.push_back(q[2]);
            expanded.push_back(q[0]);
            expanded.push_back(q[2]);
            expanded.push_back(q[3]);
        }
        upload = expanded.data();
        uploadCount = static_cast<uint32_t>(expanded.size());
    }

    // Near-plane clipping on the CPU for triangles that cross the camera plane. Partly-behind
    // geometry (trees, ground next to the camera) otherwise reached the rasteriser unclipped in
    // Cemu and was smeared across the picture.
    std::vector<Vertex> clipped;
    if (!gpuTransform && (mode == GX2_PRIMITIVE_MODE_TRIANGLES || mode == GX2_PRIMITIVE_MODE_TRIANGLE_STRIP ||
        mode == GX2_PRIMITIVE_MODE_TRIANGLE_FAN)) {
        bool crosses = false;
        for (uint32_t i = 0; i < uploadCount; ++i) {
            const float d = upload[i].position[2] + upload[i].position[3];
            if (!(d >= 0.0f)) { crosses = true; break; }
        }
        if (crosses && uploadCount >= 3u) {
            constexpr uint32_t kFloats = sizeof(Vertex) / sizeof(float);
            const auto lerp = [](const Vertex& a, const Vertex& b, float t) {
                Vertex out;
                const float* fa = reinterpret_cast<const float*>(&a);
                const float* fb = reinterpret_cast<const float*>(&b);
                float* fo = reinterpret_cast<float*>(&out);
                for (uint32_t k = 0; k < kFloats; ++k) fo[k] = fa[k] + (fb[k] - fa[k]) * t;
                return out;
            };
            const auto emitClipped = [&](const Vertex& a, const Vertex& b, const Vertex& c) {
                const Vertex* in[3] = {&a, &b, &c};
                float d[3];
                for (int k = 0; k < 3; ++k) {
                    d[k] = in[k]->position[2] + in[k]->position[3];
                    if (d[k] != d[k]) return;  // NaN vertex: drop the triangle
                }
                if (d[0] >= 0.0f && d[1] >= 0.0f && d[2] >= 0.0f) {
                    clipped.push_back(a); clipped.push_back(b); clipped.push_back(c);
                    return;
                }
                Vertex poly[4];
                uint32_t n = 0;
                for (int k = 0; k < 3; ++k) {
                    const int next = (k + 1) % 3;
                    if (d[k] >= 0.0f) poly[n++] = *in[k];
                    if ((d[k] >= 0.0f) != (d[next] >= 0.0f))
                        poly[n++] = lerp(*in[k], *in[next], d[k] / (d[k] - d[next]));
                }
                for (uint32_t k = 1; k + 1 < n; ++k) {
                    clipped.push_back(poly[0]); clipped.push_back(poly[k]); clipped.push_back(poly[k + 1]);
                }
            };
            clipped.reserve(static_cast<size_t>(uploadCount) * 3u);
            if (mode == GX2_PRIMITIVE_MODE_TRIANGLES) {
                for (uint32_t i = 0; i + 2 < uploadCount; i += 3) emitClipped(upload[i], upload[i + 1], upload[i + 2]);
            } else if (mode == GX2_PRIMITIVE_MODE_TRIANGLE_STRIP) {
                for (uint32_t i = 0; i + 2 < uploadCount; ++i) {
                    if (i & 1u) emitClipped(upload[i + 1], upload[i], upload[i + 2]);
                    else emitClipped(upload[i], upload[i + 1], upload[i + 2]);
                }
            } else {
                for (uint32_t i = 1; i + 1 < uploadCount; ++i) emitClipped(upload[0], upload[i], upload[i + 1]);
            }
            if (clipped.empty()) return true;
            upload = clipped.data();
            uploadCount = static_cast<uint32_t>(clipped.size());
            mode = GX2_PRIMITIVE_MODE_TRIANGLES;
        }
    }

    const uint32_t uploadBytes = uploadCount * static_cast<uint32_t>(sizeof(Vertex));
    const bool inPlace = isStatic || (g_streamInPlace && upload == vertices);
    uint8_t* vertexBase = inPlace ? reinterpret_cast<uint8_t*>(const_cast<Vertex*>(upload)) : AllocateFrameVertices(uploadBytes);
    if (vertexBase == nullptr) {
        return false;
    }
    if (inPlace) {
        if (!isStatic) GX2Invalidate(GX2_INVALIDATE_MODE_ATTRIBUTE_BUFFER, vertexBase, uploadBytes);
    } else {
        std::memcpy(vertexBase, upload, uploadBytes);
        if (!gpuTransform) ApplyWidescreenToVertices(reinterpret_cast<Vertex*>(vertexBase), uploadCount);
        GX2Invalidate(GX2_INVALIDATE_MODE_CPU_ATTRIBUTE_BUFFER, vertexBase, uploadBytes);
    }
    const auto setAttribute = [&](uint32_t index, uint32_t fieldOffset) {
        GX2SetAttribBuffer(index, uploadBytes - fieldOffset, sizeof(Vertex), vertexBase + fieldOffset);
    };

    if (!ApplyGameViewportAndScissor()) return false;
    uint32_t depthMode[3]{};
    std::memcpy(depthMode, g_ds->depth, sizeof(depthMode));
    GX2SetDepthOnlyControl(depthMode[0] != 0, depthMode[2] != 0 && g_cutPass != 2,
                           static_cast<GX2CompareFunction>(depthMode[1]));
    uint32_t pixelMode[6]{};
    std::memcpy(pixelMode, g_ds->pixel, sizeof(pixelMode));
    uint32_t alphaCompare[5]{};
    std::memcpy(alphaCompare, g_ds->alpha, sizeof(alphaCompare));
    uint32_t nativeAlphaFunction = GX_ALWAYS;
    uint32_t nativeAlphaReference = 0;
    bool alphaCompareSupported = true;
    if (alphaCompare[2] == GX_AOP_AND) {
        if (alphaCompare[0] == alphaCompare[3] && alphaCompare[1] == alphaCompare[4]) {
            nativeAlphaFunction = alphaCompare[0];
            nativeAlphaReference = alphaCompare[1];
        } else if (alphaCompare[0] == GX_ALWAYS) {
            nativeAlphaFunction = alphaCompare[3];
            nativeAlphaReference = alphaCompare[4];
        } else if (alphaCompare[3] == GX_ALWAYS) {
            nativeAlphaFunction = alphaCompare[0];
            nativeAlphaReference = alphaCompare[1];
        } else {
            alphaCompareSupported = false;
        }
    } else if (alphaCompare[2] == GX_AOP_OR) {
        if (alphaCompare[0] == GX_ALWAYS || alphaCompare[3] == GX_ALWAYS) {
            nativeAlphaFunction = GX_ALWAYS;
        } else if (alphaCompare[0] == GX_NEVER) {
            nativeAlphaFunction = alphaCompare[3];
            nativeAlphaReference = alphaCompare[4];
        } else if (alphaCompare[3] == GX_NEVER) {
            nativeAlphaFunction = alphaCompare[0];
            nativeAlphaReference = alphaCompare[1];
        } else if (alphaCompare[0] == alphaCompare[3] && alphaCompare[1] == alphaCompare[4]) {
            nativeAlphaFunction = alphaCompare[0];
            nativeAlphaReference = alphaCompare[1];
        } else {
            alphaCompareSupported = false;
        }
    } else {
        alphaCompareSupported = false;
    }
    if (g_cutPass != 0) { nativeAlphaFunction = g_cutPass == 1 ? GX_GREATER : GX_LEQUAL; nativeAlphaReference = 127; }
    const bool alphaTestEnabled = alphaCompareSupported && nativeAlphaFunction != GX_ALWAYS;
    GX2SetAlphaTest(alphaTestEnabled ? GX2_TRUE : GX2_FALSE,
                    static_cast<GX2CompareFunction>(nativeAlphaFunction),
                    static_cast<float>(nativeAlphaReference) / 255.0f);
    uint32_t cullMode = GX_CULL_BACK;
    cullMode = g_ds->cull;
    GX2SetCullOnlyControl(GX2_FRONT_FACE_CCW,
                          cullMode == GX_CULL_FRONT || cullMode == GX_CULL_ALL,
                          cullMode == GX_CULL_BACK || cullMode == GX_CULL_ALL);
    const bool blend = pixelMode[0] == GX_BM_BLEND || pixelMode[0] == GX_BM_SUBTRACT;
    GX2BlendMode source = GX2_BLEND_MODE_SRC_ALPHA;
    GX2BlendMode destination = GX2_BLEND_MODE_INV_SRC_ALPHA;
    const GX2BlendMode blendFactors[] = {
        GX2_BLEND_MODE_ZERO, GX2_BLEND_MODE_ONE, GX2_BLEND_MODE_SRC_COLOR,
        GX2_BLEND_MODE_INV_SRC_COLOR, GX2_BLEND_MODE_SRC_ALPHA,
        GX2_BLEND_MODE_INV_SRC_ALPHA, GX2_BLEND_MODE_DST_ALPHA,
        GX2_BLEND_MODE_INV_DST_ALPHA
    };
    if (pixelMode[1] < sizeof(blendFactors) / sizeof(blendFactors[0])) source = blendFactors[pixelMode[1]];
    if (pixelMode[2] < sizeof(blendFactors) / sizeof(blendFactors[0])) destination = blendFactors[pixelMode[2]];
    const GX2BlendCombineMode combine = pixelMode[0] == GX_BM_SUBTRACT
        ? GX2_BLEND_COMBINE_MODE_SUB : GX2_BLEND_COMBINE_MODE_ADD;
    GX2SetBlendControl(GX2_RENDER_TARGET_0, blend ? source : GX2_BLEND_MODE_ONE,
                       blend ? destination : GX2_BLEND_MODE_ZERO, combine, GX2_TRUE,
                       blend ? source : GX2_BLEND_MODE_ONE,
                       blend ? destination : GX2_BLEND_MODE_ZERO, combine);
    GX2LogicOp logic = GX2_LOGIC_OP_COPY;
    if (pixelMode[0] == GX_BM_LOGIC) {
        const GX2LogicOp logicOps[] = {
            GX2_LOGIC_OP_CLEAR, GX2_LOGIC_OP_AND, GX2_LOGIC_OP_REV_AND, GX2_LOGIC_OP_COPY,
            GX2_LOGIC_OP_INV_AND, GX2_LOGIC_OP_NOP, GX2_LOGIC_OP_XOR, GX2_LOGIC_OP_OR,
            GX2_LOGIC_OP_NOR, GX2_LOGIC_OP_EQUIV, GX2_LOGIC_OP_INV, GX2_LOGIC_OP_REV_OR,
            GX2_LOGIC_OP_INV_COPY, GX2_LOGIC_OP_INV_OR, GX2_LOGIC_OP_NOT_AND, GX2_LOGIC_OP_SET
        };
        if (pixelMode[3] < sizeof(logicOps) / sizeof(logicOps[0])) logic = logicOps[pixelMode[3]];
    }
    const bool anyColorWrite = pixelMode[4] != 0 || pixelMode[5] != 0;
    GX2SetColorControl(logic, blend ? 1 : 0, GX2_FALSE, anyColorWrite ? GX2_TRUE : GX2_FALSE);
    GX2ChannelMask channelMask = static_cast<GX2ChannelMask>(0);
    if (pixelMode[4] != 0 && pixelMode[5] != 0) channelMask = GX2_CHANNEL_MASK_RGBA;
    else if (pixelMode[4] != 0) channelMask = GX2_CHANNEL_MASK_RGB;
    else if (pixelMode[5] != 0) channelMask = GX2_CHANNEL_MASK_A;
    GX2SetTargetChannelMasks(channelMask, GX2_CHANNEL_MASK_RGBA, GX2_CHANNEL_MASK_RGBA,
                             GX2_CHANNEL_MASK_RGBA, GX2_CHANNEL_MASK_RGBA, GX2_CHANNEL_MASK_RGBA,
                             GX2_CHANNEL_MASK_RGBA, GX2_CHANNEL_MASK_RGBA);
    uint32_t fogType = GX_FOG_NONE;
    float fogValues[8]{};
    fogType = g_ds->fogType;
    std::memcpy(fogValues, g_ds->fog, sizeof(fogValues));
    const bool fogEnabled = fogType != GX_FOG_NONE;

    const uint32_t stageCount = std::min<uint32_t>(g_ds->tev.stageCount, 16u);
    const auto& firstStage = g_ds->tev.stages[0];
    const uint32_t firstStageMode = RecognizeTevPreset(firstStage, 0u);
    uint32_t multiStageModulateCount = 0;
    uint32_t multiStageTevCount = 0;
    uint32_t multiStageTextureMaps[16]{};
    uint32_t multiStageTextureCoords[16]{};
    uint32_t multiStageModes[16]{};
    uint32_t multiStageTextureSwizzles[16][4]{};
    uint32_t rasterSwizzles[16][4]{};
    bool multiStageUsesTexture[16]{};
    bool requiresGeneratedTev = false;
    uint64_t generatedTevSignature = 1469598103934665603ull;
    const auto hashTevValue = [&generatedTevSignature](uint32_t value) {
        generatedTevSignature ^= value;
        generatedTevSignature *= 1099511628211ull;
    };
    if (fogEnabled) {
        hashTevValue(fogType);  // fog distances and colour are uniforms (TevBlock)
        requiresGeneratedTev = true;
    }
    if (stageCount >= 1u && stageCount <= 16u) {
        bool supported = true;
        bool allModulate = true;
        bool hasTexture = false;
        // Colour registers and konst colours are uniforms (TevBlock): not part of the program.
        for (uint32_t stageIndex = 0; stageIndex < stageCount; ++stageIndex) {
            const auto& stage = g_ds->tev.stages[stageIndex];
            const uint32_t rasterTable = stage.colorSwap < 4u ? stage.colorSwap : 0u;
            for (uint32_t component = 0; component < 4u; ++component) {
                rasterSwizzles[stageIndex][component] =
                    g_ds->tev.swapTable[rasterTable][component];
                hashTevValue(rasterSwizzles[stageIndex][component]);
            }
            requiresGeneratedTev |= !IsIdentityTevSwizzle(rasterSwizzles[stageIndex]);
            const uint32_t recognizedMode = RecognizeTevPreset(stage, stageIndex);
            const bool explicitArithmetic = recognizedMode > GX_PASSCLR &&
                SupportsExplicitTevArithmetic(stage);
            if (recognizedMode > GX_PASSCLR && !explicitArithmetic) {
                supported = false;
                break;
            }
            const uint32_t loweredMode = explicitArithmetic
                ? kExplicitTevArithmeticMode : recognizedMode;
            multiStageModes[stageIndex] = loweredMode;
            hashTevValue(loweredMode);
            hashTevValue(stage.texCoord);
            if (explicitArithmetic) {
                for (uint32_t input : stage.colorIn) hashTevValue(input);
                for (uint32_t input : stage.alphaIn) hashTevValue(input);
                hashTevValue(stage.colorOp);
                hashTevValue(stage.colorBias);
                hashTevValue(stage.colorScale);
                hashTevValue(stage.colorClamp);
                hashTevValue(stage.colorOut);
                hashTevValue(stage.alphaOp);
                hashTevValue(stage.alphaBias);
                hashTevValue(stage.alphaScale);
                hashTevValue(stage.alphaClamp);
                hashTevValue(stage.alphaOut);
                hashTevValue(stage.konstColorSel);
                hashTevValue(stage.konstAlphaSel);
                requiresGeneratedTev = true;
            }
            const uint32_t textureTable = stage.texSwap < 4u ? stage.texSwap : 0u;
            for (uint32_t component = 0; component < 4u; ++component) {
                multiStageTextureSwizzles[stageIndex][component] =
                    g_ds->tev.swapTable[textureTable][component];
                hashTevValue(multiStageTextureSwizzles[stageIndex][component]);
            }
            requiresGeneratedTev |= !IsIdentityTevSwizzle(
                multiStageTextureSwizzles[stageIndex]);
            const bool usesTexture = explicitArithmetic
                ? TevStageUsesTexture(stage) : recognizedMode != GX_PASSCLR;
            if (!usesTexture) {
                multiStageTextureMaps[stageIndex] = 0u;
                multiStageTextureCoords[stageIndex] = 0u;
                multiStageUsesTexture[stageIndex] = false;
            } else {
                if (stage.texMap >= g_nativeTextureSlots.size() || stage.texCoord >= 8u ||
                    !EnsureNativeTexture(stage.texMap)) {
                    supported = false;
                    break;
                }
                multiStageTextureMaps[stageIndex] = stage.texMap;
                multiStageTextureCoords[stageIndex] = stage.texCoord;
                multiStageUsesTexture[stageIndex] = true;
                hasTexture = true;
            }
            allModulate &= recognizedMode == GX_MODULATE;
        }
        if (supported && (hasTexture || requiresGeneratedTev)) {
            multiStageTevCount = stageCount;
            if (allModulate) multiStageModulateCount = stageCount;
        }
    }

    uint32_t textureMap = 0xFFFFFFFFu;
    uint32_t textureCoord = 0;
    if (multiStageTevCount != 0u) {
        for (uint32_t stageIndex = 0; stageIndex < multiStageTevCount; ++stageIndex) {
            if (multiStageUsesTexture[stageIndex]) {
                textureMap = multiStageTextureMaps[stageIndex];
                textureCoord = multiStageTextureCoords[stageIndex];
                break;
            }
        }
    } else {
        for (uint32_t stageIndex = 0; stageIndex < stageCount; ++stageIndex) {
            const auto& stage = g_ds->tev.stages[stageIndex];
            if (stage.texMap < g_nativeTextureSlots.size() && EnsureNativeTexture(stage.texMap)) {
                textureMap = stage.texMap;
                textureCoord = stage.texCoord < 8u ? stage.texCoord : 0u;
                break;
            }
        }
    }
    const bool textured = textureMap < g_nativeTextureSlots.size();
    if (textured) ++WiiU::GX2::g_nativeTextureStats.drawsTextured;
    else ++WiiU::GX2::g_nativeTextureStats.drawsUntextured;
    const GX2ShaderCompiler::Program* texturedProgram = &g_texturedProgram;
    WHBGfxShaderGroup* activeGroup = textured ? &g_texturedShaderGroup : &g_shaderGroup;
    if (multiStageTevCount != 0u && requiresGeneratedTev) {
        GeneratedTevProgram* generated = nullptr;
        if (!EnsureGeneratedTevProgram(multiStageTevCount, multiStageTextureCoords,
                                       multiStageModes, multiStageTextureSwizzles,
                                       rasterSwizzles, generatedTevSignature, generated) ||
            generated == nullptr) {
            return false;
        }
        texturedProgram = &generated->program;
        activeGroup = &generated->group;
    } else if (multiStageModulateCount == 2u) {
        texturedProgram = &g_twoStageModulateProgram;
        activeGroup = &g_twoStageModulateShaderGroup;
    } else if (multiStageModulateCount == 3u) {
        texturedProgram = &g_threeStageModulateProgram;
        activeGroup = &g_threeStageModulateShaderGroup;
    } else if (multiStageModulateCount == 4u) {
        texturedProgram = &g_fourStageModulateProgram;
        activeGroup = &g_fourStageModulateShaderGroup;
    } else if (multiStageTevCount != 0u &&
               (multiStageModulateCount == 0u || multiStageModulateCount >= 5u)) {
        GeneratedTevProgram* generated = nullptr;
        if (!EnsureGeneratedTevProgram(multiStageTevCount, multiStageTextureCoords,
                                       multiStageModes, multiStageTextureSwizzles,
                                       rasterSwizzles, generatedTevSignature, generated) ||
            generated == nullptr) {
            return false;
        }
        texturedProgram = &generated->program;
        activeGroup = &generated->group;
    } else if (textured && stageCount == 1u &&
               firstStageMode >= GX_DECAL && firstStageMode <= GX_PASSCLR) {
        texturedProgram = &g_texturedPresetPrograms[firstStageMode - GX_DECAL];
    }
    const bool generatedTev = multiStageTevCount != 0u &&
        (requiresGeneratedTev || multiStageModulateCount == 0u ||
         multiStageModulateCount >= 5u);
    const bool usesTevShader = textured || generatedTev;
    GX2VertexShader* activeVertex = usesTevShader ? texturedProgram->vertex : g_program.vertex;
    GX2PixelShader* activePixel = usesTevShader ? texturedProgram->pixel : g_program.pixel;
    if (usesTevShader) {
        activeGroup->vertexShader = activeVertex;
        activeGroup->pixelShader = activePixel;
    }
    GX2SetFetchShader(&activeGroup->fetchShader);
    GX2SetVertexShader(activeVertex);
    GX2SetPixelShader(activePixel);
    if (gpuTransform && g_staticXf[12] == 0.0f && g_staticXf[13] == 0.0f && g_staticXf[14] == 0.0f && g_staticXf[15] == 1.0f) {
        float orthoXf[kXfFloats];
        std::memcpy(orthoXf, g_staticXf, sizeof(orthoXf));
        ApplyWidescreenToOrthoXf(orthoXf, upload, uploadCount);
        SetXfUniforms(activeVertex, orthoXf);
    } else {
        SetXfUniforms(activeVertex, gpuTransform ? g_staticXf : kXfIdentity);
    }
    if (generatedTev) {
        float values[kTevFloats];
    for (uint32_t reg = 0; reg < 3u; ++reg)
        for (uint32_t c = 0; c < 4u; ++c) values[reg * 4u + c] = static_cast<float>(g_ds->tev.color[reg + 1u][c]) / 255.0f;
    for (uint32_t reg = 0; reg < 4u; ++reg)
        for (uint32_t c = 0; c < 4u; ++c) values[12u + reg * 4u + c] = static_cast<float>(g_ds->tev.konstColor[reg][c]) / 255.0f;
    static const bool fogLegacy = WiiUDebugFlag && WiiUDebugFlag("fog_legacy");
    const auto fogValue = [](float v) { return fogLegacy ? static_cast<float>(static_cast<uint32_t>(v)) / 255.0f : v; };
    values[28] = fogValue(g_ds->fog[0]); values[29] = fogValue(g_ds->fog[1]);
    values[30] = fogValue(g_ds->fog[2]); values[31] = fogValue(g_ds->fog[3]);
    values[32] = fogValue(g_ds->fog[4]); values[33] = fogValue(g_ds->fog[5]);
    values[34] = fogValue(g_ds->fog[6]); values[35] = 1.0f;
        SetTevUniforms(activePixel, values);
    }
    // Near-plane clipping by the GPU: static draws arrive untransformed and cannot be clipped on
    // the CPU. (Ordinary draws are clipped on the CPU already, so this changes nothing for them.)
    GX2SetRasterizerClipControl(GX2_TRUE, GX2_TRUE);
    if (textured) {
        const uint32_t boundStageCount = multiStageTevCount != 0u ? multiStageTevCount : 1u;
        for (uint32_t stageIndex = 0; stageIndex < boundStageCount; ++stageIndex) {
            if (multiStageTevCount != 0u && !multiStageUsesTexture[stageIndex]) continue;
            const uint32_t map = multiStageTevCount != 0u
                ? multiStageTextureMaps[stageIndex] : textureMap;
            GX2SetPixelTexture(&g_nativeTextureSlots[map].texture, stageIndex);
            GX2SetPixelSampler(&g_nativeTextureSlots[map].sampler, stageIndex);
        }
    }
    setAttribute(0, offsetof(Vertex, position));
    setAttribute(1, offsetof(Vertex, color));
    if (generatedTev) {
        for (uint32_t coord = 0; coord < 8u; ++coord) {
            setAttribute(2u + coord,
                static_cast<uint32_t>(offsetof(Vertex, texCoords) + coord * 2u * sizeof(float)));
        }
    } else if (textured) {
        setAttribute(2, static_cast<uint32_t>(offsetof(Vertex, texCoords) + textureCoord * 2u * sizeof(float)));
        if (multiStageTevCount != 0u) {
            for (uint32_t stageIndex = 1; stageIndex < multiStageTevCount; ++stageIndex) {
                setAttribute(2u + stageIndex,
                    static_cast<uint32_t>(offsetof(Vertex, texCoords) +
                                          multiStageTextureCoords[stageIndex] * 2u * sizeof(float)));
            }
        }
    }
    // Debug (gfx_probe_state.flag): draw with depth test, alpha test, culling and blending off.
    static const bool probeState = WiiUDebugFlag && WiiUDebugFlag("gfx_probe_state");
    if (probeState) {
        GX2SetDepthOnlyControl(GX2_FALSE, GX2_FALSE, GX2_COMPARE_FUNC_ALWAYS);
        GX2SetAlphaTest(GX2_FALSE, GX2_COMPARE_FUNC_ALWAYS, 0.0f);
        GX2SetCullOnlyControl(GX2_FRONT_FACE_CCW, GX2_FALSE, GX2_FALSE);
        GX2SetColorControl(GX2_LOGIC_OP_COPY, 0, GX2_FALSE, GX2_TRUE);
        GX2SetTargetChannelMasks(GX2_CHANNEL_MASK_RGBA, GX2_CHANNEL_MASK_RGBA, GX2_CHANNEL_MASK_RGBA, GX2_CHANNEL_MASK_RGBA,
                                 GX2_CHANNEL_MASK_RGBA, GX2_CHANNEL_MASK_RGBA, GX2_CHANNEL_MASK_RGBA, GX2_CHANNEL_MASK_RGBA);
    }
    GX2DrawEx(mode, uploadCount, 0, 1);
    ++g_ftDrawn;
    return true;
}

bool CopyEfbToTextureImpl(int index, uint32_t guestAddr, uint32_t left, uint32_t top, uint32_t width, uint32_t height)
{
    GX2ColorBuffer* target = WHBGfxGetTVColourBuffer();
    if (!g_initialized || target == nullptr || width == 0 || height == 0) return false;
    // Same guest->TV mapping as ApplyGameViewportAndScissor.
    const float scale = std::min(static_cast<float>(target->surface.width) / 640.0f,
                                 static_cast<float>(target->surface.height) / 480.0f);
    const float offsetX = (static_cast<float>(target->surface.width) - 640.0f * scale) * 0.5f;
    const float offsetY = (static_cast<float>(target->surface.height) - 480.0f * scale) * 0.5f;
    GX2Rect rect{};
    rect.left = static_cast<int32_t>(offsetX + static_cast<float>(left) * scale);
    rect.top = static_cast<int32_t>(offsetY + static_cast<float>(top) * scale);
    rect.right = std::min<int32_t>(static_cast<int32_t>(target->surface.width),
                                   rect.left + static_cast<int32_t>(static_cast<float>(width) * scale));
    rect.bottom = std::min<int32_t>(static_cast<int32_t>(target->surface.height),
                                    rect.top + static_cast<int32_t>(static_cast<float>(height) * scale));
    if (rect.right <= rect.left || rect.bottom <= rect.top) return false;
    const uint32_t copyWidth = static_cast<uint32_t>(rect.right - rect.left);
    const uint32_t copyHeight = static_cast<uint32_t>(rect.bottom - rect.top);

    if (index < 0 || index >= static_cast<int>(g_efbCopies.size())) return false;
    auto& copy = g_efbCopies[index];
    if (copy.valid && (copy.texture.surface.width != copyWidth || copy.texture.surface.height != copyHeight ||
                       copy.texture.surface.format != target->surface.format)) {
        RetireSurface(copy.texture.surface);
        copy = {};
    }
    if (!copy.valid) {
        GX2Surface& surface = copy.texture.surface;
        surface.dim = GX2_SURFACE_DIM_TEXTURE_2D;
        surface.width = copyWidth;
        surface.height = copyHeight;
        surface.depth = 1;
        surface.mipLevels = 1;
        surface.format = target->surface.format;
        surface.aa = GX2_AA_MODE1X;
        surface.use = static_cast<GX2SurfaceUse>(GX2_SURFACE_USE_TEXTURE | GX2_SURFACE_USE_COLOR_BUFFER);
        surface.tileMode = GX2_TILE_MODE_DEFAULT;
        GX2CalcSurfaceSizeAndAlignment(&surface);
        if (!GX2RCreateSurface(&surface, static_cast<GX2RResourceFlags>(GX2R_RESOURCE_BIND_TEXTURE |
                GX2R_RESOURCE_BIND_COLOR_BUFFER | GX2R_RESOURCE_USAGE_GPU_READ |
                GX2R_RESOURCE_USAGE_GPU_WRITE))) {
            copy = {};
            return false;
        }
        copy.texture.viewFirstMip = 0;
        copy.texture.viewNumMips = 1;
        copy.texture.viewFirstSlice = 0;
        copy.texture.viewNumSlices = 1;
        copy.texture.compMap = 0x00010203u;
        GX2InitTextureRegs(&copy.texture);
        copy.target.surface = copy.texture.surface;
        copy.target.viewMip = 0;
        copy.target.viewFirstSlice = 0;
        copy.target.viewNumSlices = 1;
        GX2InitColorBufferRegs(&copy.target);
        copy.valid = true;
        static uint32_t created = 0;
        if (++created <= 8)
            WiiUNativeLog("gx2: EFB copy texture %08X %ux%u (guest %ux%u at %u,%u)", guestAddr,
                          copyWidth, copyHeight, width, height, left, top);
    }
    // Draw the rectangle of the picture into the copy texture. (GX2CopySurfaceEx from the TV
    // buffer gave striped results in Cemu; an ordinary textured draw does not depend on tiling.)
    GX2Texture source{};
    source.surface = target->surface;
    source.surface.use = GX2_SURFACE_USE_TEXTURE;
    source.viewFirstMip = 0;
    source.viewNumMips = 1;
    source.viewFirstSlice = 0;
    source.viewNumSlices = 1;
    source.compMap = 0x00010203u;
    GX2InitTextureRegs(&source);
    GX2Sampler sampler{};
    GX2InitSampler(&sampler, GX2_TEX_CLAMP_MODE_CLAMP, GX2_TEX_XY_FILTER_MODE_LINEAR);

    const float tvWidth = static_cast<float>(target->surface.width);
    const float tvHeight = static_cast<float>(target->surface.height);
    const float u0 = static_cast<float>(rect.left) / tvWidth, u1 = static_cast<float>(rect.right) / tvWidth;
    const float v0 = static_cast<float>(rect.top) / tvHeight, v1 = static_cast<float>(rect.bottom) / tvHeight;
    Vertex quad[4]{};
    const float corners[4][4] = {{-1.0f, 1.0f, u0, v0}, {1.0f, 1.0f, u1, v0},
                                 {-1.0f, -1.0f, u0, v1}, {1.0f, -1.0f, u1, v1}};
    for (int i = 0; i < 4; ++i) {
        quad[i].position[0] = corners[i][0]; quad[i].position[1] = corners[i][1];
        quad[i].position[2] = 0.0f; quad[i].position[3] = 1.0f;
        for (int c = 0; c < 4; ++c) quad[i].color[c] = 1.0f;
        quad[i].texCoords[0][0] = corners[i][2]; quad[i].texCoords[0][1] = corners[i][3];
    }
    const uint32_t bytes = sizeof(quad);
    uint8_t* base = AllocateFrameVertices(bytes);
    if (base == nullptr) return false;
    std::memcpy(base, quad, bytes);
    GX2Invalidate(GX2_INVALIDATE_MODE_CPU_ATTRIBUTE_BUFFER, base, bytes);

    // Make the picture drawn so far readable as a texture.
    GX2Invalidate(static_cast<GX2InvalidateMode>(GX2_INVALIDATE_MODE_COLOR_BUFFER | GX2_INVALIDATE_MODE_TEXTURE),
                  target->surface.image, target->surface.imageSize);
    GX2SetColorBuffer(&copy.target, GX2_RENDER_TARGET_0);
    GX2SetViewport(0.0f, 0.0f, static_cast<float>(copyWidth), static_cast<float>(copyHeight), 0.0f, 1.0f);
    GX2SetScissor(0, 0, copyWidth, copyHeight);
    GX2SetDepthOnlyControl(GX2_FALSE, GX2_FALSE, GX2_COMPARE_FUNC_ALWAYS);
    GX2SetColorControl(GX2_LOGIC_OP_COPY, 0, GX2_FALSE, GX2_TRUE);
    GX2SetTargetChannelMasks(GX2_CHANNEL_MASK_RGBA, GX2_CHANNEL_MASK_RGBA, GX2_CHANNEL_MASK_RGBA,
                             GX2_CHANNEL_MASK_RGBA, GX2_CHANNEL_MASK_RGBA, GX2_CHANNEL_MASK_RGBA,
                             GX2_CHANNEL_MASK_RGBA, GX2_CHANNEL_MASK_RGBA);
    GX2SetAlphaTest(GX2_FALSE, GX2_COMPARE_FUNC_ALWAYS, 0.0f);
    GX2SetCullOnlyControl(GX2_FRONT_FACE_CCW, GX2_FALSE, GX2_FALSE);
    GX2SetFetchShader(&g_texturedShaderGroup.fetchShader);
    GX2SetVertexShader(g_texturedProgram.vertex);
    GX2SetPixelShader(g_texturedProgram.pixel);
    SetXfUniforms(g_texturedProgram.vertex, kXfIdentity);
    GX2SetPixelTexture(&source, 0);
    GX2SetPixelSampler(&sampler, 0);
    GX2SetAttribBuffer(0, bytes - offsetof(Vertex, position), sizeof(Vertex), base + offsetof(Vertex, position));
    GX2SetAttribBuffer(1, bytes - offsetof(Vertex, color), sizeof(Vertex), base + offsetof(Vertex, color));
    GX2SetAttribBuffer(2, bytes - offsetof(Vertex, texCoords), sizeof(Vertex), base + offsetof(Vertex, texCoords));
    GX2DrawEx(GX2_PRIMITIVE_MODE_TRIANGLE_STRIP, 4, 0, 1);
    // Back to the TV picture; the next game draw sets its own state again.
    GX2SetColorBuffer(target, GX2_RENDER_TARGET_0);
    GX2Invalidate(static_cast<GX2InvalidateMode>(GX2_INVALIDATE_MODE_COLOR_BUFFER | GX2_INVALIDATE_MODE_TEXTURE),
                  copy.texture.surface.image, copy.texture.surface.imageSize);
    return true;
}


// ---- Command recording (game thread) and execution (render thread) ---------------------------
namespace {
enum class CmdType : uint32_t { Draw, Upload, CopyEfb, Clear, Present, ReleaseStatic, FinishStatic };
struct Cmd {
    CmdType type;
    uint32_t a, b, c, d, e;
    uint32_t offset;
    const void* ptr;
};
struct Arena {
    uint8_t* data = nullptr;
    uint32_t size = 0, capacity = 0;
    uint32_t Alloc(uint32_t bytes)
    {
        const uint32_t at = (size + 31u) & ~31u;  // whole cache lines
        if (at + bytes > capacity) {
            uint32_t grown = std::max<uint32_t>(capacity ? capacity * 2u : 4u * 1024u * 1024u, at + bytes);
            auto* next = static_cast<uint8_t*>(MEMAllocFromDefaultHeapEx(grown, 64));
            if (next == nullptr) return 0xFFFFFFFFu;
            if (data != nullptr) {
                std::memcpy(next, data, size);
                MEMFreeToDefaultHeap(data);
            }
            data = next;
            capacity = grown;
        }
        size = at + bytes;
        return at;
    }
};
struct VertexPool {
    OSMutex mutex;
    std::vector<void*> free[96];
    uint32_t inUse = 0, kept = 0, peak = 0, logged = 0;  // bytes
    VertexPool() { OSInitMutex(&mutex); }
};
VertexPool g_vertexPool;
// Sizes in quarter steps between powers of two, from 256 bytes: at most a quarter unused.
uint32_t VertexPoolClass(std::size_t bytes, uint32_t& size)
{
    const uint32_t want = std::max<uint32_t>(static_cast<uint32_t>(bytes), 256u);
    const uint32_t top = 31u - static_cast<uint32_t>(__builtin_clz(want)), step = 1u << (top - 2u);
    const uint32_t quarters = (want - (1u << top) + step - 1u) / step;  // 0..4
    size = (1u << top) + quarters * step;
    return (top - 8u) * 4u + quarters;
}
struct CmdList {
    std::vector<Cmd> cmds;
    Arena arena;
    std::vector<TexUpload> uploads;
    // DrawOwned: vertex buffers this list took over from the sink.
    std::vector<VertexBuffer> owned;
    void Clear()
    {
        cmds.clear(); arena.size = 0; uploads.clear();
        // The GPU may still read this frame's buffers, but it is done with the frame before
        // (Present waited for it): those go back to the pool.
        static std::vector<VertexBuffer> s_previous;
        s_previous.clear();
        s_previous.swap(owned);
    }
};
constexpr uint32_t kListCount = 3;
CmdList g_lists[kListCount];
CmdList* g_rec = &g_lists[0];   // the GX side records here
CmdList* g_exec = nullptr;      // render thread executes this one
// Lists handed to the render thread (ready) and back (free); single producer/consumer each.
CmdList* g_readyRing[kListCount];
CmdList* g_freeRing[kListCount];
volatile uint32_t g_readyHead = 0, g_readyTail = 0, g_freeHead = 0, g_freeTail = 0;

bool g_started = false;
bool g_threaded = false;
bool g_initRenderer = true;
bool g_initOk = false;
OSSemaphore g_workSem, g_idleSem, g_initSem;
alignas(16) OSThread g_renderThread;
constexpr uint32_t kRenderStackBytes = 1024u * 1024u;
uint8_t* g_renderStack = nullptr;

bool InitOnThisThread()
{
    if (!WiiU::GX2Presentation::Initialize()) {
        WiiUNativeLog("render: GX2 presentation FAILED");
        return false;
    }
    if (g_initRenderer && !Initialize()) {
        WiiUNativeLog("render: renderer/CafeGLSL initialization FAILED");
        WiiU::GX2Presentation::Shutdown();
        return false;
    }
    if (!WiiU::GX2Presentation::BeginTVFrame()) {
        WiiUNativeLog("render: initial TV frame FAILED");
        return false;
    }
    return true;
}

// The game's button pictures (A, B, X, Y in one 64x64 font texture): swapped for sharp ones, Wii U buttons when
// player 1 uses a Wii U controller, GameCube ones (0) or Wii Remote ones (3: X is on 1, Y on 2; 4, while playing: up and down on the D-pad). g_wiiuIconLayout 2 also follows the layout used while playing
// (controller_input.cpp): the game's A is on B, B on Y, X on A and Y on X.
extern "C" volatile uint32_t g_wiiuIconLayout;
uint64_t g_buttonsKey = 0;  // cache key of the game's own picture once seen
constexpr uint64_t kWiiUButtonsKey = 0x5749495542544E00ull;  // + layout

bool IsButtonsPicture(const std::vector<uint8_t>& rgba)
{
    for (const auto& p : kButtonsAllProbe) {
        const uint8_t* c = rgba.data() + (p[1] * 64u + p[0]) * 4u;
        if (std::abs(c[3] - p[5]) > 40) return false;
        if (p[5] < 64) continue;
        for (int k = 0; k < 3; ++k) if (std::abs(c[k] - p[2 + k]) > 24) return false;
    }
    return true;
}

void UseWiiUButtons(CmdList& list, ImageMeta& meta)
{
    const uint32_t layout = g_wiiuIconLayout;
    if (layout > 4) return;
    const uint64_t key = kWiiUButtonsKey + layout;
    if (WiiU::GX2::g_nativeUploadedTextureKeys.count(key) == 0) {
        // Cells of the game's picture: Y, X above A, B.
        static const uint8_t kCells[5][4] = {{7, 6, 4, 5}, {3, 2, 0, 1}, {2, 0, 1, 3}, {11, 10, 8, 9}, {13, 12, 8, 9}};  // in kIcons
        constexpr uint32_t kSide = 256, kCell = kSide / 2, kEdge = (kCell - kIconSize) / 2;
        TexUpload up;
        up.key = key;
        up.width = up.height = kSide;
        up.rgba.assign(kSide * kSide * 4u, 0);
        for (uint32_t cell = 0; cell < 4; ++cell)
            for (uint32_t row = 0; row < kIconSize; ++row)
                std::memcpy(up.rgba.data() + (((cell >> 1) * kCell + kEdge + row) * kSide + (cell & 1u) * kCell + kEdge) * 4u,
                            kIcons[kCells[layout][cell]] + row * kIconSize, kIconSize * 4u);
        const std::vector<uint8_t>* above = &up.rgba;
        up.mips.reserve(4);
        for (uint32_t side = kSide / 2; side >= 16u; side /= 2) {  // smaller versions, colours weighted by alpha
            std::vector<uint8_t> half(side * side * 4u, 0);
            for (uint32_t y = 0; y < side; ++y) for (uint32_t x = 0; x < side; ++x) {
                const uint8_t* p = above->data() + (y * 2u * side * 2u + x * 2u) * 4u;
                const uint8_t* q[4] = {p, p + 4, p + side * 8u, p + side * 8u + 4};
                uint32_t sum[4] = {};
                for (const uint8_t* c : q) { for (int k = 0; k < 3; ++k) sum[k] += c[k] * c[3]; sum[3] += c[3]; }
                uint8_t* out = half.data() + (y * side + x) * 4u;
                for (int k = 0; k < 3; ++k) out[k] = sum[3] != 0 ? static_cast<uint8_t>(sum[k] / sum[3]) : 0;
                out[3] = static_cast<uint8_t>(sum[3] / 4u);
            }
            up.mips.push_back(std::move(half));
            above = &up.mips.back();
        }
        WiiU::GX2::g_nativeUploadedTextureKeys.insert(key);
        list.uploads.push_back(std::move(up));
        list.cmds.push_back({CmdType::Upload, static_cast<uint32_t>(list.uploads.size() - 1u), 0, 0, 0, 0, 0, nullptr});
        WiiUNativeLog("gx2: button pictures ready (layout %u)", layout);
    }
    meta.cacheKey = key;
    meta.minFilter = GX_LIN_MIP_LIN;
    meta.magFilter = GX_LINEAR;
}

// Sharper lettering, pause menu and map icons: pictures redrawn on the PC from the player's own game files
// (wiiu/tools/make-sharp-pack.py), read once from sharp.bin next to the wuhb. Without the file the game's own
// pictures are used. A picture is known by the hash of its decoded pixels, taken when it is first uploaded.
constexpr char kSharpPackName[] = "/sharp.bin";
constexpr uint64_t kSharpKey = 0x5348415250000000ull;  // + picture number
struct SharpPicture { uint64_t hash; uint16_t srcW, srcH, w, h; uint8_t colour, levels; uint16_t pad; uint32_t offset, size, crc; };
static_assert(sizeof(SharpPicture) == 32);
std::vector<uint8_t> g_sharpPack;
std::unordered_map<uint64_t, uint32_t> g_sharpByKey;  // the game's picture (cache key) -> picture number

const SharpPicture* SharpPictures(uint32_t& count)
{
    static bool tried = false;
    if (!tried) {
        tried = true;
        std::FILE* f = WiiUDebugFlag && WiiUDebugFlag("no_sharp") ? nullptr : std::fopen((std::string(WiiUDataFolder()) + kSharpPackName).c_str(), "rb");
        if (f) {
            std::fseek(f, 0, SEEK_END);
            const long size = std::ftell(f);
            std::fseek(f, 0, SEEK_SET);
            bool ok = size > 8 && size < 32 * 1024 * 1024;
            if (ok) {
                g_sharpPack.resize(static_cast<size_t>(size));
                ok = std::fread(g_sharpPack.data(), 1, g_sharpPack.size(), f) == g_sharpPack.size() && std::memcmp(g_sharpPack.data(), "NSH1", 4) == 0;
            }
            std::fclose(f);
            uint32_t n = 0;
            if (ok) std::memcpy(&n, g_sharpPack.data() + 4, 4);
            ok = ok && n <= 256u && 8u + size_t(n) * sizeof(SharpPicture) <= g_sharpPack.size();
            for (uint32_t i = 0; ok && i < n; ++i) {
                SharpPicture p;
                std::memcpy(&p, g_sharpPack.data() + 8u + i * sizeof(p), sizeof(p));
                size_t bytes = 0;
                for (uint32_t l = 0; l < p.levels; ++l) bytes += size_t(p.w >> l) * (p.h >> l) * (p.colour ? 4u : 1u);
                ok = p.levels >= 1u && p.levels <= 4u && p.w <= 1024u && p.h <= 1024u && p.w != 0 && p.h != 0 && bytes == p.size &&
                     p.offset <= g_sharpPack.size() && p.size <= g_sharpPack.size() - p.offset;
            }
            if (!ok) std::vector<uint8_t>().swap(g_sharpPack);
            WiiUNativeLog("gx2: sharp pictures: %u%s", ok ? n : 0u, ok ? "" : " (sharp.bin is damaged)");
        }
    }
    count = 0;
    if (g_sharpPack.empty()) return nullptr;
    std::memcpy(&count, g_sharpPack.data() + 4, 4);
    return reinterpret_cast<const SharpPicture*>(g_sharpPack.data() + 8);
}

// New pixels from the game: remember the key when there is a sharper version of them.
void FindSharpPicture(const WiiU::GX2::NativeTextureImage& image)
{
    uint32_t count = 0;
    const SharpPicture* pictures = SharpPictures(count);
    if (count == 0 || (image.width == 256u && image.format != 8u)) return;
    bool sizeFits = false;
    for (uint32_t i = 0; i < count && !sizeFits; ++i) sizeFits = pictures[i].srcW == image.width && pictures[i].srcH == image.height;
    if (!sizeFits) return;
    const uint64_t hash = WiiU::GX2::HashBytes(0xCBF29CE484222325ull, image.rgba.data(), image.rgba.size());
    for (uint32_t i = 0; i < count; ++i) {
        if (pictures[i].hash != hash || pictures[i].srcW != image.width || pictures[i].srcH != image.height) continue;
        if (g_sharpByKey.size() > 512u) g_sharpByKey.clear();
        g_sharpByKey[image.cacheKey] = i;
        return;
    }
}

void UseSharpPicture(CmdList& list, ImageMeta& meta)
{
    const auto found = g_sharpByKey.find(meta.cacheKey);
    if (found == g_sharpByKey.end()) return;
    uint32_t count = 0;
    const SharpPicture* pictures = SharpPictures(count);
    if (found->second >= count) return;
    const SharpPicture& p = pictures[found->second];
    const uint64_t key = kSharpKey + found->second;
    if (WiiU::GX2::g_nativeUploadedTextureKeys.count(key) == 0) {
        TexUpload up;
        up.key = key;
        up.width = p.w;
        up.height = p.h;
        const uint8_t* from = g_sharpPack.data() + p.offset;
        for (uint32_t level = 0; level < p.levels; ++level) {
            const size_t texels = size_t(p.w >> level) * (p.h >> level);
            std::vector<uint8_t> rgba;
            if (p.colour) {
                rgba.assign(from, from + texels * 4u);
                from += texels * 4u;
            } else {  // lettering: white, alpha only in the file
                rgba.assign(texels * 4u, 0xFF);
                for (size_t i = 0; i < texels; ++i) rgba[i * 4u + 3u] = from[i];
                from += texels;
            }
            if (level == 0) up.rgba = std::move(rgba); else up.mips.push_back(std::move(rgba));
        }
        WiiU::GX2::g_nativeUploadedTextureKeys.insert(key);
        list.uploads.push_back(std::move(up));
        list.cmds.push_back({CmdType::Upload, static_cast<uint32_t>(list.uploads.size() - 1u), 0, 0, 0, 0, 0, nullptr});
    }
    meta.cacheKey = key;
    meta.minFilter = GX_LIN_MIP_LIN;
    meta.magFilter = GX_LINEAR;
}

void PrepareImage(CmdList& list, uint32_t map, ImageMeta& meta)
{
    auto& image = WiiU::GX2::g_nativeTextureImages[map];
    meta = {};
    meta.efbIndex = -1;
    if (!image.valid) return;
    if (image.efbCopyAddr != 0) {
        meta.efb = true;
        meta.efbIndex = WiiU::GX2::FindNativeEfbCopy(image.efbCopyAddr);
    } else if (image.ciSource && !WiiU::GX2::ResolveNativeCITexture(image)) {
        return;
    }
    meta.valid = true;
    meta.cacheKey = image.cacheKey;
    meta.width = image.width;
    meta.height = image.height;
    meta.wrapS = image.wrapS;
    meta.wrapT = image.wrapT;
    meta.minFilter = image.minFilter;
    meta.magFilter = image.magFilter;
    meta.maxAniso = image.maxAniso;
    meta.generation = image.generation;
    if (g_buttonsKey == 0 && !meta.efb && image.width == 64 && image.height == 64 && image.rgba.size() == 64u * 64u * 4u &&
        IsButtonsPicture(image.rgba)) g_buttonsKey = image.cacheKey;
    if (!meta.efb && !image.rgba.empty()) {
        // New pixels: they travel with the command list; the key counts as uploaded from now on.
        static const bool sharpDump = WiiUDebugFlag && WiiUDebugFlag("sharp_dump");  // Cemu only: input for make-sharp-pack.py
        if (sharpDump && image.width <= 256u && image.height <= 256u && image.width >= 32u) {
            uint64_t h = 0xCBF29CE484222325ull;
            for (size_t i = 0; i < image.rgba.size(); ++i) { h ^= image.rgba[i]; h *= 0x100000001B3ull; }
            char path[160];
            std::snprintf(path, sizeof(path), "/vol/external01/wiiu/apps/scooby_refrightened_wiiu/texdump/s_%08X%08X_%ux%u_f%u.rgba",
                          unsigned(h >> 32), unsigned(h), image.width, image.height, image.format);
            if (std::FILE* f = std::fopen(path, "wb")) { std::fwrite(image.rgba.data(), 1, image.rgba.size(), f); std::fclose(f); }
        }
        FindSharpPicture(image);
        TexUpload up;
        up.key = image.cacheKey;
        up.contentKey = image.contentKey;
        up.width = image.width;
        up.height = image.height;
        up.rgba = std::move(image.rgba);
        up.mips = std::move(image.mipRgba);
        image.rgba.clear();
        image.mipRgba.clear();
        WiiU::GX2::g_nativeUploadedTextureKeys.insert(up.key);
        list.uploads.push_back(std::move(up));
        list.cmds.push_back({CmdType::Upload, static_cast<uint32_t>(list.uploads.size() - 1u), 0, 0, 0, 0, 0, nullptr});
    }
    if (g_buttonsKey != 0 && !meta.efb && image.cacheKey == g_buttonsKey) UseWiiUButtons(list, meta);
    else if (!meta.efb && !g_sharpByKey.empty()) UseSharpPicture(list, meta);
}

extern "C" uint64_t g_wiiuProfRec[6];
// mode: 0 = clip-space vertices, 1 = static GPU buffer + xf, 2 = per-frame vertices + xf
bool RecordDraw(const Vertex* vertices, uint32_t vertexCount, GXPrimitive primitive, const float* xf, uint32_t mode,
                VertexBuffer* take = nullptr)
{
    const uint32_t frameDrawIndex = g_wiiuFrameDrawIndex++;
    if (frameDrawIndex == g_wiiuDumpDraw && vertices != nullptr) {  // dump_draw.txt: one draw's data, once per poll
        g_wiiuDumpDraw = 0xFFFFFFFFu;
        WiiUNativeLog("dumpdraw #%u mode=%u prim=%u n=%u inDl=%u texmap0=%u", frameDrawIndex, mode, unsigned(primitive), vertexCount,
                      g_wiiuInDlDraw, WiiU::GX2::g_tevState.stages[0].texMap);
        if (xf) for (int r = 0; r < 4; ++r) WiiUNativeLog("dumpdraw xf%d %.4f %.4f %.4f %.4f", r, xf[r*4], xf[r*4+1], xf[r*4+2], xf[r*4+3]);
        {
            const auto& t = WiiU::GX2::g_tevState;
            WiiUNativeLog("dumpdraw tev stages=%u numTexGens=%u", t.stageCount, WiiU::GX2::g_numTexGens);
            for (uint32_t st = 0; st < t.stageCount && st < 16u; ++st) {
                const auto& g = t.stages[st];
                WiiUNativeLog("dumpdraw st%u coord=%u map=%u chan=%u c=%u,%u,%u,%u op=%u bias=%u scale=%u out=%u a=%u,%u,%u,%u aop=%u aout=%u ksel=%u/%u swap=%u/%u",
                              st, g.texCoord, g.texMap, g.colorChannel, g.colorIn[0], g.colorIn[1], g.colorIn[2], g.colorIn[3], g.colorOp,
                              g.colorBias, g.colorScale, g.colorOut, g.alphaIn[0], g.alphaIn[1], g.alphaIn[2], g.alphaIn[3], g.alphaOp,
                              g.alphaOut, g.konstColorSel, g.konstAlphaSel, g.colorSwap, g.texSwap);
            }
            for (uint32_t m = 0; m < 8u; ++m) {
                const auto& im = WiiU::GX2::g_nativeTextureImages[m];
                if (im.valid) WiiUNativeLog("dumpdraw tex%u %ux%u wrap=%u/%u", m, im.width, im.height, im.wrapS, im.wrapT);
            }
            for (uint32_t c = 0; c < WiiU::GX2::g_numTexGens && c < 8u; ++c) {
                const auto& tg = WiiU::GX2::g_texGens[c];
                WiiUNativeLog("dumpdraw texgen%u raw=%08X type=%u src=%u mtx=%u", c, tg.raw, tg.type, tg.sourceRow, WiiU::GX2::g_texMatrixIndex[c]);
            }
            for (uint32_t c = 0; c < 4u; ++c) {
                const auto& ch = WiiU::GX2::g_channels[c];
                WiiUNativeLog("dumpdraw chan%u en=%u matSrc=%u ambSrc=%u lights=%02X mat=%.2f,%.2f,%.2f,%.2f amb=%.2f,%.2f,%.2f,%.2f", c, ch.enabled, ch.materialSource,
                              ch.ambientSource, ch.lightMask, ch.material[0], ch.material[1], ch.material[2], ch.material[3], ch.ambient[0], ch.ambient[1], ch.ambient[2], ch.ambient[3]);
            }
            for (uint32_t r = 0; r < 4u; ++r)
                WiiUNativeLog("dumpdraw reg%u %d %d %d %d k %u %u %u %u", r, t.color[r][0], t.color[r][1], t.color[r][2], t.color[r][3],
                              t.konstColor[r][0], t.konstColor[r][1], t.konstColor[r][2], t.konstColor[r][3]);
        }
        for (uint32_t i = 0; i < vertexCount && i < 12u; ++i) {
            const Vertex& v = vertices[i];
            WiiUNativeLog("dumpdraw v%u pos %.3f %.3f %.3f %.3f col %.2f %.2f %.2f %.2f tc0 %.3f %.3f", i, v.position[0], v.position[1],
                          v.position[2], v.position[3], v.color[0], v.color[1], v.color[2], v.color[3], v.texCoords[0][0], v.texCoords[0][1]);
        }
    }
    if (frameDrawIndex >= g_wiiuSkipDrawFirst && frameDrawIndex <= g_wiiuSkipDrawLast) return true;
    if (g_wiiuSuppressDraws) return true;
    if (!g_started || vertices == nullptr || vertexCount == 0) return false;
    const auto& tev = WiiU::GX2::g_tevState;
    const uint32_t stageCount = std::min<uint32_t>(tev.stageCount, 16u);
    const uint32_t copiedStages = std::max<uint32_t>(stageCount, 1u);
    // Draws that sample a GXCopyTex result redraw part of the finished picture through an
    // effect. The GPU copy is not reliable yet, so drop them unless efb_copy_draw.flag is set:
    // the picture underneath is already correct, only the effect is missing.
    static const bool drawCopies = WiiUDebugFlag && WiiUDebugFlag("efb_copy_draw");
    if (!drawCopies) {
        for (uint32_t i = 0; i < stageCount; ++i) {
            const uint32_t map = tev.stages[i].texMap;
            if (map < 8u && WiiU::GX2::g_nativeTextureImages[map].efbCopyAddr != 0) {
                static uint32_t skipped = 0;
                if (++skipped <= 4) WiiUNativeLog("gx2: skipped draw sampling an EFB copy (#%u) n=%u", skipped, vertexCount);
                return true;
            }
        }
    }
    CmdList& list = *g_rec;
    const OSTime recT0 = OSGetTime();
    ImageMeta metas[8];
    uint32_t seen = 0;
    for (uint32_t i = 0; i < copiedStages; ++i) {
        const uint32_t map = tev.stages[i].texMap;
        if (map >= 8u || (seen & (1u << map))) continue;
        seen |= 1u << map;
        PrepareImage(list, map, metas[map]);
    }
    const OSTime recT1 = OSGetTime();
    const uint32_t vertexBytes = (mode == 1u || take != nullptr) ? 0u : vertexCount * static_cast<uint32_t>(sizeof(Vertex));
    const uint32_t offset = list.arena.Alloc(kDrawStateBytes + vertexBytes);
    if (offset == 0xFFFFFFFFu) return false;
    auto* st = reinterpret_cast<DrawState*>(list.arena.data + offset);
    // Claim the cache lines of the parts written below without reading their old contents from
    // memory (they were last used by the render thread). dcbz_off.flag skips this.
    static const bool noDcbz = WiiUDebugFlag && WiiUDebugFlag("dcbz_off");
    if (!noDcbz) {
        uint8_t* const base = reinterpret_cast<uint8_t*>(st);
        const auto claim = [base](uint32_t from, uint32_t to) {
            for (uint32_t at = from & ~31u; at < to; at += 32u) __asm__ volatile("dcbz 0,%0" : : "r"(base + at) : "memory");
        };
        const uint32_t used = (static_cast<uint32_t>(offsetof(DrawState, tev) + offsetof(WiiU::GX2::TevState, stages) +
                                                     copiedStages * sizeof(tev.stages[0])) + 31u) & ~31u;
        claim(0u, used);
        claim(std::max<uint32_t>(used, offsetof(DrawState, tev) + offsetof(WiiU::GX2::TevState, color)), kDrawStateBytes);
    }
    WiiUGetGXViewport(st->viewport);
    WiiUGetGXScissor(st->scissor);
    WiiUGetGXDepthMode(st->depth);
    WiiUGetGXPixelMode(st->pixel);
    WiiUGetGXAlphaCompare(st->alpha);
    WiiUGetGXCullMode(&st->cull);
    WiiUGetGXFog(&st->fogType, st->fog);
    if (xf != nullptr) std::memcpy(st->xf, xf, sizeof(st->xf));
    for (uint32_t map = 0; map < 8u; ++map) {
        if (seen & (1u << map)) st->images[map] = metas[map];
        else { st->images[map] = {}; st->images[map].efbIndex = -1; }
    }
    st->tev.stageCount = tev.stageCount;
    std::memcpy(st->tev.stages, tev.stages, copiedStages * sizeof(tev.stages[0]));
    std::memcpy(st->tev.color, tev.color, sizeof(tev.color));
    std::memcpy(st->tev.konstColor, tev.konstColor, sizeof(tev.konstColor));
    std::memcpy(st->tev.swapTable, tev.swapTable, sizeof(tev.swapTable));
    const OSTime recT2 = OSGetTime();
    if (vertexBytes != 0u) std::memcpy(list.arena.data + offset + kDrawStateBytes, vertices, vertexBytes);
    const OSTime recT3 = OSGetTime();
    // Triangles the vertex shader transforms: the GPU reads the buffer itself, no copy on the render
    // thread. Written out of this core's cache here. stream_copy.flag: copy as before.
    static const bool streamCopy = WiiUDebugFlag && WiiUDebugFlag("stream_copy");
    const bool inPlace = take != nullptr && mode == 2u && !streamCopy && primitive != GX_QUADS;
    if (inPlace) DCFlushRange(const_cast<Vertex*>(vertices), vertexCount * static_cast<uint32_t>(sizeof(Vertex)));
    list.cmds.push_back({CmdType::Draw, vertexCount, static_cast<uint32_t>(primitive), mode, take != nullptr ? 1u : 0u, inPlace ? 1u : 0u,
                         offset, (mode == 1u || take != nullptr) ? vertices : nullptr});
    if (take != nullptr) {
        // The buffer moves into the list (its data pointer stays valid); the sink starts an empty one.
        list.owned.push_back(std::move(*take));
        *take = VertexBuffer();
    }
    // Where RecordDraw's time goes (console: ~35 us a draw, Cemu ~1.6): images, state copy, vertex copy, rest.
    g_wiiuProfRec[0] += static_cast<uint64_t>(recT1 - recT0);
    g_wiiuProfRec[1] += static_cast<uint64_t>(recT2 - recT1);
    g_wiiuProfRec[2] += static_cast<uint64_t>(recT3 - recT2);
    g_wiiuProfRec[3] += static_cast<uint64_t>(OSGetTime() - recT3);
    g_wiiuProfRec[4] += vertexBytes;
    g_wiiuProfRec[5] += 1u;
    return true;
}

// HOME menu: the main thread asks, the render thread gives the screen away between two frames, waits,
// and takes it back. 0 drawing, 1 asked to release, 2 released, 3 asked to take back, 4 releasing.
volatile uint32_t g_screenState = 0;

// The controller pictures on the boxes the game waits behind (notice_wiiu.cpp draws the boxes themselves).
} // namespace
extern "C" volatile uint32_t g_wiiuNotice, g_wiiuNoticeDrawn, g_wiiuNoticeShown;
volatile uint32_t g_wiiuNoticeShown = 0;  // pictures shown with the box
namespace {
const uint8_t kNoticeIcons[] = {  // 640x128, alpha: {count - 1, level}
#include "notice_icons.inc"
};
void DrawNotice()
{
    if (g_wiiuNoticeDrawn < 2u) return;  // this picture may be older than the box
    constexpr uint64_t kKey = 0x4E4F544943450000ull;
    constexpr uint32_t kW = 640, kH = 128;
    if (g_textureCache.count(kKey) == 0) {
        TexUpload up;
        up.key = kKey;
        up.width = kW;
        up.height = kH;
        up.rgba.assign(size_t(kW) * kH * 4u, 0xFF);
        size_t at = 0;
        for (size_t i = 0; i + 1 < sizeof(kNoticeIcons); i += 2)
            for (uint32_t n = 0; n <= kNoticeIcons[i] && at < size_t(kW) * kH; ++n, ++at) up.rgba[at * 4u + 3u] = kNoticeIcons[i + 1];
        if (!UploadTexture(up)) return;
        WiiU::GX2Presentation::RestoreTVState();
    }
    static DrawState state{};
    state.viewport[2] = 640.0f; state.viewport[3] = 480.0f; state.viewport[5] = 1.0f;
    state.scissor[2] = 640; state.scissor[3] = 480;
    state.depth[1] = GX_ALWAYS;
    state.pixel[0] = GX_BM_BLEND; state.pixel[1] = GX_BL_SRCALPHA; state.pixel[2] = GX_BL_INVSRCALPHA; state.pixel[3] = GX_LO_COPY; state.pixel[4] = 1;
    state.alpha[0] = state.alpha[3] = GX_ALWAYS; state.alpha[2] = GX_AOP_AND;
    state.cull = GX_CULL_NONE;
    state.fogType = GX_FOG_NONE;
    state.images[0] = {};
    state.images[0].cacheKey = kKey;
    state.images[0].width = kW; state.images[0].height = kH;
    state.images[0].wrapS = state.images[0].wrapT = GX_CLAMP;
    state.images[0].minFilter = state.images[0].magFilter = GX_LINEAR;
    state.images[0].efbIndex = -1;
    state.images[0].valid = true;
    state.tev = {};
    state.tev.stageCount = 1;
    auto& stage = state.tev.stages[0];
    stage.texMap = 0; stage.texCoord = 0;
    const uint32_t colour[4] = {GX_CC_ZERO, GX_CC_ZERO, GX_CC_ZERO, GX_CC_TEXC}, alpha[4] = {GX_CA_ZERO, GX_CA_ZERO, GX_CA_ZERO, GX_CA_TEXA};
    for (int i = 0; i < 4; ++i) { stage.colorIn[i] = colour[i]; stage.alphaIn[i] = alpha[i]; }
    stage.colorClamp = stage.alphaClamp = 1;
    Vertex quad[4] = {};
    const bool nunchuk = g_wiiuNotice == 1u;
    for (int i = 0; i < 4; ++i) {
        const bool right = i == 1 || i == 2, low = i >= 2;
        const float half = nunchuk ? 52.0f : 208.0f;
        quad[i].position[0] = (right ? half : -half) / 320.0f;
        quad[i].position[1] = 1.0f - (low ? 228.0f : 124.0f) / 240.0f;
        quad[i].position[3] = 1.0f;
        for (float& c : quad[i].color) c = 1.0f;
        for (auto& t : quad[i].texCoords) { t[0] = nunchuk ? (right ? 1.0f : 0.8f) : (right ? 0.8f : 0.0f); t[1] = low ? 1.0f : 0.0f; }
    }
    g_ds = &state;
    DrawImpl(quad, 4, GX_QUADS);
    g_ds = nullptr;
    ++g_wiiuNoticeShown;
}
// The Wii Remote's pointer over menus: a paw. Placeholder art, drawn here from circles (64x64); another picture
// only needs other pixels in up.rgba. The top of the paw is the point.
extern "C" volatile uint32_t g_wiiuPointerOn, g_wiiuPointerMenuMs;
extern "C" volatile float g_wiiuPointerX, g_wiiuPointerY;
void DrawPointer()
{
    if (g_wiiuPointerOn == 0u || g_wiiuPointerMenuMs == 0u) return;
    if (uint32_t(OSTicksToMilliseconds(OSGetSystemTime())) - g_wiiuPointerMenuMs > 200u) return;
    constexpr uint64_t kKey = 0x504F494E54455200ull;
    constexpr uint32_t kSize = 64;
    if (g_textureCache.count(kKey) == 0) {
        TexUpload up;
        up.key = kKey;
        up.width = up.height = kSize;
        up.rgba.assign(size_t(kSize) * kSize * 4u, 0);
        static constexpr float kPads[7][4] = {{32, 42, 14, 11}, {23, 47, 8, 7}, {41, 47, 8, 7}, {12, 28, 6, 8}, {25, 16, 6.5f, 9}, {39, 16, 6.5f, 9}, {52, 28, 6, 8}};
        for (uint32_t y = 0; y < kSize; ++y) for (uint32_t x = 0; x < kSize; ++x) {
            uint32_t fill = 0, rim = 0;
            for (uint32_t s = 0; s < 16u; ++s) {
                const float px = float(x) + (float(s % 4u) + 0.5f) / 4.0f, py = float(y) + (float(s / 4u) + 0.5f) / 4.0f;
                bool in = false, near = false;
                for (const auto& p : kPads) {
                    const auto inside = [&](float grow) { const float a = (px - p[0]) / (p[2] + grow), b = (py - p[1]) / (p[3] + grow); return a * a + b * b < 1.0f; };
                    in |= inside(0.0f);
                    near |= inside(3.5f);
                }
                fill += in; rim += near;
            }
            uint8_t* c = up.rgba.data() + (size_t(y) * kSize + x) * 4u;
            const uint32_t w = rim != 0u ? fill * 255u / rim : 0u;  // Scooby brown, light rim to stand out on the dark menus
            c[0] = uint8_t(255u - w * 97u / 255u); c[1] = uint8_t(238u - w * 146u / 255u); c[2] = uint8_t(205u - w * 165u / 255u);
            c[3] = uint8_t(rim * 255u / 16u);
        }
        if (!UploadTexture(up)) return;
        WiiU::GX2Presentation::RestoreTVState();
    }
    static DrawState state{};
    state.viewport[2] = 640.0f; state.viewport[3] = 480.0f; state.viewport[5] = 1.0f;
    state.scissor[2] = 640; state.scissor[3] = 480;
    state.depth[1] = GX_ALWAYS;
    state.pixel[0] = GX_BM_BLEND; state.pixel[1] = GX_BL_SRCALPHA; state.pixel[2] = GX_BL_INVSRCALPHA; state.pixel[3] = GX_LO_COPY; state.pixel[4] = 1;
    state.alpha[0] = state.alpha[3] = GX_ALWAYS; state.alpha[2] = GX_AOP_AND;
    state.cull = GX_CULL_NONE;
    state.fogType = GX_FOG_NONE;
    state.images[0] = {};
    state.images[0].cacheKey = kKey;
    state.images[0].width = state.images[0].height = kSize;
    state.images[0].wrapS = state.images[0].wrapT = GX_CLAMP;
    state.images[0].minFilter = state.images[0].magFilter = GX_LINEAR;
    state.images[0].efbIndex = -1;
    state.images[0].valid = true;
    state.tev = {};
    state.tev.stageCount = 1;
    auto& stage = state.tev.stages[0];
    stage.texMap = 0; stage.texCoord = 0;
    const uint32_t colour[4] = {GX_CC_ZERO, GX_CC_ZERO, GX_CC_ZERO, GX_CC_TEXC}, alpha[4] = {GX_CA_ZERO, GX_CA_ZERO, GX_CA_ZERO, GX_CA_TEXA};
    for (int i = 0; i < 4; ++i) { stage.colorIn[i] = colour[i]; stage.alphaIn[i] = alpha[i]; }
    stage.colorClamp = stage.alphaClamp = 1;
    Vertex quad[4] = {};
    for (int i = 0; i < 4; ++i) {
        const bool right = i == 1 || i == 2, low = i >= 2;
        quad[i].position[0] = (g_wiiuPointerX + (right ? 14.0f : -14.0f)) / 320.0f - 1.0f;
        quad[i].position[1] = 1.0f - (g_wiiuPointerY + (low ? 25.0f : -3.0f)) / 240.0f;
        quad[i].position[3] = 1.0f;
        for (float& c : quad[i].color) c = 1.0f;
        for (auto& t : quad[i].texCoords) { t[0] = right ? 1.0f : 0.0f; t[1] = low ? 1.0f : 0.0f; }
    }
    g_ds = &state;
    DrawImpl(quad, 4, GX_QUADS);
    g_ds = nullptr;
}
bool IsPerspective(const Cmd& cmd, const CmdList& list)
{
    if (cmd.c != 0u) {  // transformed by the GPU: the matrix row that gives w
        const float* xf = reinterpret_cast<const DrawState*>(list.arena.data + cmd.offset)->xf;
        return xf[12] != 0.0f || xf[13] != 0.0f || xf[14] != 0.0f;
    }
    const auto* v = cmd.d == 1u ? static_cast<const Vertex*>(cmd.ptr)
        : reinterpret_cast<const Vertex*>(list.arena.data + cmd.offset + kDrawStateBytes);
    return v->position[3] != 1.0f;
}
// ---- Smooth edges (FXAA) -----------------------------------------------------------------------
// One pass over the finished 3D picture, before the HUD, text and menus are drawn, so those stay
// sharp. Only clear edges are touched. Both sticks pressed in: on/off (controller_input.cpp).
// On or off in the options menu.
constexpr const char* kFxaaPixelShader = R"(
#version 400 core
in vec4 vColor;
in vec2 vTexCoord;
uniform sampler2D uTexture;
out vec4 oColor;
void main() {
    vec2 px = vec2(%.9f, %.9f);
    vec3 l = vec3(0.299, 0.587, 0.114);
    vec3 mid = texture(uTexture, vTexCoord).rgb;
    float m = dot(mid, l);
    float nw = dot(texture(uTexture, vTexCoord + vec2(-1.0, -1.0) * px).rgb, l);
    float ne = dot(texture(uTexture, vTexCoord + vec2(1.0, -1.0) * px).rgb, l);
    float sw = dot(texture(uTexture, vTexCoord + vec2(-1.0, 1.0) * px).rgb, l);
    float se = dot(texture(uTexture, vTexCoord + vec2(1.0, 1.0) * px).rgb, l);
    float lo = min(m, min(min(nw, ne), min(sw, se)));
    float hi = max(m, max(max(nw, ne), max(sw, se)));
    vec2 dir = vec2((sw + se) - (nw + ne), (nw + sw) - (ne + se));
    float small = max((nw + ne + sw + se) * 0.03125, 0.0078125);
    dir = clamp(dir / (min(abs(dir.x), abs(dir.y)) + small), vec2(-8.0), vec2(8.0)) * px;
    vec3 a = 0.5 * (texture(uTexture, vTexCoord - dir * 0.1666667).rgb + texture(uTexture, vTexCoord + dir * 0.1666667).rgb);
    vec3 b = 0.5 * a + 0.25 * (texture(uTexture, vTexCoord - dir * 0.5).rgb + texture(uTexture, vTexCoord + dir * 0.5).rgb);
    float lb = dot(b, l);
    vec3 smooth3 = (lb < lo || lb > hi) ? a : b;
    float edge = (hi - lo) > max(0.05, hi * 0.15) ? 1.0 : 0.0;
    oColor = vec4(mix(mid, smooth3, edge), 1.0) * vColor;
}
)";
WiiU::GX2ShaderCompiler::Program g_fxaaProgram{};
GX2Texture g_fxaaTexture{};
GX2ColorBuffer g_fxaaCopy{};
bool g_fxaaReady = false, g_fxaaFailed = false;

// GPU clock: frame start, before and after the pass, frame end. Every 16th frame.
alignas(64) volatile int64_t g_gpuStamp[8];
uint32_t g_gpuStampFrame = 0;
bool g_gpuStampOpen = false, g_gpuStampAa = false;
void GpuStamp(int which) { if (g_gpuStampOpen) GX2SampleBottomGPUCycle(const_cast<int64_t*>(&g_gpuStamp[which])); }
void GpuStampsStart()
{
    const uint32_t frame = WiiU::GX2Presentation::RenderedFrames();
    if (g_gpuStampFrame != 0 && frame - g_gpuStampFrame >= 4u) {
        DCInvalidateRange(const_cast<int64_t*>(g_gpuStamp), sizeof(g_gpuStamp));
        const auto us = [](int64_t from, int64_t to) { return static_cast<int64_t>(OSTicksToMicroseconds(GX2GPUTimeToCPUTime(to) - GX2GPUTimeToCPUTime(from))); };
        static int64_t sum = 0, most = 0, sumAa = 0, mostAa = 0; static uint32_t n = 0, nAa = 0, strange = 0;
        const int64_t whole = us(g_gpuStamp[0], g_gpuStamp[3]), aa = g_gpuStampAa ? us(g_gpuStamp[1], g_gpuStamp[2]) : 0;
        if (whole <= 0 || whole > 200000 || aa < 0 || aa > whole) {
            ++strange;
            static int shown = 0;
            if (shown++ < 3) WiiUNativeLog("gpu: raw %016llX %016llX %016llX %016llX", (unsigned long long)g_gpuStamp[0], (unsigned long long)g_gpuStamp[1],
                                           (unsigned long long)g_gpuStamp[2], (unsigned long long)g_gpuStamp[3]);
        }
        else {
            sum += whole; most = std::max(most, whole); ++n;
            if (g_gpuStampAa) { sumAa += aa; mostAa = std::max(mostAa, aa); ++nAa; }
        }
        g_gpuStampFrame = 0;
        if (n + strange >= 20u) {
            WiiUNativeLog("gpu: frame avg %d us, most %d | fxaa avg %d us, most %d (%u of %u frames, %u strange)", int(n ? sum / n : 0), int(most),
                          int(nAa ? sumAa / nAa : 0), int(mostAa), nAa, n, strange);
            sum = most = sumAa = mostAa = 0; n = nAa = strange = 0;
        }
    }
    g_gpuStampOpen = g_gpuStampFrame == 0 && frame % 16u == 0u && frame != 0u;
    g_gpuStampAa = false;
    if (g_gpuStampOpen) {
        DCFlushRange(const_cast<int64_t*>(g_gpuStamp), sizeof(g_gpuStamp));
        g_gpuStampFrame = frame;
        GpuStamp(0);
    }
}

bool PrepareFxaa(const GX2Surface& picture)
{
    if (g_fxaaFailed) return false;
    if (g_fxaaReady && g_fxaaCopy.surface.width == picture.width && g_fxaaCopy.surface.height == picture.height) return true;
    if (g_fxaaReady) { RetireSurface(g_fxaaCopy.surface); g_fxaaReady = false; }
    g_fxaaFailed = true;
    char source[3072], why[1024]{};
    std::snprintf(source, sizeof(source), kFxaaPixelShader, 1.0 / picture.width, 1.0 / picture.height);
    WiiU::GX2ShaderCompiler::Free(g_fxaaProgram);
    if (!WiiU::GX2ShaderCompiler::Compile(kTexturedVertexShader, source, g_fxaaProgram, why, sizeof(why))) {
        WiiUNativeLog("fxaa: the shader FAILED: %.300s", why);
        return false;
    }
    GX2Invalidate(GX2_INVALIDATE_MODE_CPU_SHADER, g_fxaaProgram.vertex->program, g_fxaaProgram.vertex->size);
    GX2Invalidate(GX2_INVALIDATE_MODE_CPU_SHADER, g_fxaaProgram.pixel->program, g_fxaaProgram.pixel->size);
    GX2Surface surface{};
    surface.dim = GX2_SURFACE_DIM_TEXTURE_2D;
    surface.width = picture.width; surface.height = picture.height;
    surface.depth = 1; surface.mipLevels = 1;
    surface.format = picture.format;
    surface.aa = GX2_AA_MODE1X;
    surface.use = static_cast<GX2SurfaceUse>(GX2_SURFACE_USE_TEXTURE | GX2_SURFACE_USE_COLOR_BUFFER);
    surface.tileMode = GX2_TILE_MODE_DEFAULT;
    GX2CalcSurfaceSizeAndAlignment(&surface);
    if (!GX2RCreateSurface(&surface, static_cast<GX2RResourceFlags>(GX2R_RESOURCE_BIND_TEXTURE | GX2R_RESOURCE_BIND_COLOR_BUFFER |
                                                                    GX2R_RESOURCE_USAGE_GPU_READ | GX2R_RESOURCE_USAGE_GPU_WRITE))) {
        WiiUNativeLog("fxaa: no memory for the copy");
        return false;
    }
    g_fxaaTexture = {};
    g_fxaaTexture.surface = surface;
    g_fxaaTexture.viewNumMips = 1; g_fxaaTexture.viewNumSlices = 1;
    g_fxaaTexture.compMap = 0x00010203u;
    GX2InitTextureRegs(&g_fxaaTexture);
    g_fxaaCopy = {};
    g_fxaaCopy.surface = surface;
    g_fxaaCopy.viewNumSlices = 1;
    GX2InitColorBufferRegs(&g_fxaaCopy);
    g_fxaaReady = true;
    g_fxaaFailed = false;
    WiiUNativeLog("fxaa: ready, %ux%u", surface.width, surface.height);
    return true;
}

// A whole picture drawn onto another of the same size, with a shader of its own.
bool BeginPicturePass(uint32_t width, uint32_t height)
{
    Vertex quad[4]{};
    for (int i = 0; i < 4; ++i) {
        quad[i].position[0] = (i & 1) ? 1.0f : -1.0f; quad[i].position[1] = i < 2 ? 1.0f : -1.0f; quad[i].position[3] = 1.0f;
        for (float& c : quad[i].color) c = 1.0f;
        quad[i].texCoords[0][0] = (i & 1) ? 1.0f : 0.0f; quad[i].texCoords[0][1] = i < 2 ? 0.0f : 1.0f;
    }
    const uint32_t bytes = sizeof(quad);
    uint8_t* base = AllocateFrameVertices(bytes);
    if (base == nullptr) return false;
    std::memcpy(base, quad, bytes);
    GX2Invalidate(GX2_INVALIDATE_MODE_CPU_ATTRIBUTE_BUFFER, base, bytes);
    GX2SetViewport(0.0f, 0.0f, static_cast<float>(width), static_cast<float>(height), 0.0f, 1.0f);
    GX2SetScissor(0, 0, width, height);
    GX2SetDepthOnlyControl(GX2_FALSE, GX2_FALSE, GX2_COMPARE_FUNC_ALWAYS);
    GX2SetColorControl(GX2_LOGIC_OP_COPY, 0, GX2_FALSE, GX2_TRUE);
    GX2SetTargetChannelMasks(GX2_CHANNEL_MASK_RGBA, GX2_CHANNEL_MASK_RGBA, GX2_CHANNEL_MASK_RGBA, GX2_CHANNEL_MASK_RGBA,
                             GX2_CHANNEL_MASK_RGBA, GX2_CHANNEL_MASK_RGBA, GX2_CHANNEL_MASK_RGBA, GX2_CHANNEL_MASK_RGBA);
    GX2SetAlphaTest(GX2_FALSE, GX2_COMPARE_FUNC_ALWAYS, 0.0f);
    GX2SetCullOnlyControl(GX2_FRONT_FACE_CCW, GX2_FALSE, GX2_FALSE);
    GX2SetFetchShader(&g_texturedShaderGroup.fetchShader);
    GX2SetAttribBuffer(0, bytes - offsetof(Vertex, position), sizeof(Vertex), base + offsetof(Vertex, position));
    GX2SetAttribBuffer(1, bytes - offsetof(Vertex, color), sizeof(Vertex), base + offsetof(Vertex, color));
    GX2SetAttribBuffer(2, bytes - offsetof(Vertex, texCoords), sizeof(Vertex), base + offsetof(Vertex, texCoords));
    return true;
}
void PicturePass(const WiiU::GX2ShaderCompiler::Program& program, GX2Texture& from, GX2ColorBuffer* to)
{
    static GX2Sampler sampler{};
    GX2InitSampler(&sampler, GX2_TEX_CLAMP_MODE_CLAMP, GX2_TEX_XY_FILTER_MODE_LINEAR);
    GX2Invalidate(static_cast<GX2InvalidateMode>(GX2_INVALIDATE_MODE_COLOR_BUFFER | GX2_INVALIDATE_MODE_TEXTURE), from.surface.image, from.surface.imageSize);
    GX2SetColorBuffer(to, GX2_RENDER_TARGET_0);
    GX2SetVertexShader(program.vertex);
    GX2SetPixelShader(program.pixel);
    SetXfUniforms(program.vertex, kXfIdentity);
    GX2SetPixelTexture(&from, 0);
    GX2SetPixelSampler(&sampler, 0);
    GX2DrawEx(GX2_PRIMITIVE_MODE_TRIANGLE_STRIP, 4, 0, 1);
}

void DrawFxaa()
{
    GX2ColorBuffer* target = WHBGfxGetTVColourBuffer();
    if (target == nullptr || !PrepareFxaa(target->surface)) return;
    GX2Texture picture{};
    picture.surface = target->surface;
    picture.surface.use = GX2_SURFACE_USE_TEXTURE;
    picture.viewNumMips = 1; picture.viewNumSlices = 1;
    picture.compMap = 0x00010203u;
    GX2InitTextureRegs(&picture);
    GpuStamp(1);
    if (!BeginPicturePass(target->surface.width, target->surface.height)) return;
    PicturePass(g_texturedProgram, picture, &g_fxaaCopy);  // aside, then back with smooth edges
    PicturePass(g_fxaaProgram, g_fxaaTexture, target);
    g_gpuStampAa = true;
    GpuStamp(2);
}

// The command the pass goes before: where the game clears the depth for the HUD (a flat draw that
// writes depth only), or else the first flat draw after the 3D ones. -1: nothing in 3D.
int FindFxaaPlace(const CmdList& list)
{
    int last3d = -1;
    for (size_t i = 0; i < list.cmds.size(); ++i) {
        const Cmd& cmd = list.cmds[i];
        if (cmd.type != CmdType::Draw || cmd.a == 0u) continue;
        const auto* d = reinterpret_cast<const DrawState*>(list.arena.data + cmd.offset);
        if (IsPerspective(cmd, list)) last3d = static_cast<int>(i);
        else if (last3d >= 0 && d->depth[0] != 0u && d->depth[1] == GX_ALWAYS && d->depth[2] != 0u && d->pixel[4] == 0u) return static_cast<int>(i);
    }
    return last3d < 0 ? -1 : last3d + 1;
}
// A movie picture: a few flat draws, one of them with the whole picture as its texture.
bool IsMovieFrame(const CmdList& list)
{
    uint32_t draws = 0;
    bool big = false;
    for (const Cmd& cmd : list.cmds) {
        if (cmd.type != CmdType::Draw || cmd.a == 0u) continue;
        if (++draws > 6u || IsPerspective(cmd, list)) return false;
        const auto* d = reinterpret_cast<const DrawState*>(list.arena.data + cmd.offset);
        const uint32_t map = d->tev.stages[0].texMap;
        big |= map < 8u && d->images[map].valid && d->images[map].width >= 512u && d->images[map].height >= 256u;
    }
    return big;
}
bool IsCutOut(const Cmd& cmd, const CmdList& list)
{
    const auto* d = reinterpret_cast<const DrawState*>(list.arena.data + cmd.offset);
    if (d->depth[0] == 0u || d->depth[1] == GX_ALWAYS || d->depth[2] == 0u || d->pixel[4] == 0u) return false;
    if (d->pixel[0] != GX_BM_BLEND || d->pixel[1] != GX_BL_SRCALPHA || d->pixel[2] != GX_BL_INVSRCALPHA) return false;
    if (d->alpha[0] != GX_GREATER || d->alpha[1] >= 127u || d->alpha[2] != GX_AOP_AND) return false;
    if (d->alpha[3] != GX_ALWAYS && (d->alpha[3] != GX_GREATER || d->alpha[4] != d->alpha[1])) return false;
    const uint32_t map = d->tev.stages[0].texMap;
    if (map >= 8u || !d->images[map].valid) return false;
    const auto it = g_textureCache.find(d->images[map].cacheKey);
    return it != g_textureCache.end() && it->second.cutOut && IsPerspective(cmd, list);
}
void ExecuteDraw(const Cmd& cmd, const CmdList& list, int cutPass)
{
    g_cutPass = cutPass;
    g_ds = reinterpret_cast<const DrawState*>(list.arena.data + cmd.offset);
    const Vertex* vertices = (cmd.c == 1u || cmd.d == 1u) ? static_cast<const Vertex*>(cmd.ptr)
        : reinterpret_cast<const Vertex*>(list.arena.data + cmd.offset + kDrawStateBytes);
    g_staticXf = cmd.c != 0u ? g_ds->xf : nullptr;
    g_streamDraw = cmd.c == 2u;
    g_streamInPlace = cmd.e == 1u;
    DrawImpl(vertices, cmd.a, static_cast<GXPrimitive>(cmd.b));
    g_staticXf = nullptr;
    g_streamDraw = false;
    g_streamInPlace = false;
    g_ds = nullptr;
    g_cutPass = 0;
}
void ExecuteList(CmdList& list)
{
    // GX2CopySurface (texture uploads) draws with the GPU's own state and leaves it changed: on
    // the console the next draws then render nothing (black movie frames on every upload frame).
    bool restoreState = false;
    const int fxaaAt = g_wiiuFxaaOn != 0 ? FindFxaaPlace(list) : -1;
    static const bool cutOuts = !(WiiUDebugFlag && WiiUDebugFlag("no_cutout"));
    static std::vector<const Cmd*> s_faint;
    // The sky comes after the world, without depth, and would paint over the faint parts: they wait for
    // the last solid picture drawn that way, and go before the smoke, glows and particles after it.
    int skyEnd = -1;
    const bool movie = IsMovieFrame(list);
    if (cutOuts) for (size_t i = 0; i < list.cmds.size(); ++i) {
        const Cmd& cmd = list.cmds[i];
        if (cmd.type != CmdType::Draw || cmd.a == 0u) continue;
        const auto* d = reinterpret_cast<const DrawState*>(list.arena.data + cmd.offset);
        if (d->depth[0] == 0u || d->depth[2] != 0u || d->pixel[4] == 0u || !IsPerspective(cmd, list)) continue;
        const uint32_t map = d->tev.stages[0].texMap;
        if (map >= 8u || !d->images[map].valid) continue;
        const auto it = g_textureCache.find(d->images[map].cacheKey);
        if (it != g_textureCache.end() && it->second.solid) skyEnd = static_cast<int>(i);
    }
    static uint32_t s_cutCount = 0, s_cutFrames = 0;
    const auto drawFaint = [&] {
        for (const Cmd* faint : s_faint) ExecuteDraw(*faint, list, 2);
        s_faint.clear();
    };
    if (++s_cutFrames == 600u) {
        if (s_cutCount != 0) WiiUNativeLog("cutout: %u draws a frame in two passes", s_cutCount / 600u);
        s_cutCount = s_cutFrames = 0;
    }
    GpuStampsStart();
    for (const Cmd& cmd : list.cmds) {
        if (!s_faint.empty() && (&cmd - list.cmds.data() == fxaaAt || cmd.type == CmdType::CopyEfb || cmd.type == CmdType::Clear || cmd.type == CmdType::Present)) {
            if (restoreState) { WiiU::GX2Presentation::RestoreTVState(); restoreState = false; }
            drawFaint();
        }
        if (&cmd - list.cmds.data() == fxaaAt) {
            if (restoreState) { WiiU::GX2Presentation::RestoreTVState(); restoreState = false; }
            DrawFxaa();
        }
        g_wiiuPhase[2] = static_cast<uint32_t>(cmd.type) + 1u; ++g_wiiuPhaseCount[2];
        switch (cmd.type) {
        case CmdType::Draw: {
            if (restoreState) { WiiU::GX2Presentation::RestoreTVState(); restoreState = false; }
            ++g_ftDrawCmds;
            if (cutOuts && IsCutOut(cmd, list)) {
                ExecuteDraw(cmd, list, 1);
                s_faint.push_back(&cmd);
                ++s_cutCount;
            } else {
                if (reinterpret_cast<const DrawState*>(list.arena.data + cmd.offset)->depth[2] == 0u && &cmd - list.cmds.data() > skyEnd) drawFaint();
                ExecuteDraw(cmd, list, 0);
            }
            break;
        }
        case CmdType::Upload:
            ++g_ftUploads;
            if (!UploadTexture(list.uploads[cmd.a])) ++g_ftUploadFails;
            restoreState = true;
            break;
        case CmdType::CopyEfb:
            CopyEfbToTextureImpl(static_cast<int>(cmd.ptr != nullptr ? reinterpret_cast<uintptr_t>(cmd.ptr) - 1u : 0xFFFFu),
                                 cmd.offset, cmd.a, cmd.b, cmd.c, cmd.d);
            break;
        case CmdType::Clear: {
            float rgba[4];
            std::memcpy(rgba, list.arena.data + cmd.offset, sizeof(rgba));
            WiiU::GX2Presentation::ClearTV(rgba[0], rgba[1], rgba[2], rgba[3]);
            ++g_ftClears;
            break;
        }
        case CmdType::Present: {
            static const bool frameTrace = WiiUDebugFlag && WiiUDebugFlag("frame_trace");
            const uint32_t f = WiiU::GX2Presentation::RenderedFrames();
            if (frameTrace && f < 1500u)
                WiiUNativeLog("ft: f=%u drawcmds=%u drawn=%u uploads=%u fails=%u clears=%u big=%u bigblack=%u texcache=%u MB",
                              f, g_ftDrawCmds, g_ftDrawn, g_ftUploads, g_ftUploadFails, g_ftClears,
                              g_ftBigUploads, g_ftBigBlack, unsigned(g_textureCacheBytes >> 20));
            g_ftDrawCmds = g_ftDrawn = g_ftUploads = g_ftUploadFails = g_ftClears = 0;
            g_ftBigUploads = g_ftBigBlack = 0;
        }
            {
                const uint32_t ending = WiiU::GX2Presentation::RenderedFrames();
                g_wiiuPhase[2] = 20;
                if (g_wiiuNotice != 0) DrawNotice();
                else DrawPointer();
                GpuStamp(3);
                g_gpuStampOpen = false;
                WiiU::GX2Presentation::PaceMovie(movie);
                WiiU::GX2Presentation::PresentTVFrame();
                GX2Flush();
                g_wiiuPhase[2] = 21;
                g_frameEndStamp[ending % 16u] = GX2GetLastSubmittedTimeStamp();
                // The per-frame vertex ring has 3 segments. When the CPU has little to do (movies)
                // it can run several frames ahead of the GPU and overwrite vertices the GPU has not
                // drawn yet. Keep at most two frames in flight.
                if (ending >= 1u) GX2WaitTimeStamp(g_frameEndStamp[(ending - 1u) % 16u]);
            }
            g_wiiuPhase[2] = 22;
            CollectRetiredBuffers();
            ShowHdPictures();
            if (g_vertexPool.peak > g_vertexPool.logged + 4u * 1024u * 1024u) {
                g_vertexPool.logged = g_vertexPool.peak;
                WiiUNativeLog("vertex pool: at most %u MB (%u in use, %u kept)", unsigned(g_vertexPool.peak >> 20),
                              unsigned(g_vertexPool.inUse >> 20), unsigned(g_vertexPool.kept >> 20));
            }
            g_wiiuPhase[2] = 23;
            WiiU::GX2Presentation::BeginTVFrame();
            break;
        case CmdType::ReleaseStatic:
            g_retiredBuffers.push_back({const_cast<void*>(cmd.ptr), WiiU::GX2Presentation::RenderedFrames()});
            break;
        case CmdType::FinishStatic:
            GX2Invalidate(GX2_INVALIDATE_MODE_ATTRIBUTE_BUFFER, const_cast<void*>(cmd.ptr), cmd.a);
            break;
        }
    }
    list.Clear();
}

int RenderThreadMain(int, void*)
{
    g_initOk = InitOnThisThread();
    OSSignalSemaphore(&g_initSem);
    if (!g_initOk) return 1;
    for (;;) {
        OSWaitSemaphore(&g_workSem);
        if (__sync_bool_compare_and_swap(&g_screenState, 1u, 4u)) {
            WiiU::GX2Presentation::ReleaseForeground();
            __sync_synchronize();
            g_screenState = 2;
            while (g_screenState != 3u) OSSleepTicks(OSMillisecondsToTicks(4));
            WiiU::GX2Presentation::AcquireForeground();
            __sync_synchronize();
            g_screenState = 0;
        }
        if (g_readyTail == g_readyHead) continue;  // woken for the screen only
        g_exec = g_readyRing[g_readyTail % kListCount];
        ++g_readyTail;
        const OSTime start = OSGetTime();
        ExecuteList(*g_exec);
        g_wiiuPhase[2] = 0;
        g_wiiuRenderBusyTicks += static_cast<uint64_t>(OSGetTime() - start);
        g_freeRing[g_freeHead % kListCount] = g_exec;
        __sync_synchronize();
        ++g_freeHead;
        OSSignalSemaphore(&g_idleSem);
    }
    return 0;
}
} // namespace

bool Start(bool initRenderer)
{
    g_initRenderer = initRenderer;
    OSInitMutex(&g_evictedMutex);
    const bool threaded = !(WiiUDebugFlag && WiiUDebugFlag("render_thread_off"));
    if (threaded) {
        g_renderStack = static_cast<uint8_t*>(MEMAllocFromDefaultHeapEx(kRenderStackBytes, 16));
        if (g_renderStack != nullptr) {
            OSInitSemaphore(&g_workSem, 0);
            OSInitSemaphore(&g_idleSem, kListCount - 1);
            for (uint32_t i = 1; i < kListCount; ++i) g_freeRing[g_freeHead++ % kListCount] = &g_lists[i];
            OSInitSemaphore(&g_initSem, 0);
            if (OSCreateThread(&g_renderThread, RenderThreadMain, 0, nullptr, g_renderStack + kRenderStackBytes,
                               kRenderStackBytes, 15, (WiiUDebugFlag && WiiUDebugFlag("gx_core2")) ? OS_THREAD_ATTRIB_AFFINITY_CPU0 : OS_THREAD_ATTRIB_AFFINITY_CPU2)) {
                OSSetThreadName(&g_renderThread, "scooby-render");
                WiiUStopAtExit(&g_renderThread);
                OSResumeThread(&g_renderThread);
                OSWaitSemaphore(&g_initSem);
                g_threaded = g_initOk;
                g_started = g_initOk;
                return g_initOk;
            }
            WiiUNativeLog("render: thread creation failed; rendering on the game thread");
        }
    }
    g_initOk = InitOnThisThread();
    g_started = g_initOk;
    return g_initOk;
}

bool ReleaseScreen(uint32_t timeoutMs)
{
    if (!g_threaded || g_screenState == 2u) return true;
    g_screenState = 1;
    __sync_synchronize();
    OSSignalSemaphore(&g_workSem);  // it may be waiting for a frame
    for (uint32_t waited = 0; g_screenState != 2u; waited += 2u) {
        if (waited >= timeoutMs) return false;
        OSSleepTicks(OSMillisecondsToTicks(2));
    }
    return true;
}

void TakeScreenBack()
{
    if (!g_threaded || g_screenState == 0u) return;
    if (__sync_bool_compare_and_swap(&g_screenState, 1u, 0u)) return;  // it never got to it
    while (g_screenState != 2u) OSSleepTicks(OSMillisecondsToTicks(2));
    g_screenState = 3;
}

bool Threaded()
{
    return g_threaded;
}

bool SubmitFrame()
{
    if (!g_started) return false;
    g_rec->cmds.push_back({CmdType::Present, 0, 0, 0, 0, 0, 0, nullptr});
    // Keys the render thread evicted are no longer on the GPU: decode them again when loaded.
    OSLockMutex(&g_evictedMutex);
    for (uint64_t key : g_evictedKeys) WiiU::GX2::g_nativeUploadedTextureKeys.erase(key);
    g_evictedKeys.clear();
    OSUnlockMutex(&g_evictedMutex);
    if (!g_threaded) {
        const OSTime start = OSGetTime();
        ExecuteList(*g_rec);
        g_wiiuRenderBusyTicks += static_cast<uint64_t>(OSGetTime() - start);
        return true;
    }
    const OSTime waitStart = OSGetTime();
    g_readyRing[g_readyHead % kListCount] = g_rec;
    __sync_synchronize();
    ++g_readyHead;
    OSSignalSemaphore(&g_workSem);
    OSWaitSemaphore(&g_idleSem);  // a list is free to record into
    g_wiiuRenderWaitTicks += static_cast<uint64_t>(OSGetTime() - waitStart);
    g_rec = g_freeRing[g_freeTail % kListCount];
    ++g_freeTail;
    return true;
}

void QueueClear(float red, float green, float blue, float alpha)
{
    if (!g_started) return;
    const uint32_t offset = g_rec->arena.Alloc(16);
    if (offset == 0xFFFFFFFFu) return;
    const float rgba[4] = {red, green, blue, alpha};
    std::memcpy(g_rec->arena.data + offset, rgba, sizeof(rgba));
    g_rec->cmds.push_back({CmdType::Clear, 0, 0, 0, 0, 0, offset, nullptr});
}

Vertex* AllocateStaticVertices(uint32_t count)
{
    return static_cast<Vertex*>(MEMAllocFromDefaultHeapEx(count * sizeof(Vertex), GX2_VERTEX_BUFFER_ALIGNMENT));
}

void ReleaseStaticVertices(Vertex* vertices)
{
    if (vertices != nullptr) g_rec->cmds.push_back({CmdType::ReleaseStatic, 0, 0, 0, 0, 0, 0, vertices});
}

void FinishStaticVertices(Vertex* vertices, uint32_t count)
{
    const uint32_t bytes = count * static_cast<uint32_t>(sizeof(Vertex));
    DCFlushRange(vertices, bytes);
    g_rec->cmds.push_back({CmdType::FinishStatic, bytes, 0, 0, 0, 0, 0, vertices});
}

bool DrawStatic(const Vertex* gpuVertices, uint32_t vertexCount, GXPrimitive primitive, const float xf[kXfFloats])
{
    const OSTime start = OSGetTime();
    const bool result = RecordDraw(gpuVertices, vertexCount, primitive, xf, 1u);
    g_wiiuProfTicks[0] += static_cast<uint64_t>(OSGetTime() - start);
    ++g_wiiuProfCounts[0];
    g_wiiuProfCounts[1] += vertexCount;
    return result;
}

bool DrawStream(const Vertex* vertices, uint32_t vertexCount, GXPrimitive primitive, const float xf[kXfFloats])
{
    const OSTime start = OSGetTime();
    const bool result = RecordDraw(vertices, vertexCount, primitive, xf, 2u);
    g_wiiuProfTicks[0] += static_cast<uint64_t>(OSGetTime() - start);
    ++g_wiiuProfCounts[0];
    g_wiiuProfCounts[1] += vertexCount;
    return result;
}

void* VertexPoolTake(std::size_t bytes)
{
    uint32_t size = 0;
    const uint32_t at = VertexPoolClass(bytes, size);
    VertexPool& pool = g_vertexPool;
    void* p = nullptr;
    OSLockMutex(&pool.mutex);
    if (!pool.free[at].empty()) { p = pool.free[at].back(); pool.free[at].pop_back(); pool.kept -= size; }
    pool.inUse += size;
    pool.peak = std::max(pool.peak, pool.inUse + pool.kept);
    OSUnlockMutex(&pool.mutex);
    return p != nullptr ? p : ::operator new(size, std::align_val_t(64));
}
void VertexPoolGive(void* p, std::size_t bytes)
{
    if (p == nullptr) return;
    uint32_t size = 0;
    const uint32_t at = VertexPoolClass(bytes, size);
    VertexPool& pool = g_vertexPool;
    OSLockMutex(&pool.mutex);
    pool.inUse -= size;
    const bool keep = pool.kept + size <= 24u * 1024u * 1024u;
    if (keep) { pool.free[at].push_back(p); pool.kept += size; }
    OSUnlockMutex(&pool.mutex);
    if (!keep) ::operator delete(p, std::align_val_t(64));
}
bool DrawOwned(VertexBuffer& vertices, uint32_t vertexCount, GXPrimitive primitive, const float* xf)
{
    const OSTime start = OSGetTime();
    const bool result = RecordDraw(vertices.data(), vertexCount, primitive, xf, xf != nullptr ? 2u : 0u, &vertices);
    g_wiiuProfTicks[0] += static_cast<uint64_t>(OSGetTime() - start);
    ++g_wiiuProfCounts[0];
    g_wiiuProfCounts[1] += vertexCount;
    return result;
}

bool Draw(const Vertex* vertices, uint32_t vertexCount, GXPrimitive primitive)
{
    const OSTime start = OSGetTime();
    const bool result = RecordDraw(vertices, vertexCount, primitive, nullptr, 0u);
    g_wiiuProfTicks[0] += static_cast<uint64_t>(OSGetTime() - start);
    ++g_wiiuProfCounts[0];
    g_wiiuProfCounts[1] += vertexCount;
    return result;
}

bool CopyEfbToTexture(uint32_t guestAddr, uint32_t left, uint32_t top, uint32_t width, uint32_t height)
{
    if (!g_started || width == 0 || height == 0) return false;
    const int index = WiiU::GX2::RegisterNativeEfbCopy(guestAddr);
    g_rec->cmds.push_back({CmdType::CopyEfb, left, top, width, height, 0, guestAddr,
                           reinterpret_cast<const void*>(static_cast<uintptr_t>(index) + 1u)});
    return true;
}

bool DrawWholePicture(GX2Texture& from, GX2ColorBuffer& to)
{
    if (g_texturedProgram.vertex == nullptr || !BeginPicturePass(to.surface.width, to.surface.height)) return false;
    PicturePass(g_texturedProgram, from, &to);
    return true;
}

} // namespace WiiU::GX2Renderer

// The game reads from this file (dvd.cpp): the last level file is the level to fetch pictures for.
extern "C" void WiiULevelFileRead(const char* path)
{
    const size_t n = std::strlen(path);
    if (n < 9u || path[n - 4u] != '.' || (path[n - 3u] | 0x20) != 'h' || path[n - 9u] != '/') return;  // /H001.HIP, /H001.HOP
    uint32_t name = 0;
    for (size_t i = n - 8u; i < n - 4u; ++i) name = name << 8 | static_cast<uint32_t>(path[i] >= 'a' && path[i] <= 'z' ? path[i] - 32 : path[i]);
    if (name == WiiU::GX2Renderer::kBootLevel && WiiU::GX2Renderer::g_hdLevel != 0) return;  // read again now and then; its pictures always stay
    if (name != WiiU::GX2Renderer::g_hdLevel && WiiU::GX2Renderer::FindHdLevel(name) != nullptr) WiiU::GX2Renderer::g_hdLevel = name;
}

extern "C" uint32_t WiiURecordStateBytes() { return WiiU::GX2Renderer::kDrawStateBytes; }

extern "C" bool WiiURenderThreaded()
{
    return WiiU::GX2Renderer::Threaded();
}


extern "C" void WiiURenderDiag(uint32_t* out)
{
    out[0] = WiiU::GX2Renderer::g_readyHead; out[1] = WiiU::GX2Renderer::g_readyTail;
    out[2] = WiiU::GX2Renderer::g_freeHead; out[3] = WiiU::GX2Renderer::g_freeTail;
}
