#pragma once

#include <cstdint>

namespace WiiU::GX2Presentation {

// Cafe OS / GX2 display lifecycle used by the native runtime product.
// This is surface/presentation plumbing; it does not translate GameCube GX commands.
bool Initialize();
void Shutdown();
bool BeginTVFrame();
// Reload the TV render state after a GPU copy (GX2CopySurface) changed it mid-frame.
void RestoreTVState();
void ClearTV(float red, float green, float blue, float alpha);
bool PresentTVFrame();
// Game thread: complete the current guest frame (queued to the render thread).
bool AdvanceTVFrame();
// HOME menu, render thread only: give the screens and their memory to the system, and take them back.
void ReleaseForeground();
void AcquireForeground();
// Render thread, before each PresentTVFrame: is this frame a movie picture (flat, one big texture)?
void PaceMovie(bool movie);
uint32_t PresentedFrames();   // submitted by the game thread
uint32_t RenderedFrames();    // presented by the render thread (GPU lifetimes)

} // namespace WiiU::GX2Presentation

