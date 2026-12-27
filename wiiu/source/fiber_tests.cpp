#include "fiber_tests.h"
#include "host_context.h"
#if defined(__WIIU__)
#include "isa/ppc_isa_fpenv.h"
#endif

#include <cstdint>
#include <cstring>

namespace
{
HostContext::Handle g_scheduler = nullptr;
int g_fiberStage = 0;
#if defined(__powerpc__) || defined(__PPC__) || defined(__POWERPC__)
bool g_fiberSawNi = false;
#if defined(__WIIU__)
bool g_fiberSawSoftwareNi = false;
#endif

std::uint32_t ReadFpscr() noexcept
{
    double raw = 0.0;
    __asm__ __volatile__("mffs %0" : "=f"(raw));
    std::uint64_t bits = 0;
    std::memcpy(&bits, &raw, sizeof(bits));
    return static_cast<std::uint32_t>(bits);
}

void WriteFpscr(std::uint32_t fpscr) noexcept
{
    const std::uint64_t bits = fpscr;
    double raw = 0.0;
    std::memcpy(&raw, &bits, sizeof(bits));
    __asm__ __volatile__("mtfsf 255,%0" : : "f"(raw));
}
#endif

void FiberEntry(void *)
{
    g_fiberStage = 1;
#if defined(__powerpc__) || defined(__PPC__) || defined(__POWERPC__)
    // Set FPSCR[NI] in this fiber, then yield. The scheduler must see its own
    // original state; this fiber must see NI still set when it resumes.
    WriteFpscr(ReadFpscr() | 0x4u);
#if defined(__WIIU__)
    g_mkwHostNiActive = true;
    g_mkwNiFlushThreshold = kMkwNiFlushThreshold;
#endif
#endif
    HostContext::Switch(g_scheduler);
    g_fiberStage = 2;
#if defined(__powerpc__) || defined(__PPC__) || defined(__POWERPC__)
    g_fiberSawNi = (ReadFpscr() & 0x4u) != 0;
#if defined(__WIIU__)
    g_fiberSawSoftwareNi = g_mkwHostNiActive &&
                           g_mkwNiFlushThreshold == kMkwNiFlushThreshold;
    g_mkwHostNiActive = false;
    g_mkwNiFlushThreshold = 0.0;
#endif
    WriteFpscr(ReadFpscr() & ~0x4u);
#endif
    HostContext::Switch(g_scheduler);
    g_fiberStage = 3;
    HostContext::Switch(g_scheduler);
}
}

bool RunWiiUPowerPCFiberSmokeTest()
{
    g_fiberStage = 0;
    g_scheduler = nullptr;
#if defined(__powerpc__) || defined(__PPC__) || defined(__POWERPC__)
    g_fiberSawNi = false;
#if defined(__WIIU__)
    g_fiberSawSoftwareNi = false;
    const bool originalSoftwareNi = g_mkwHostNiActive;
    const double originalNiThreshold = g_mkwNiFlushThreshold;
    g_mkwHostNiActive = false;
    g_mkwNiFlushThreshold = 0.0;
#endif
    const std::uint32_t originalFpscr = ReadFpscr();
    WriteFpscr(originalFpscr & ~0x4u);
#endif
    if (!HostContext::InitializeScheduler(&g_scheduler) || g_scheduler == nullptr) {
#if defined(__powerpc__) || defined(__PPC__) || defined(__POWERPC__)
        WriteFpscr(originalFpscr);
#if defined(__WIIU__)
        g_mkwHostNiActive = originalSoftwareNi;
        g_mkwNiFlushThreshold = originalNiThreshold;
#endif
#endif
        return false;
    }

    HostContext::Handle fiber = HostContext::Create(64u * 1024u, FiberEntry, nullptr);
    if (fiber == nullptr) {
        HostContext::ShutdownScheduler(g_scheduler);
        g_scheduler = nullptr;
#if defined(__powerpc__) || defined(__PPC__) || defined(__POWERPC__)
        WriteFpscr(originalFpscr);
#if defined(__WIIU__)
        g_mkwHostNiActive = originalSoftwareNi;
        g_mkwNiFlushThreshold = originalNiThreshold;
#endif
#endif
        return false;
    }

    HostContext::Switch(fiber);
    const bool firstYield = g_fiberStage == 1;
#if defined(__powerpc__) || defined(__PPC__) || defined(__POWERPC__)
    const bool schedulerFpscrRestored = (ReadFpscr() & 0x4u) == 0;
#endif
    HostContext::Switch(fiber);
    const bool secondYield = g_fiberStage == 2;
#if defined(__powerpc__) || defined(__PPC__) || defined(__POWERPC__)
    const bool schedulerFpscrRestoredAgain = (ReadFpscr() & 0x4u) == 0;
#endif

    // Leave the fiber suspended before freeing its stack.
    HostContext::Destroy(fiber);
    HostContext::ShutdownScheduler(g_scheduler);
    g_scheduler = nullptr;
#if defined(__powerpc__) || defined(__PPC__) || defined(__POWERPC__)
    WriteFpscr(originalFpscr);
#if defined(__WIIU__)
    const bool schedulerSoftwareNiRestored = !g_mkwHostNiActive &&
                                              g_mkwNiFlushThreshold == 0.0;
    g_mkwHostNiActive = originalSoftwareNi;
    g_mkwNiFlushThreshold = originalNiThreshold;
    return firstYield && secondYield && g_fiberSawNi && g_fiberSawSoftwareNi &&
           schedulerFpscrRestored && schedulerFpscrRestoredAgain &&
           schedulerSoftwareNiRestored;
#else
    return firstYield && secondYield && g_fiberSawNi &&
           schedulerFpscrRestored && schedulerFpscrRestoredAgain;
#endif
#else
    return firstYield && secondYield;
#endif
}

