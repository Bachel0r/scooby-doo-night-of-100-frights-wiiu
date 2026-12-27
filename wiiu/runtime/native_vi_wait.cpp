// Native one-frame yield for the GIHE78 VIWaitForRetrace entry point.
// GXCopyDisp owns GX2 presentation; this HLE supplies the game-side pacing point.
#include "abi_bridge.h"
#include "hle_stubs.h"

#include <coreinit/thread.h>
#include <coreinit/time.h>

extern "C" uint64_t g_wiiuProfTicks[5];  // gx_copy_wiiu.cpp

extern "C" bool WiiUVIIsAdvancingRetrace();
extern "C" void WiiUVIWaitAndDeliverRetrace(CpuContext* ctx);  // native_deferred_services.cpp

bool VI_HLE_IsAdvancingRetrace()
{
    return WiiUVIIsAdvancingRetrace();
}

extern "C" void WiiUVIWaitForRetrace(CpuContext* ctx)
{
    // Cafe OS sleeps the calling game thread while the scheduler and display
    // continue to run. Keep the guest ABI result deterministic on return.
    const OSTime start = OSGetTime();
    WiiUVIWaitAndDeliverRetrace(ctx);
    g_wiiuProfTicks[2] += static_cast<uint64_t>(OSGetTime() - start);
    if (ctx != nullptr) {
        ctx->gpr[3] = 0;
    }
}

PPC_NATIVE_OVERRIDE_VOID(8010AFA0, WiiUVIWaitForRetrace,
                         (CpuContext* ctx), (ctx));

