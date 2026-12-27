#include <coreinit/thread.h>
#include <coreinit/time.h>
#include <whb/proc.h>
#include <whb/sdcard.h>

#include <cstdio>

extern "C" void __wrap___do_global_ctors_aux()
{
    // Loader isolation build only: deliberately bypass all product static
    // constructors to distinguish RPX loading from pre-main runtime failure.
}

int main(int, char**)
{
    WHBProcInit();
    if (WHBMountSdCard()) {
        const char* mount = WHBGetSdCardMountPath();
        if (mount != nullptr) {
            char path[512]{};
            std::snprintf(path, sizeof(path),
                          "%s/wiiu/apps/scooby_refrightened_wiiu/loader_probe.txt", mount);
            if (std::FILE* file = std::fopen(path, "wb")) {
                static constexpr char marker[] = "PASS: large RPX reached probe main\n";
                std::fwrite(marker, 1, sizeof(marker) - 1u, file);
                std::fflush(file);
                std::fclose(file);
            }
        }
    }
    while (WHBProcIsRunning()) {
        OSSleepTicks(OSMillisecondsToTicks(16));
    }
    WHBProcShutdown();
    return 0;
}
