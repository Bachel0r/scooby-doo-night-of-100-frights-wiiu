// Synthetic translator-style source used only to verify the Espresso shard compiler rule.
#include "abi_bridge.h"

extern "C" void func_80001000(CpuContext* ctx)
{
    InvokeDirectCpu<0x80002000u>(ctx);
}

