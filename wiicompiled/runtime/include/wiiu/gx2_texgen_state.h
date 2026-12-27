#pragma once

#include <array>
#include <cstdint>

namespace WiiU::GX2 {

constexpr uint32_t kMaxNativeTexGens = 8;
constexpr uint32_t kMaxNativeTexMatrices = 64;

struct TexGenState {
    uint32_t raw = 0;
    uint32_t source = 0;
    uint32_t matrix = 0;
    uint32_t normalize = 0;
    uint32_t postMatrix = 0;
    uint32_t sourceRow = 0;
    uint32_t type = 0;
    uint32_t projection = 0;
    uint32_t inputForm = 0;
    uint32_t embossSource = 0;
    uint32_t embossLight = 0;
    bool valid = false;
};

struct PostTexMatrixState {
    uint32_t raw = 0;
    uint32_t index = 0;
    bool normalize = false;
    bool valid = false;
};

struct TexMatrixState {
    std::array<float, 12> values{};
    uint32_t components = 0;
    uint16_t componentMask = 0;
    bool valid = false;
};

inline uint32_t g_numTexGens = 0;
inline std::array<TexGenState, kMaxNativeTexGens> g_texGens{};
inline std::array<PostTexMatrixState, kMaxNativeTexGens> g_postTexMatrices{};
inline std::array<TexMatrixState, kMaxNativeTexMatrices> g_texMatrices{};
inline std::array<std::array<float, 4>, 64> g_postTexMatrixRows{};
inline bool g_dualTexTransEnabled = false;
// Current texture matrix index per texcoord (XF MATINDEX_A/B, 0x1018/0x1019). 60 = GX_IDENTITY.
inline std::array<uint32_t, kMaxNativeTexGens> g_texMatrixIndex{60u, 60u, 60u, 60u, 60u, 60u, 60u, 60u};

inline void CapturePostTexMatrixWord(uint32_t word, float value) {
    if (word >= g_postTexMatrixRows.size() * 4u) return;
    g_postTexMatrixRows[word / 4u][word % 4u] = value;
}

inline void CaptureTexGenXF(uint32_t coord, uint32_t raw) {
    if (coord >= g_texGens.size()) return;
    auto& state = g_texGens[coord];
    state.raw = raw;
    state.projection = (raw >> 1u) & 1u;
    state.inputForm = (raw >> 2u) & 1u;
    state.type = (raw >> 4u) & 7u;
    state.sourceRow = (raw >> 7u) & 31u;
    state.embossSource = (raw >> 12u) & 7u;
    state.embossLight = (raw >> 15u) & 7u;
    state.valid = true;
}

inline void CapturePostTexMatrixXF(uint32_t coord, uint32_t raw) {
    if (coord >= g_postTexMatrices.size()) return;
    auto& state = g_postTexMatrices[coord];
    state.raw = raw;
    state.index = raw & 0x3fu;
    state.normalize = ((raw >> 8u) & 1u) != 0;
    state.valid = true;
}

inline void CaptureTexMatrix(uint32_t matrixId, const float* values, uint32_t components) {
    if (matrixId >= g_texMatrices.size() || values == nullptr ||
        (components != 8u && components != 12u)) return;
    auto& state = g_texMatrices[matrixId];
    state.values.fill(0.0f);
    for (uint32_t i = 0; i < components; ++i) state.values[i] = values[i];
    state.components = components;
    state.componentMask = components == 8u ? 0x00ffu : 0x0fffu;
    state.valid = true;
}

inline void CaptureTexMatrixXF(uint32_t matrixId, uint32_t component, float value) {
    if (matrixId >= g_texMatrices.size() || component >= 12u) return;
    auto& state = g_texMatrices[matrixId];
    state.values[component] = value;
    state.componentMask = static_cast<uint16_t>(
        state.componentMask | (static_cast<uint16_t>(1u) << component));
    if ((state.componentMask & 0x00ffu) == 0x00ffu) {
        state.components = ((state.componentMask & 0x0f00u) == 0x0f00u) ? 12u : 8u;
        state.valid = true;
    }
}

} // namespace WiiU::GX2

