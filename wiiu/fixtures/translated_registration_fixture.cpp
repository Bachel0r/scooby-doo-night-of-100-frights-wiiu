// Synthetic translator-style bulk registration used only by the Espresso rule check.
#include "abi_bridge.h"

extern "C" void func_80001000(CpuContext* ctx);

namespace {
const BulkTranslatedFunctionRecord kRecords[] = {
    {0x80001000u, "fixture", &func_80001000, FunctionKind::BaseTranslated,
     true, 0u, kBaseTranslatedFunctionPriority, 0ull, true},
};
const BulkTranslatedFunctionRegistrar kRegistrar(kRecords, std::size(kRecords));
} // namespace

