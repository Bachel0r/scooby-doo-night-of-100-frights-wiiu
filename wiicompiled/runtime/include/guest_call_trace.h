#pragma once

#include <cstdint>

struct CpuContext;

// Binary trace format: 8-byte "GCTR1BE\n" header followed by big-endian
// records {sequence:u64, entry:u32, lr:u32, r1:u32, r14_r31_hash:u32}.
// Desktop enables it with MKW_GUEST_CALL_TRACE=<path>; platform products may
// enable it explicitly before entering guest code.
bool GuestCallTraceEnable(const char* path) noexcept;
#if defined(__WIIU__)
// Every InvokeDirectCpu/InvokeIndirectCpu passes here: only a recording trace pays for the call.
inline bool g_guestCallTraceActive = false;
void GuestCallTraceRecordEntrySlow(uint32_t entry, const CpuContext* cpu) noexcept;
inline __attribute__((always_inline)) void GuestCallTraceRecordEntry(uint32_t entry, const CpuContext* cpu) noexcept {
    if (g_guestCallTraceActive) [[unlikely]] GuestCallTraceRecordEntrySlow(entry, cpu);
}
#else
void GuestCallTraceRecordEntry(uint32_t entry, const CpuContext* cpu) noexcept;
#endif
void GuestCallTraceFlush() noexcept;
void GuestCallTraceDisable() noexcept;

