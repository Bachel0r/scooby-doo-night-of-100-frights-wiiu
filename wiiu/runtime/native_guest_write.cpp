#include "gx_guest_write.h"

#if defined(__WIIU__)
// These GX cache notifications are implemented by the translated GX HLE objects
// included in the native product; keep desktop host rendering out of this file.
void MarkTexObjsDirtyForRange(uint32_t addr, uint32_t size);
void MarkTlutObjsDirtyForRange(uint32_t addr, uint32_t size);
extern "C" void GxNotifyDisplayListMemoryWrite(uint32_t addr, uint32_t size);
#endif

extern "C" void GxNotifyGuestRamDmaWrite(uint32_t addr, uint32_t size)
{
    GxGuestWrite::NotifyWrite(addr, size);
#if defined(__WIIU__)
    MarkTexObjsDirtyForRange(addr, size);
    MarkTlutObjsDirtyForRange(addr, size);
    GxNotifyDisplayListMemoryWrite(addr, size);
#endif
}

