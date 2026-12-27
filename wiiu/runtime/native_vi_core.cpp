#include "abi_bridge.h"
#include "hle_stubs.h"
#include "memory.h"
#include "native_log.h"

#include <cstdint>
extern "C" void WiiUDumpCameras();

namespace {

constexpr uint32_t kInitialized = 0x802713B3u;
constexpr uint32_t kTvFormat = 0x802713DCu;
constexpr uint32_t kRenderWidth = 0x8026DE34u;
constexpr uint32_t kRenderHeight = 0x8026DE36u;
constexpr uint32_t kXfbWidth = 0x8026DE42u;
constexpr uint32_t kXfbHeight = 0x8026DE4Cu;
constexpr uint32_t kRetraceCount = 0x80271398u;
constexpr uint32_t kPreCallback = 0x802713A8u;
constexpr uint32_t kPostCallback = 0x802713ACu;
constexpr uint32_t kNextFrameBuffer = 0x8026DE60u;

bool g_initialized = false;
uint32_t g_retraceCount = 0;
uint32_t g_preCallback = 0;
uint32_t g_postCallback = 0;
uint32_t g_nextFrameBuffer = 0;

void SetR3(CpuContext* ctx, uint32_t value) {
    if (ctx != nullptr) {
        ctx->gpr[3] = value;
    }
}

void PublishState() {
    Memory::Write8(kInitialized, 1);
    Memory::Write32(kTvFormat, 0);
    Memory::Write16(kRenderWidth, 640);
    Memory::Write16(kRenderHeight, 480);
    Memory::Write16(kXfbWidth, 640);
    Memory::Write16(kXfbHeight, 480);
    Memory::Write32(kRetraceCount, g_retraceCount);
    Memory::Write32(kPreCallback, g_preCallback);
    Memory::Write32(kPostCallback, g_postCallback);
    Memory::Write32(kNextFrameBuffer, g_nextFrameBuffer);
}

void EnsureInitialized() {
    if (!g_initialized) {
        g_initialized = true;
        PublishState();
        WiiUNativeLog("vi: native Cafe state initialized");
    }
}

extern "C" void WiiUVIInit(CpuContext* ctx) {
    EnsureInitialized();
    SetR3(ctx, 0);
}

extern "C" void WiiUVISetPreRetraceCallback(CpuContext* ctx) {
    EnsureInitialized();
    const uint32_t previous = g_preCallback;
    g_preCallback = ctx != nullptr ? ctx->gpr[3] : 0;
    Memory::Write32(kPreCallback, g_preCallback);
    SetR3(ctx, previous);
}

extern "C" void WiiUVISetPostRetraceCallback(CpuContext* ctx) {
    EnsureInitialized();
    const uint32_t previous = g_postCallback;
    g_postCallback = ctx != nullptr ? ctx->gpr[3] : 0;
    Memory::Write32(kPostCallback, g_postCallback);
    SetR3(ctx, previous);
}

extern "C" void WiiUVIConfigure(CpuContext* ctx) {
    EnsureInitialized();
    const uint32_t mode = ctx != nullptr ? ctx->gpr[3] : 0;
    if (mode != 0 && Memory::Contains(mode, 0x18)) {
        const uint16_t fbWidth = Memory::Read16(mode + 0x04);
        const uint16_t xfbHeight = Memory::Read16(mode + 0x08);
        const uint16_t viWidth = Memory::Read16(mode + 0x0E);
        const uint16_t viHeight = Memory::Read16(mode + 0x10);
        Memory::Write16(kRenderWidth, viWidth != 0 ? viWidth : fbWidth);
        Memory::Write16(kRenderHeight, viHeight != 0 ? viHeight : xfbHeight);
        Memory::Write16(kXfbWidth, fbWidth != 0 ? fbWidth : 640);
        Memory::Write16(kXfbHeight, xfbHeight != 0 ? xfbHeight : 480);
    }
    SetR3(ctx, 0);
}

extern "C" void WiiUVIFlush(CpuContext* ctx) {
    EnsureInitialized();
    SetR3(ctx, 0);
}

extern "C" void WiiUVISetNextFrameBuffer(CpuContext* ctx) {
    EnsureInitialized();
    g_nextFrameBuffer = ctx != nullptr ? ctx->gpr[3] : 0;
    Memory::Write32(kNextFrameBuffer, g_nextFrameBuffer);
    SetR3(ctx, 0);
}

extern "C" void WiiUVISetBlack(CpuContext* ctx) {
    EnsureInitialized();
    SetR3(ctx, 0);
}

extern "C" void WiiUVIGetRetraceCount(CpuContext* ctx) {
    EnsureInitialized();
    SetR3(ctx, g_retraceCount);
}

extern "C" void WiiUVIGetCurrentLine(CpuContext* ctx) {
    EnsureInitialized();
    SetR3(ctx, 0);
}

} // namespace

extern "C" void WiiUVIAdvanceRetrace() {
    EnsureInitialized();
    ++g_retraceCount;
    Memory::Write32(kRetraceCount, g_retraceCount);
}

extern "C" uint32_t g_wiiuPeIrq[4];
extern "C" int32_t OS__DisableInterrupts_801a65ac();
extern "C" int32_t OS__RestoreInterrupts_801a65d4(int32_t level);
extern "C" void OSWakeupThread_HLE_801aaaa4(CpuContext* ctx);  // hle/os/os_scheduler.cpp

namespace {
constexpr uint32_t kRetraceQueue = 0x802713A0u;  // retraceQueue (NO100F r13-0x6EE0)
constexpr uint32_t kRunningThreadAddr = 0x800000E4u;  // OSGetCurrentThread
bool g_inRetrace = false;
uint32_t g_retraceThread = 0;  // guest thread that is delivering the current retrace
} // namespace

extern "C" bool WiiUVIIsAdvancingRetrace() { return g_inRetrace; }

// One vertical retrace as the VI interrupt delivers it: count, wake threads
// sleeping in VIWaitForRetrace, then the game's pre/post retrace callbacks
// (r3 = retrace count). Without this the engine's frame loop sleeps forever
// once it starts pacing on VI (2026-12-19 Cemu run, after the banner load).
extern "C" void WiiUVIDeliverRetrace(CpuContext* ctx) {
    // Re-entry guard against callbacks that wait for a retrace. It only applies to the thread that
    // is delivering: OSWakeupThread below can switch to another guest thread (or the idle loop)
    // before this returns, and if that thread went back to sleep the guard stayed set forever and
    // no retrace was delivered again (NO100F hung on the memory card screen: its XFB swap thread
    // sleeps until the post-retrace callback wakes it).
    const uint32_t thread = Memory::Read32(kRunningThreadAddr);
    {
        static uint32_t calls = 0;
        if ((++calls % 120u) == 0u) {
            // NO100F XFB triple buffer: r13 0x80278280; displayed -27584, queued -27580, flag -27592.
            WiiUNativeLog("vi-diag: calls=%u count=%u inRetrace=%d thr=%08X retrThr=%08X ctx=%d post=%08X "
                          "disp=%d queued=%d flag=%d q=%08X dd=%d vb=%d pe45=%u/%u pe47=%u ddcb=%08X tokcb=%08X",
                          calls, g_retraceCount, g_inRetrace ? 1 : 0, thread, g_retraceThread, ctx ? 1 : 0,
                          g_postCallback, static_cast<int>(Memory::Read32(0x80278280u - 27584u)),
                          static_cast<int>(Memory::Read32(0x80278280u - 27580u)),
                          static_cast<int>(Memory::Read32(0x80278280u - 27592u)), Memory::Read32(0x80278280u - 27548u), static_cast<int>(Memory::Read32(0x80278280u - 27560u)), static_cast<int>(Memory::Read32(0x80278280u - 27556u)), g_wiiuPeIrq[0], g_wiiuPeIrq[1], g_wiiuPeIrq[2], Memory::Read32(0x802712B4u), Memory::Read32(0x802712B0u));
            // Token ring: pending -27564, write -27576, read -27572, tokens at -27540 (u16 x3), next -31712, last read -27456.
            WiiUDumpCameras();
            const uint32_t b = 0x80278280u;
            extern uint16_t g_gxPeToken;
            WiiUNativeLog("vi-tok: pending=%d wr=%d rd=%d tokens=%u,%u,%u next=%u lastRead=%u pe=%u ddsel=%d m27552=%d m27568=%d xfbA=%08X m27532=%08X",
                          int(Memory::Read32(b - 27564u)), int(Memory::Read32(b - 27576u)), int(Memory::Read32(b - 27572u)),
                          Memory::Read16(b - 27540u), Memory::Read16(b - 27538u), Memory::Read16(b - 27536u),
                          Memory::Read16(b - 31712u), Memory::Read16(b - 27456u), unsigned(g_gxPeToken),
                          int(Memory::Read32(b - 27560u)), int(Memory::Read32(b - 27552u)), int(Memory::Read32(b - 27568u)),
                          Memory::Read32(0x80270150u + 8u * Memory::Read32(b - 27584u)), Memory::Read32(b - 27532u));
        }
    }
    if (g_inRetrace && thread == g_retraceThread) {
        return;
    }
    const bool outerInRetrace = g_inRetrace;
    const uint32_t outerThread = g_retraceThread;
    g_inRetrace = true;
    g_retraceThread = thread;
    // An interrupt handler runs with external interrupts disabled (MSR[EE] cleared on entry), so a
    // callback that restores interrupts does not let another interrupt run inside it. Pending ones
    // are taken when the handler returns (OSRestoreInterrupts below).
    const int32_t irqLevel = OS__DisableInterrupts_801a65ac();
    WiiUVIAdvanceRetrace();
    const uint32_t count = g_retraceCount;
    if (ctx != nullptr) {
        static int logs = 0;
        if (logs < 4) {
            ++logs;
            WiiUNativeLog("vi: retrace %u pre=%08X post=%08X", count, g_preCallback, g_postCallback);
        }
        ctx->gpr[3] = kRetraceQueue;
        OSWakeupThread_HLE_801aaaa4(ctx);
        if (g_preCallback != 0) {
            ctx->gpr[3] = count;
            InvokeIndirectCpu(g_preCallback, ctx);
        }
        if (g_postCallback != 0) {
            ctx->gpr[3] = count;
            InvokeIndirectCpu(g_postCallback, ctx);
        }
    }
    g_inRetrace = outerInRetrace;
    g_retraceThread = outerThread;
    OS__RestoreInterrupts_801a65d4(irqLevel);
}

PPC_NATIVE_OVERRIDE_VOID(8010AB28, WiiUVIInit, (CpuContext* ctx), (ctx));
PPC_NATIVE_OVERRIDE_VOID(8010A930, WiiUVIInit, (CpuContext* ctx), (ctx));
PPC_NATIVE_OVERRIDE_VOID(8010A818, WiiUVISetPreRetraceCallback, (CpuContext* ctx), (ctx));
PPC_NATIVE_OVERRIDE_VOID(8010A85C, WiiUVISetPostRetraceCallback, (CpuContext* ctx), (ctx));
PPC_NATIVE_OVERRIDE_VOID(8010B468, WiiUVIConfigure, (CpuContext* ctx), (ctx));
PPC_NATIVE_OVERRIDE_VOID(8010BC04, WiiUVIFlush, (CpuContext* ctx), (ctx));
PPC_NATIVE_OVERRIDE_VOID(8010BD20, WiiUVISetNextFrameBuffer, (CpuContext* ctx), (ctx));
PPC_NATIVE_OVERRIDE_VOID(8010BD8C, WiiUVISetBlack, (CpuContext* ctx), (ctx));
PPC_NATIVE_OVERRIDE_VOID(8010BE08, WiiUVIGetRetraceCount, (CpuContext* ctx), (ctx));
PPC_NATIVE_OVERRIDE_VOID(8010BF20, WiiUVIGetCurrentLine, (CpuContext* ctx), (ctx));
