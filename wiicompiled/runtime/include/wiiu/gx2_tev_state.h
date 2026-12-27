#pragma once

#include <cstdint>

namespace WiiU::GX2 {

// Guest GX TEV state captured independently of Aurora's GX renderer.
// The native shader/material path consumes this state when lowering GX draws.
struct TevStageState {
    uint32_t texCoord = 0xFF;
    uint32_t texMap = 0xFF;
    uint32_t colorChannel = 0xFF;
    uint32_t mode = 0;
    uint32_t colorIn[4]{};
    uint32_t alphaIn[4]{};
    uint32_t colorOp = 0;
    uint32_t colorBias = 0;
    uint32_t colorScale = 0;
    uint32_t colorClamp = 0;
    uint32_t colorOut = 0;
    uint32_t alphaOp = 0;
    uint32_t alphaBias = 0;
    uint32_t alphaScale = 0;
    uint32_t alphaClamp = 0;
    uint32_t alphaOut = 0;
    uint32_t konstColorSel = 0;
    uint32_t konstAlphaSel = 0;
    uint32_t colorSwap = 0;
    uint32_t texSwap = 0;
};

struct TevState {
    uint32_t stageCount = 1;
    TevStageState stages[16]{};
    int16_t color[4][4]{};
    uint8_t konstColor[4][4]{};
    uint32_t swapTable[4][4]{{0u, 1u, 2u, 3u}, {0u, 1u, 2u, 3u},
                               {0u, 1u, 2u, 3u}, {0u, 1u, 2u, 3u}};
};

inline TevState g_tevState{};

} // namespace WiiU::GX2

