#include <whb/proc.h>
#include <whb/sdcard.h>

#include <coreinit/thread.h>
#include <coreinit/time.h>

#include <cstdint>
#include <cstdio>

using Constructor = void (*)();

extern "C" Constructor __CTOR_LIST__[];
extern "C" Constructor __CTOR_END__[];

// WUT normally invokes the complete table before main. The probe defers it so
// every product constructor can be journalled individually on SD.
extern "C" void __wrap___do_global_ctors_aux()
{
}

namespace {
void WriteStage(const char* path, const char* stage, unsigned index,
                Constructor constructor)
{
    std::FILE* file = std::fopen(path, "ab");
    if (file == nullptr) return;
    std::fprintf(file, "%s %u %p\n", stage, index,
                 reinterpret_cast<void*>(constructor));
    std::fflush(file);
    std::fclose(file);
}
}

int main(int, char**)
{
    WHBProcInit();
    if (!WHBMountSdCard()) {
        return 2;
    }

    const char* mount = WHBGetSdCardMountPath();
    if (mount == nullptr || mount[0] == '\0') {
        return 3;
    }

    char path[512]{};
    std::snprintf(path, sizeof(path),
                  "%s/wiiu/apps/scooby_refrightened_wiiu/ctor_probe.txt",
                  mount);
    std::FILE* file = std::fopen(path, "wb");
    if (file == nullptr) {
        return 4;
    }
    std::setvbuf(file, nullptr, _IONBF, 0);
    std::fprintf(file, "START ctor probe list=%p end=%p\n",
                 static_cast<void*>(__CTOR_LIST__),
                 static_cast<void*>(__CTOR_END__));
    std::fflush(file);
    std::fclose(file);

    unsigned index = 0;
    for (Constructor* entry = __CTOR_END__ - 1; entry > __CTOR_LIST__; --entry) {
        const Constructor constructor = *entry;
        const uintptr_t address = reinterpret_cast<uintptr_t>(constructor);
        if (address == 0 || address == static_cast<uintptr_t>(-1)) {
            continue;
        }
        WriteStage(path, "BEGIN", index, constructor);
        constructor();
        WriteStage(path, "PASS", index, constructor);
        ++index;
    }
    file = std::fopen(path, "ab");
    if (file != nullptr) {
        std::fprintf(file, "COMPLETE %u\n", index);
        std::fflush(file);
        std::fclose(file);
    }

    while (WHBProcIsRunning()) {
        OSSleepTicks(OSMillisecondsToTicks(16));
    }
    WHBProcShutdown();
    return 0;
}
