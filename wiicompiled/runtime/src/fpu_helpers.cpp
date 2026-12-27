#if defined(__WIIU__)
#include <coreinit/thread.h>
#include <coreinit/time.h>
#endif
#include "ppc_runtime.h"
#include "memory.h"
#include "memory_access.h"
#include "isa/ppc_isa_cr.h"

#include <cmath>
#include <cstdint>

namespace {

// Broadway Manual 12.2: FEX (bit 1) and VX (bit 2) are status summaries derived
// from the other bits; mtfsf/mtfsfi cannot set them explicitly.
constexpr uint32_t kFpscrReadOnlySummaryMask = 0x60000000u;

double RoundNearestEven(double value) {
    const double floor_value = std::floor(value);
    const double frac = value - floor_value;
    if (frac < 0.5) {
        return floor_value;
    }
    if (frac > 0.5) {
        return floor_value + 1.0;
    }

    const double half = floor_value / 2.0;
    return half == std::floor(half) ? floor_value : floor_value + 1.0;
}
}

// CurrentCpuContext() aborts on a null context (isa/ppc_isa_context.h), so it
// never returns nullptr - none of the helpers below guard against one.
extern "C" void PPC_Mtfsf(uint32_t fieldMask, double source) {
    CpuContext* cpu = CurrentCpuContext();

    fieldMask &= 0xFFu;

    // A mask of 0 means update nothing. Do not force it to 0xFF.
    if (fieldMask == 0) {
        return;
    }

    // Broadway Manual 12.2: "The low-order 32 bits of frB are placed into the
    // FPSCR..." - on a little-endian host that is the low word of the FPR.
    const uint32_t incoming = PPC_FprLowWordInline(source);

    if (fieldMask == 0xFFu) {
        cpu->fpscr = (cpu->fpscr & kFpscrReadOnlySummaryMask) |
                     (incoming & ~kFpscrReadOnlySummaryMask);
        MkwApplyHostNiMode(cpu->fpscr);
        return;
    }

    for (int field = 0; field < 8; ++field) {
        // PowerPC bit numbering is reversed relative to typical host masks.
        if ((fieldMask & (1u << (7 - field))) == 0) {
            continue;
        }

        // Field 0 is bits 0-3 (MSB of FPSCR); field 7 is bits 28-31.
        const int shift = (7 - field) * 4;
        uint32_t mask = 0xFu << shift;

        if (field == 0) {
            mask &= ~kFpscrReadOnlySummaryMask;
        }

        cpu->fpscr = (cpu->fpscr & ~mask) | (incoming & mask);
    }
    MkwApplyHostNiMode(cpu->fpscr);
}

extern "C" void PPC_Mtfsb1(uint32_t bit) {
    CpuContext* cpu = CurrentCpuContext();

    bit &= 31u;

    // Broadway Manual p479: bits 1 and 2 (FEX and VX) cannot be explicitly set.
    if (bit == 1 || bit == 2) {
        return;
    }

    const uint32_t shift = 31u - bit;
    cpu->fpscr |= (1u << shift);
    MkwApplyHostNiMode(cpu->fpscr);
}

extern "C" void PPC_Mtfsb0(uint32_t bit) {
    CpuContext* cpu = CurrentCpuContext();

    bit &= 31u;

    const uint32_t shift = 31u - bit;
    cpu->fpscr &= ~(1u << shift);
    MkwApplyHostNiMode(cpu->fpscr);
}

extern "C" void PPC_Mtfsfi(uint32_t field, uint32_t value) {
    CpuContext* cpu = CurrentCpuContext();

    field &= 7u;
    const uint32_t shift = (7u - field) * 4u;
    uint32_t mask = 0xFu << shift;
    if (field == 0) {
        mask &= ~kFpscrReadOnlySummaryMask;
    }

    cpu->fpscr = (cpu->fpscr & ~mask) | ((value & 0xFu) << shift);
    MkwApplyHostNiMode(cpu->fpscr);
}

extern "C" double PPC_Mffs() {
    // Broadway Manual 12.2: the FPSCR is placed into the low-order bits of frD;
    // the high-order bits are architecturally undefined and left zero here.
    return PpcBitCastToDoubleInline(static_cast<uint64_t>(CurrentCpuContext()->fpscr));
}

// PPC_Fctiwz is defined inline in ppc_runtime.h. It is the single most emitted
// float helper in the translation (1,051 sites) and this build has no LTO, so
// an out-of-line definition made every fctiwz a full caller-saved register
// barrier around two compares and a cvttsd2si. PPC_Fctiw below shares the same
// isa pack/clamp inlines so the two cannot drift apart.

extern "C" double PPC_Fctiw(double value) {
    const uint32_t rn = CurrentCpuContext()->fpscr & 0x3u;

    double rounded = value;
    switch (rn) {
    case 0:
        rounded = RoundNearestEven(value);
        break;
    case 1:
        rounded = std::trunc(value);
        break;
    case 2:
        rounded = std::ceil(value);
        break;
    case 3:
        rounded = std::floor(value);
        break;
    }

    return PpcPackIntegerWordInline(PpcClampIntegerWordInline(rounded));
}

// stfiwx stores the low 32 bits of an FPR as raw integer data with no
// floating-point conversion - the store half of the fctiwz -> stfiwx idiom.
extern "C" void PPC_Stfiwx(uint32_t addr, double fprValue) {
    Memory::Write32(addr, PPC_FprLowWordInline(fprValue));
}

#if defined(__WIIU__)
// fp_check.flag: compare the CPU's own fmuls/fmadds/fmsubs/fnmadds/fnmsubs with the software model
// of the guest's (what every other host uses) on random singles, doubles and near-tie sums.
void WiiUNativeLog(const char* format, ...);
// A branch on CR0 whose record instruction sits in another basic block (two ways in). GCC emits this
// for guest compares; Cemu 2.6's recompiler was seen taking the wrong side of it.
extern "C" int WiiUCrEdge(int path, int value);
__asm__(R"(
    .section .text.WiiUCrEdge,"ax",@progbits
    .align 4
    .globl WiiUCrEdge
    .type WiiUCrEdge,@function
WiiUCrEdge:
    cmpwi 3,0
    li 10,-1
    beq 5f
    mr. 9,4
    clrlwi 10,10,4
    blt 3f
1:  bne 2f
    li 3,0
    blr
2:  li 3,1
    blr
5:  mr. 9,4
    clrlwi 10,10,4
    bge 1b
3:  li 3,-1
    blr
    .size WiiUCrEdge,.-WiiUCrEdge
    .previous
)");

extern "C" void WiiUFpSelfTest() {
    {
        uint32_t wrong[2] = {};
        for (int i = 0; i < 30000; ++i) {
            if (i % 1500 == 0) OSSleepTicks(OSMillisecondsToTicks(20));  // lets Cemu recompile it meanwhile
            const int value = (i % 3) - 1;
            for (int path = 0; path < 2; ++path) wrong[path] += WiiUCrEdge(path, value) != value;
        }
        WiiUNativeLog("fpcheck: CR0 across blocks, 30000 cases: %u wrong via the far path, %u via the near path",
                      unsigned(wrong[0]), unsigned(wrong[1]));
    }
    uint64_t state = 0x9E3779B97F4A7C15ull;
    const auto next = [&state]() { state ^= state << 13; state ^= state >> 7; state ^= state << 17; return state; };
    const auto value = [&next](int kind) {
        const uint64_t r = next();
        const uint64_t exponent = 1023u - 12u + ((r >> 53) % 25u);
        uint64_t bits = (r & 0x800FFFFFFFFFFFFFull) | (exponent << 52);
        if (kind != 0) bits &= ~0x1FFFFFFFull;  // exact single
        return PpcBitCastToDoubleInline(bits);
    };
    uint32_t bad[5] = {}, shown = 0;
    constexpr uint32_t kCases = 200000u;
    for (uint32_t i = 0; i < kCases; ++i) {
        const int kind = (i & 7u) != 0u;  // mostly singles, as in the game
        const double a = value(kind), c = value(kind);
        double b = value(kind);
        if ((i & 3u) == 3u) b = static_cast<double>(static_cast<float>(-a * c));  // heavy cancellation
        const auto neg = [](float v) { return std::isnan(v) ? v : -v; };
        const float madd = PpcForceSingleValueInline(PpcAccurateSingleMaddIntermediateInline<false>(a, c, b));
        const float msub = PpcForceSingleValueInline(PpcAccurateSingleMaddIntermediateInline<true>(a, c, b));
        const float soft[5] = {PpcForceSingleValueInline(a * PpcForce25BitInline(c)), madd, msub, neg(madd), neg(msub)};
        const float hard[5] = {static_cast<float>(PpcFmulsInline(a, c)), static_cast<float>(PpcFmaddsInline(a, c, b)),
                               static_cast<float>(PpcFmsubsInline(a, c, b)), static_cast<float>(PpcFnmaddsInline(a, c, b)),
                               static_cast<float>(PpcFnmsubsInline(a, c, b))};
        for (int k = 0; k < 5; ++k) {
            if (PpcBitCastToU32Inline(soft[k]) == PpcBitCastToU32Inline(hard[k])) continue;
            ++bad[k];
            if (shown < 8u) {
                ++shown;
                WiiUNativeLog("fpcheck: op %d single %d a=%.17g c=%.17g b=%.17g soft %08X hard %08X", k, kind, a, c, b,
                              PpcBitCastToU32Inline(soft[k]), PpcBitCastToU32Inline(hard[k]));
            }
        }
    }
    // Loads, stores and compares on raw bit patterns: denormals, infinities and NaNs included.
    uint32_t badLoad = 0, badStore = 0, badCompare = 0, badMove = 0;
    for (uint32_t i = 0; i < kCases; ++i) {
        uint32_t bits = static_cast<uint32_t>(next() >> 20);
        if ((i & 3u) == 1u) bits &= 0x807FFFFFu;                 // denormal or zero
        if ((i & 3u) == 2u) bits |= 0x7F800000u;                 // infinity or NaN
        volatile uint32_t cell = bits;
        double hard;
        __asm__ __volatile__("lfs %0,0(%1)" : "=d"(hard) : "b"(&cell) : "memory");
        const double soft = MemoryInline::PpcSingleBitsToDouble(bits);
        if (PpcBitCastToU64Inline(hard) != PpcBitCastToU64Inline(soft)) {
            if (badLoad++ < 3u) WiiUNativeLog("fpcheck: lfs %08X soft %016llX hard %016llX", bits,
                static_cast<unsigned long long>(PpcBitCastToU64Inline(soft)), static_cast<unsigned long long>(PpcBitCastToU64Inline(hard)));
        }
        __asm__ __volatile__("stfs %1,0(%0)" : : "b"(&cell), "d"(hard) : "memory");
        if (cell != bits) ++badMove;                             // pointers copied through FPRs
        // stfs of a full double, exponents around and below the single range.
        uint64_t wide = (next() & 0x800FFFFFFFFFFFFFull) | (static_cast<uint64_t>(870u + (next() >> 40) % 285u) << 52);
        const double value64 = PpcBitCastToDoubleInline(wide);
        __asm__ __volatile__("stfs %1,0(%0)" : : "b"(&cell), "d"(value64) : "memory");
        const uint32_t softStore = MemoryInline::ConvertPpcDoubleToSingleBits(value64);
        if (cell != softStore) {
            if (badStore++ < 3u) WiiUNativeLog("fpcheck: stfs %016llX soft %08X hard %08X", static_cast<unsigned long long>(wide), softStore, static_cast<uint32_t>(cell));
        }
        const double other = (i & 7u) == 7u ? hard : value64;
        uint32_t cr = 0x12345678u;
        SetCRFloatResident(cr, 1, hard, other);
        const uint32_t nibble = (std::isnan(hard) || std::isnan(other)) ? 1u : hard < other ? 8u : hard > other ? 4u : 2u;
        if (cr != ((0x12345678u & ~0x0F000000u) | (nibble << 24))) ++badCompare;
    }
    // Would the CPU's own estimate instructions do? (information only, nothing uses them yet)
    uint32_t badFrsqrte = 0, badFres = 0;
    for (uint32_t i = 0; i < 50000u; ++i) {
        const double v = std::fabs(value(1)), w = value(1);
        double e;
        __asm__("frsqrte %0,%1" : "=d"(e) : "d"(v));
        badFrsqrte += PpcBitCastToU64Inline(e) != PpcBitCastToU64Inline(PpcApproximateReciprocalSquareRootInline(v));
        __asm__("fres %0,%1" : "=d"(e) : "d"(w));
        badFres += PpcBitCastToU64Inline(e) != PpcBitCastToU64Inline(PpcApproximateReciprocalInline(w));
    }
    WiiUNativeLog("fpcheck: estimates done");
    // NI: a denormal single product must come out as zero with the bit set and survive without it.
    double ni[2];
    const bool niBefore = g_mkwHostNiActive;
    for (int on = 0; on < 2; ++on) { MkwSetHardwareNi(on != 0); volatile double t = 0x1p-100; ni[on] = PpcFmulsInline(t, 0x1p-30); }
    MkwSetHardwareNi(niBefore);
    WiiUNativeLog("fpcheck: estimates differ: frsqrte %u fres %u of 50000; NI off %g on %g", badFrsqrte, badFres, ni[0], ni[1]);
    WiiUNativeLog("fpcheck: %u bit patterns, differences: load %u load+store %u store %u compare %u", kCases, badLoad, badMove, badStore, badCompare);
    WiiUNativeLog("fpcheck: %u cases, differences: fmuls %u fmadds %u fmsubs %u fnmadds %u fnmsubs %u", kCases,
                  bad[0], bad[1], bad[2], bad[3], bad[4]);
}
#endif
