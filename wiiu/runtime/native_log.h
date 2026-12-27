#pragma once

#include <cstddef>
#include <cstdint>

bool WiiUNativeLogInitialize();
void WiiUNativeLogShutdown();
void WiiUNativeLog(const char* format, ...);
void WiiUNativeLogFatal(const char* heading, const char* details,
                        uint32_t guestPc = 0, uint32_t guestLr = 0) noexcept;
const char* WiiUNativeLogPath();
// testing.flag next to log.txt: the full log, the reports to a PC and the test switches. Without it, the game as
// it is meant to be played: only the start and errors are written.
bool WiiUTesting();

