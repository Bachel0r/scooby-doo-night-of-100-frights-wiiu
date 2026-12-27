// Synthetic translator-style dispatch table used only by the Espresso rule check.
#include "abi_bridge.h"

extern "C" void func_80001000(CpuContext* ctx);

namespace {
const RawDispatchRecord kEntries[] = {
    {0x80001000u, &func_80001000, 0u, false},
};
const StaticIndirectDispatchPage kPages[] = {
    {0u, 1u, 0u},
};
const StaticIndirectDispatchSegment kSegments[256] = {
    {kPages, 0x000u, 1u},
};
const StaticIndirectDispatchTable kTable{"base", kSegments, kEntries, std::size(kEntries)};
const StaticIndirectDispatchTableRegistrar kRegistrar(&kTable);
} // namespace

