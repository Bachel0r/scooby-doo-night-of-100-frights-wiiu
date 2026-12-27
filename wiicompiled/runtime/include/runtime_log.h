#pragma once

#ifndef MKW_RUNTIME_LOG_H
#define MKW_RUNTIME_LOG_H

#include <cstdio>
#include <iostream>

#include "memory.h"

// Canonical module tags. Use one of these; never write a bare "[...]" prefix
// into a message. (A message whose text spans several output lines repeats the
// tag inline on the continuation lines - the macros only prefix the first.)
#define RT_TAG_RUNTIME "runtime"
#define RT_TAG_CONFIG "runtime-config"
#define RT_TAG_MEMORY "memory"
#define RT_TAG_MOD "mod"
#define RT_TAG_HLE "hle"
#define RT_TAG_OS "os"
#define RT_TAG_GX "gx"
#define RT_TAG_AUDIO "audio"
#define RT_TAG_NET "net"
#define RT_TAG_DVD "dvd"
#define RT_TAG_NAND "nand"
#define RT_TAG_RIIVOLUTION "riivolution"
#define RT_TAG_VI "vi"

#if defined(__WIIU__)
// libstdc++'s desktop stdout/stderr stream machinery is not a reliable logging
// backend in the native Cafe runtime.  Several early HLE stubs used RT_LOG and
// hard-faulted before doing any actual work.  Keep stream expressions source
// compatible, but discard them on Wii U; actionable native checkpoints use
// WiiUNativeLog explicitly and are persisted to SD.
class WiiUNullLogStream {
public:
    template <typename T>
    WiiUNullLogStream& operator<<(const T&) noexcept { return *this; }

    WiiUNullLogStream& operator<<(std::ostream& (*)(std::ostream&)) noexcept {
        return *this;
    }

    WiiUNullLogStream& operator<<(std::ios_base& (*)(std::ios_base&)) noexcept {
        return *this;
    }
};

#define RT_LOG(tag) WiiUNullLogStream{}
#define RT_LOGF(tag, ...) ((void)0)
// std::fflush(stderr) hard-faults in the Cafe runtime as well.
#define RT_FLUSH_STDERR() ((void)0)
#else
// Stream form:  RT_LOG(RT_TAG_OS) << "OSCreateThread failed" << std::endl;
#define RT_LOG(tag) (std::cerr << "[" tag "] ")

// printf form:  RT_LOGF(RT_TAG_GX, "invalid GXTexObj @0x%08X\n", addr);
// `tag` and the format string must both be literals; they are concatenated.
#define RT_LOGF(tag, ...) std::fprintf(stderr, "[" tag "] " __VA_ARGS__)
#define RT_FLUSH_STDERR() std::fflush(stderr)
#endif

// Shared epilogue for the `catch (const Memory::AccessViolation& e)` handlers
// spread across the HLE. `who` is the guest function or operation that faulted;
// the tag is its module.
inline void LogMemoryError(const char* tag, const char* who,
                           const ::Memory::AccessViolation& e)
{
#if defined(__WIIU__)
    (void)tag;
    (void)who;
    (void)e;
#else
    std::cerr << "[" << tag << "] " << who << ": memory error at 0x" << std::hex
              << e.address() << std::dec << " (" << e.reason() << ")" << std::endl;
#endif
}

#endif // MKW_RUNTIME_LOG_H
