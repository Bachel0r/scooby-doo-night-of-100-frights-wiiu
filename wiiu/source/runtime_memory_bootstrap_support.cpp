// Bootstrap-only support for linking the real runtime Memory API into the
// hardware diagnostics app. The game runtime must use recomp_mod_loader.cpp
// and the real SystemBridge implementation instead.
#include "memory.h"
#include "recomp_mod_loader.h"
#include "system_bridge.h"

#include <cstdio>
#include <string_view>

namespace {
[[noreturn]] void RejectBootstrapGpuFifo(size_t width) {
    throw Memory::AccessViolation(0xCC008000u, width,
                                  "GPU FIFO writes require a native GX HLE");
}
}

extern "C" void GX_HLE_FIFO_WriteFloat(float) { RejectBootstrapGpuFifo(sizeof(float)); }
extern "C" void GX_HLE_FIFO_Write32(uint32_t) { RejectBootstrapGpuFifo(sizeof(uint32_t)); }
extern "C" void GX_HLE_FIFO_Write16(uint16_t) { RejectBootstrapGpuFifo(sizeof(uint16_t)); }
extern "C" void GX_HLE_FIFO_Write8(uint8_t) { RejectBootstrapGpuFifo(sizeof(uint8_t)); }
extern "C" void GX_HLE_FIFO_WriteBurst(const uint8_t*, uint32_t sizeBytes) {
    RejectBootstrapGpuFifo(sizeBytes);
}

void SystemBridge::DumpCpuState(const CpuContext*) {
    // The diagnostics app has no translated function registry; runtime
    // SystemBridge compilation is checked separately until generated symbols
    // are available in the game-runtime product.
}

void ShowRuntimeFatalPopup(std::string_view category, std::string_view details) noexcept {
    std::fprintf(stderr, "[%.*s] %.*s\\n",
                 static_cast<int>(category.size()), category.data(),
                 static_cast<int>(details.size()), details.data());
}

