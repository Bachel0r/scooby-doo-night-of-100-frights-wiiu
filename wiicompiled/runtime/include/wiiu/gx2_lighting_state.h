#pragma once
// Native Wii U mirror of the GX lighting/channel state written by the guest.
// This contains no game data and is shared by the HLE and GX2 vertex path.
#include <array>
#include <cstdint>

namespace WiiU::GX2 {
struct NativeLight {
    bool valid = false;
    std::array<float, 4> color{1.0f, 1.0f, 1.0f, 1.0f};
    std::array<float, 3> attnA{1.0f, 0.0f, 0.0f};
    std::array<float, 3> attnK{1.0f, 0.0f, 0.0f};
    std::array<float, 3> position{};
    std::array<float, 3> direction{0.0f, 0.0f, -1.0f};
};
struct NativeChannel {
    bool enabled = false;
    uint32_t ambientSource = 0;
    uint32_t materialSource = 1;
    uint32_t lightMask = 0;
    uint32_t diffuseFn = 0;
    uint32_t attenuationFn = 2;
    std::array<float, 4> ambient{};
    std::array<float, 4> material{1.0f, 1.0f, 1.0f, 1.0f};
};
inline std::array<NativeLight, 8> g_lights{};
inline std::array<NativeChannel, 4> g_channels{};
inline uint32_t g_numChannels = 0;
} // namespace WiiU::GX2

