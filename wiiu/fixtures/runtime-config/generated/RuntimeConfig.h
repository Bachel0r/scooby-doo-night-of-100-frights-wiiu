#pragma once

// Synthetic values used only to compile the runtime registry fixture in CI.
// The player's local translation generates the real RuntimeConfig.h.
#include <cstdint>

namespace RuntimeConfig {
inline constexpr uint32_t SDA1_BASE = 0;
inline constexpr uint32_t SDA2_BASE = 0;
} // namespace RuntimeConfig

