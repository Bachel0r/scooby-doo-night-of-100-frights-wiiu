#pragma once
// GX command queue (Wii U): the game thread records its GX work (gather-pipe writes and the GX
// HLE entry points that change GPU state) into a ring; a GX thread on core 0 executes it in order,
// like the GameCube GPU reading its FIFO behind the CPU. The game waits for the GX thread only
// where it waits for the GPU itself (draw done, draw-sync token, frame-swap breakpoint, FIFO
// setup). gx_thread_off.flag runs everything on the game thread as before.

#include <cstdint>
#include <cstring>
#include <type_traits>
#include <utility>

namespace GxQueue {
#if defined(__WIIU__)
extern uintptr_t g_gxStackLo, g_gxStackHi;
extern bool g_running;
// True on the GX thread (stack range check: guest fibers run on their own stacks on the game
// thread, so a thread id would not do).
inline bool OnGxThread() noexcept {
    const uintptr_t sp = reinterpret_cast<uintptr_t>(__builtin_frame_address(0));
    return sp >= g_gxStackLo && sp < g_gxStackHi;
}
// The caller should record instead of executing.
inline bool Deferring() noexcept { return g_running && !OnGxThread(); }
void PushCall(void (*invoke)(const uint32_t*), const uint32_t* words, uint32_t count);
void PushFifo(uint32_t value, uint32_t sizeBytes);
void PushBurst(const uint8_t* data, uint32_t sizeBytes);
// Wait until the GX thread has executed everything recorded so far.
void Drain(int site = 0);
// Wait until done(arg) holds (polled while the GX thread works) or the queue is empty.
void WaitUntil(bool (*done)(uint32_t), uint32_t arg, int site = 0);
// Frame swap: wait until the GX thread finished the previous frame, then let the game run ahead.
void SwapPoint();
void Start();
#else
inline bool OnGxThread() noexcept { return false; }
inline bool Deferring() noexcept { return false; }
inline void PushCall(void (*)(const uint32_t*), const uint32_t*, uint32_t) {}
inline void Drain(int = 0) {}
inline void WaitUntil(bool (*)(uint32_t), uint32_t, int = 0) {}
inline void SwapPoint() {}
#endif

template <typename T> inline uint32_t ToWord(T v) {
    if constexpr (std::is_same_v<T, float>) { uint32_t w; std::memcpy(&w, &v, 4); return w; }
    else return static_cast<uint32_t>(v);
}
template <typename T> inline T FromWord(uint32_t w) {
    if constexpr (std::is_same_v<T, float>) { float v; std::memcpy(&v, &w, 4); return v; }
    else return static_cast<T>(w);
}

// Deferred<&F>::Call(args): run F now, or record it for the GX thread (scalar arguments only).
template <auto F> struct Deferred;
template <typename... A, void (*F)(A...)> struct Deferred<F> {
    template <size_t... I> static void InvokeImpl(const uint32_t* w, std::index_sequence<I...>) {
        F(FromWord<A>(w[I])...);
    }
    static void Invoke(const uint32_t* w) {
        (void)w;
        InvokeImpl(w, std::index_sequence_for<A...>{});
    }
    static void Call(A... a) {
        if (!Deferring()) { F(a...); return; }
        const uint32_t words[sizeof...(A) + 1] = {ToWord(a)..., 0u};
        PushCall(&Invoke, words, sizeof...(A));
    }
};
} // namespace GxQueue
