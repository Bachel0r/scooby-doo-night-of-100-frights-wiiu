#include <cstdint>

#include <coreinit/thread.h>
#include <coreinit/time.h>
#include <whb/log.h>
#include <whb/log_console.h>
#include <whb/proc.h>

#include "controller_input.h"
#include "game_data_path.h"
#include "runtime_pad_bridge.h"
#include "fiber_tests.h"
#include "guest_memory_tests.h"
#include "guest_flat_memory_tests.h"
#include "guest_flat_memory_runtime_tests.h"

extern "C" int WiiUScalarIsaSmokeTest();
bool RunWiiURuntimePadHleSmokeTest();

#if !defined(__BYTE_ORDER__) || !defined(__ORDER_BIG_ENDIAN__)
#error "The Wii U cross-compiler must expose byte-order macros"
#endif
static_assert(sizeof(void *) == 4, "Wii U targets must use 32-bit pointers");
static_assert(__BYTE_ORDER__ == __ORDER_BIG_ENDIAN__,
              "GameCube guest RAM must match the Wii U big-endian CPU");

namespace
{
constexpr const char *kAppName = "Scooby-Doo Refrightened";
constexpr const char *kPortStage = "Wii U native input / memory bootstrap";

void PrintPlatformDiagnostics()
{
    WHBLogPrintf("%s", kAppName);
    WHBLogPrintf("%s", kPortStage);
    WHBLogPrintf("------------------------------");
    WHBLogPrintf("Target: Nintendo Wii U / Cafe OS");
    WHBLogPrintf("Pointer size: %u bytes",
                 static_cast<unsigned>(sizeof(void *)));
    WHBLogPrintf("Host byte order: big-endian");
    WHBLogPrintf("uintptr_t size: %u bytes",
                 static_cast<unsigned>(sizeof(std::uintptr_t)));
#if defined(__PPC__) || defined(__powerpc__) || defined(__POWERPC__)
    WHBLogPrintf("Compiler target: PowerPC");
#else
    WHBLogPrintf("WARNING: compiler did not define a PowerPC macro");
#endif
    const bool memoryOk = RunWiiUGuestMemorySmokeTests();
    const bool guestFlatOk = RunWiiUGuestFlatSmokeTests();
    const bool runtimeMemoryOk = RunWiiUGuestFlatRuntimeSmokeTests();
    const bool inputOk = ControllerInput::RunSmokeTests();
    const bool runtimePadHleOk = runtimeMemoryOk && RunWiiURuntimePadHleSmokeTest();
    const bool fiberOk = RunWiiUPowerPCFiberSmokeTest();
    const bool scalarIsaOk = WiiUScalarIsaSmokeTest() != 0;
    WHBLogPrintf("MEM1 alias / BE memory tests: %s", memoryOk ? "PASS" : "FAIL");
    WHBLogPrintf("GuestFlat checked buffers: %s", guestFlatOk ? "PASS" : "FAIL");
    WHBLogPrintf("Runtime endian / checked access: %s", runtimeMemoryOk ? "PASS" : "FAIL");
    WHBLogPrintf("Translated PAD HLE / native bridge: %s", runtimePadHleOk ? "PASS" : "FAIL");
    WHBLogPrintf("Controller mapping tests: %s", inputOk ? "PASS" : "FAIL");
    WHBLogPrintf("PowerPC libco fiber switch: %s", fiberOk ? "PASS" : "FAIL");
    WHBLogPrintf("PowerPC scalar SIMD helpers: %s", scalarIsaOk ? "PASS" : "FAIL");
    WHBLogPrintf("Game is not linked yet; this is a hardware/input bootstrap.");
    WHBLogPrintf("Live controller state is reported below.");
    WHBLogPrintf("Close with the HOME menu.");
}

void PrintControllerStatus()
{
    for (unsigned port = 0; port < ControllerInput::kPortCount; ++port) {
        const auto &state = ControllerInput::GetPort(port);
        if (!state.connected) {
            continue;
        }
        WHBLogPrintf("GC Port %u: %s ch%u buttons=%04X",
                     port + 1,
                     ControllerInput::SourceName(state.source),
                     state.sourceChannel,
                     static_cast<unsigned>(state.buttons));
        WHBLogPrintf("  stick %.2f,%.2f c-stick %.2f,%.2f triggers %.2f,%.2f",
                     state.stickX, state.stickY,
                     state.substickX, state.substickY,
                     state.triggerL, state.triggerR);
    }
}
} // namespace

int main(int, char **)
{
    WHBProcInit();
    WHBLogConsoleInit();

    const bool gameDataReady = ConfigureWiiUGameDataRoot();
    WHBLogPrintf("Local GIHE78 data on SD: %s", gameDataReady ? "found" : "not found");

    const bool inputInitialized = PADInit() != 0;
    WHBLogPrintf("Controller input initialization: %s",
                 inputInitialized ? "ready" : "failed");
    WHBLogPrintf("GameCube PAD HLE: %s", inputInitialized ? "ready" : "failed");
    WHBLogPrintf("Native GameCube Adapter HPAD: %s",
                 ControllerInput::IsNativeAdapterBackendAvailable() ? "available" : "not initialized");
    PrintPlatformDiagnostics();

    unsigned frame = 0;
    PADStatus padStatuses[PAD_CHANMAX]{};
    while (WHBProcIsRunning()) {
        // Exercise the same PADRead ABI that the translated GameCube game uses.
        (void)PADRead(padStatuses);
        if ((frame++ % 20u) == 0u) {
            WHBLogPrintf("--- Controller scan ---");
            PrintControllerStatus();
        }
        WHBLogConsoleDraw();
        OSSleepTicks(OSMillisecondsToTicks(100));
    }

    ControllerInput::Shutdown();
    WHBLogConsoleFree();
    WHBProcShutdown();
    return 0;
}

