#include "game_data_path.h"

#include <cstdio>

#include <whb/sdcard.h>

#include "runtime_config.h"
#if !defined(MKW_WIIU_BOOTSTRAP)
#include "native_log.h"
#else
static void WiiUNativeLog(const char*, ...) {}
#endif

namespace {
bool CemuSkipEarlyDolProbeRequested()
{
    constexpr const char* kFlag =
        "/vol/external01/wiiu/apps/scooby_refrightened_wiiu/cemu_skip_early_dol_probe.flag";
    if (std::FILE* file = std::fopen(kFlag, "rb")) {
        std::fclose(file);
        return true;
    }
    return false;
}
}

bool ConfigureWiiUGameDataRoot()
{
#if !defined(MKW_WIIU_BOOTSTRAP)
    if (WiiUInstalled()) {
        // dvd.cpp and scooby_dol_loader.cpp know the folder; the desktop settings are not needed (Cemu hangs in them).
        WiiUNativeLog("data: installed title, all files from its own package");
        return true;
    }
#endif
    if (!WHBMountSdCard()) {
        WiiUNativeLog("data: WHBMountSdCard FAILED");
        return false;
    }

    const char* mountPath = WHBGetSdCardMountPath();
    if (mountPath == nullptr || mountPath[0] == '\0') {
        WiiUNativeLog("data: SD mount path unavailable");
        return false;
    }

    char dataRoot[512]{};
    char dolPath[576]{};
    const int rootLength = std::snprintf(
        dataRoot, sizeof(dataRoot),
        "%s/wiiu/apps/scooby_refrightened_wiiu/Disc/DATA", mountPath);
    if (rootLength < 0 || static_cast<std::size_t>(rootLength) >= sizeof(dataRoot)) {
        WiiUNativeLog("data: SD mount path is too long");
        return false;
    }
    const int dolLength = std::snprintf(dolPath, sizeof(dolPath), "%s/sys/main.dol", dataRoot);
    if (dolLength < 0 || static_cast<std::size_t>(dolLength) >= sizeof(dolPath)) {
        WiiUNativeLog("data: main.dol path is too long");
        return false;
    }
    const bool cemuProbe = CemuSkipEarlyDolProbeRequested();
    if (cemuProbe) {
        WiiUNativeLog("data: CEMU PROBE MODE - early main.dol fopen skipped");
    } else {
        WiiUNativeLog("data: checking %s", dolPath);
        std::FILE* dol = std::fopen(dolPath, "rb");
        if (dol == nullptr) {
            WiiUNativeLog("data: main.dol open FAILED");
            return false;
        }
        std::fclose(dol);
    }

    // Cemu 2.6 currently terminates this WUHB while the translated runtime's
    // std::string-backed RuntimeConfig singleton is first initialized.  The
    // probe mode exists only to validate earlier native services (notably
    // CafeGLSL) in the emulator, so keep that desktop-STL path out of this
    // deliberately graphics-only run.  Physical Wii U startup is unchanged.
    if (cemuProbe) {
        WiiUNativeLog("data: CEMU PROBE MODE - runtime root publication deferred");
        return true;
    }

    // The actual DOL loader reads this shared runtime setting. Keep the mounted
    // volume available for all later reads during game startup and execution.
    RuntimeConfigFile::UseDvdRootForThisRun(dataRoot);
    WiiUNativeLog("data: DVD root configured at %s", dataRoot);
    return true;
}

