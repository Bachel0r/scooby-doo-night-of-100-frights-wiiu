#pragma once
#include <memory>
#include <new>
#include <utility>
#include <vector>

#include <cstdint>

#include <dolphin/gx/GXEnum.h>

struct GX2Texture;
struct GX2ColorBuffer;

namespace WiiU::GX2Renderer {

// Transform/colour uniforms of static and stream draws: 9 vec4 (clip matrix, channel colours and
// sources) then two texture-coordinate rows per coord, applied to (s, t, 1, 0) in the vertex shader.
constexpr uint32_t kXfFloats = 100;
struct Vertex {
    float position[4];
    float color[4];
    float normal[3];
    float texCoords[8][2];
};
// Per-frame vertex buffer. resize() leaves new vertices as they are in memory: the decoder clears
// the buffer itself, a cache line at a time. Whole cache lines of its own: the GPU reads it directly.
// Memory comes from a pool: every draw takes a buffer of about its own size and gives it back when the
// GPU is done, so buffers never keep the size of the largest draw they once held.
void* VertexPoolTake(std::size_t bytes);
void VertexPoolGive(void* p, std::size_t bytes);
template <class T> struct RawAllocator {
    using value_type = T;
    RawAllocator() = default;
    template <class U> RawAllocator(const RawAllocator<U>&) {}
    T* allocate(std::size_t n) { return static_cast<T*>(VertexPoolTake(n * sizeof(T))); }
    void deallocate(T* p, std::size_t n) { VertexPoolGive(p, n * sizeof(T)); }
    template <class U> void construct(U* p) { ::new (static_cast<void*>(p)) U; }
    template <class U, class... A> void construct(U* p, A&&... a) { ::new (static_cast<void*>(p)) U(std::forward<A>(a)...); }
    template <class U> bool operator==(const RawAllocator<U>&) const { return true; }
    template <class U> bool operator!=(const RawAllocator<U>&) const { return false; }
};
using VertexBuffer = std::vector<Vertex, RawAllocator<Vertex>>;

bool Initialize();   // render thread (Start calls it)
void Shutdown();
// Boot: initialise GX2, the renderer (when initRenderer) and the first TV frame on the render
// thread (core 2), or on this thread with render_thread_off.flag.
bool Start(bool initRenderer);
bool Threaded();
// HOME menu (main thread): stop drawing and give up the screen; false if that took too long.
bool ReleaseScreen(uint32_t timeoutMs);
void TakeScreenBack();
// Game thread, at the guest frame boundary: hand this frame's commands to the render thread
// (which presents them) and start recording the next frame.
bool SubmitFrame();
void QueueClear(float red, float green, float blue, float alpha);
bool Draw(const Vertex* vertices, uint32_t vertexCount, GXPrimitive primitive);
// Vertex cache: long-lived GPU vertex buffers holding model-space positions and raw vertex colours.
// DrawStatic draws one with the transform/colour uniforms `xf` (36 floats: 4 clip-matrix rows,
// material, ambient, material-from-vertex, ambient-from-vertex, channel-enabled). Triangle lists,
// strips and fans only; the GPU does the near-plane clipping.
Vertex* AllocateStaticVertices(uint32_t count);
void FinishStaticVertices(Vertex* vertices, uint32_t count);
void ReleaseStaticVertices(Vertex* vertices);
bool DrawStatic(const Vertex* gpuVertices, uint32_t vertexCount, GXPrimitive primitive, const float xf[kXfFloats]);
// Same uniforms, but per-frame vertices (copied like Draw; quads expanded; no CPU clipping).
bool DrawStream(const Vertex* vertices, uint32_t vertexCount, GXPrimitive primitive, const float xf[kXfFloats]);
// Draw (xf == nullptr) or DrawStream without copying the vertices: the command list takes over
// `vertices` and hands back an empty buffer it no longer needs (one an earlier list used).
bool DrawOwned(VertexBuffer& vertices, uint32_t vertexCount, GXPrimitive primitive, const float* xf);
// GXCopyTex: copy the guest-EFB rectangle (in 640x480 guest pixels) of the picture drawn so far
// into a GPU texture that texmaps loading `guestAddr` will sample.
bool CopyEfbToTexture(uint32_t guestAddr, uint32_t left, uint32_t top, uint32_t width, uint32_t height);

// On the render thread, in an open frame; the caller sets the colour buffer back.
bool DrawWholePicture(GX2Texture& from, GX2ColorBuffer& to);

} // namespace WiiU::GX2Renderer

