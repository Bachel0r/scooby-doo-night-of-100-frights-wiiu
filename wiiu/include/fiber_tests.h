#pragma once

// Hardware smoke test for the runtime's Wii U HostContext adapter backed by
// vendored 32-bit big-endian PowerPC libco. Checks cooperative stack switching
// and FPSCR[NI] isolation; full FPSCR/exception and Cafe OS state coverage is
// still outstanding.
bool RunWiiUPowerPCFiberSmokeTest();

