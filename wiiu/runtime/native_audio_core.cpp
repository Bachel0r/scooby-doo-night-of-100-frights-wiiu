#include "abi_bridge.h"
#include "hle_stubs.h"
#include "memory.h"
#include "native_log.h"

#include <cstdint>

namespace {

constexpr uint32_t kAIInitialized = 0x80271108u;
constexpr uint32_t kAICallbackBusy = 0x8027110Cu;
constexpr uint32_t kAICallbackStack = 0x80271100u;
constexpr uint32_t kAIDmaCallback = 0x802710FCu;

uint32_t g_dmaCallback = 0;
uint32_t g_dmaStart = 0;
uint32_t g_dmaLength = 0;
uint32_t g_streamPlaying = 0;
uint32_t g_dspRate = 0;     // SDK encoding: 0 = 32 kHz, 1 = 48 kHz.
uint32_t g_streamRate = 0;
uint32_t g_streamVolLeft = 0;
uint32_t g_streamVolRight = 0;
bool g_dmaRunning = false;
bool g_dspInitialized = false;

extern "C" void WiiUAIInit(uint32_t callbackStack) {
    Memory::TryWrite32(kAIDmaCallback, 0);
    Memory::TryWrite32(kAICallbackBusy, 0);
    Memory::TryWrite32(kAICallbackStack, callbackStack);
    Memory::TryWrite32(kAIInitialized, 1);
    WiiUNativeLog("audio: AIInit deferred native state ready");
}

extern "C" uint32_t WiiUAIRegisterDMACallback(uint32_t callback) {
    WiiUNativeLog("audio: AIRegisterDMACallback begin callback=%08X", callback);
    const uint32_t old = g_dmaCallback;
    g_dmaCallback = callback;
    Memory::TryWrite32(kAIDmaCallback, callback);
    WiiUNativeLog("audio: AIRegisterDMACallback complete old=%08X", old);
    return old;
}

extern "C" void WiiUAIInitDMA(uint32_t start, uint32_t length) {
    WiiUNativeLog("audio: AIInitDMA start=%08X length=%08X", start, length);
    g_dmaStart = start & 0x1FFFFFE0u;
    g_dmaLength = length & 0x000FFFE0u;
}

extern "C" void WiiUAIStartDMA() {
    g_dmaRunning = true;
    WiiUNativeLog("audio: AIStartDMA start=%08X length=%08X", g_dmaStart, g_dmaLength);
}
extern "C" void WiiUAIStopDMA() { g_dmaRunning = false; }
extern "C" void WiiUAISetStreamPlayState(uint32_t state) { g_streamPlaying = state != 0; }
extern "C" uint32_t WiiUAIGetStreamPlayState() { return g_streamPlaying; }
extern "C" void WiiUAISetDSPSampleRate(uint32_t rate) { g_dspRate = rate & 1u; }
extern "C" uint32_t WiiUAIGetDSPSampleRate() { return g_dspRate; }
extern "C" void WiiUAISetStreamSampleRate(uint32_t rate) { g_streamRate = rate & 1u; }
extern "C" uint32_t WiiUAIGetStreamSampleRate() { return g_streamRate; }
extern "C" void WiiUAISetStreamVolLeft(uint32_t volume) { g_streamVolLeft = volume & 0xFFu; }
extern "C" void WiiUAISetStreamVolRight(uint32_t volume) { g_streamVolRight = volume & 0xFFu; }
extern "C" uint32_t WiiUAIGetStreamVolLeft() { return g_streamVolLeft; }

extern "C" void WiiUDSPInit() {
    g_dspInitialized = true;
    WiiUNativeLog("audio: DSP hardware deferred native state ready");
}
extern "C" void WiiUAXOutInitDSP(CpuContext* ctx) {
    g_dspInitialized = true;
    if (ctx != nullptr) {
        ctx->gpr[3] = 0;
    }
    WiiUNativeLog("audio: AX DSP bridge initialized");
}
extern "C" uint32_t WiiUDSPCheckInit() { return g_dspInitialized ? 1u : 0u; }
extern "C" uint32_t WiiUDSPAddTask(uint32_t task) { return task; }
extern "C" uint32_t WiiUDSPAssertTask(uint32_t task) { return task; }
extern "C" void WiiUDSPBootTask(uint32_t) { g_dspInitialized = true; }
extern "C" void WiiUDSPSendMail(uint32_t) {}
extern "C" uint32_t WiiUDSPCheckMailFrom() { return 0; }
extern "C" uint32_t WiiUDSPReadMailFrom() { return 0; }

} // namespace

PPC_NATIVE_OVERRIDE_VOID(800F47D0, WiiUAIInit, (uint32_t stack), (stack));
PPC_NATIVE_OVERRIDE(800F43BC, WiiUAIRegisterDMACallback, uint32_t,
                    (uint32_t callback), (callback));
PPC_NATIVE_OVERRIDE_VOID(800F4400, WiiUAIInitDMA,
                         (uint32_t start, uint32_t length), (start, length));
PPC_NATIVE_OVERRIDE_VOID(800F4488, WiiUAIStartDMA, (), ());

PPC_NATIVE_OVERRIDE_VOID(800F8DC0, WiiUDSPInit, (), ());
PPC_NATIVE_OVERRIDE_VOID(800F7124, WiiUAXOutInitDSP, (CpuContext* ctx), (ctx));
PPC_NATIVE_OVERRIDE(800F8E78, WiiUDSPCheckInit, uint32_t, (), ());
PPC_NATIVE_OVERRIDE(800F8F18, WiiUDSPAddTask, uint32_t, (uint32_t task), (task));
PPC_NATIVE_OVERRIDE(800F8F88, WiiUDSPAssertTask, uint32_t, (uint32_t task), (task));
PPC_NATIVE_OVERRIDE_VOID(800F9664, WiiUDSPBootTask, (uint32_t task), (task));
PPC_NATIVE_OVERRIDE_VOID(800F8DAC, WiiUDSPSendMail, (uint32_t mail), (mail));
PPC_NATIVE_OVERRIDE(800F8D84, WiiUDSPCheckMailFrom, uint32_t, (), ());
PPC_NATIVE_OVERRIDE(800F8D94, WiiUDSPReadMailFrom, uint32_t, (), ());
