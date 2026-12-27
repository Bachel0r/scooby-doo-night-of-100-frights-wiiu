#include "isa/ppc_isa_quantized.h"

// Compile/link and startup smoke coverage for Broadway's endian-independent scalar SIMD layer.
// This is not a game-runtime test; it checks paired-single arithmetic, lane mapping, packing and scalar conversion edge cases.
extern "C" int WiiUScalarIsaSmokeTest()
{
    const double packed = PpcPackPairedInline(24.0f, 40.0f);
    const auto lanes = PpcPsToM128Inline(packed);
    const auto doubled = PpcMulPairInline(lanes, _mm_set1_ps(2.0f));
    const double roundTrip = PpcM128ToPsInline(doubled);

    const uint64_t unchanged = PpcLoadPairPsqFloatBitsPackedInline(
        PpcBitCastToU64Inline(roundTrip));
    const uint16_t quantized = PpcQuantizePairPsqU8Scale61PackedInline(roundTrip);

    const __m128i source = _mm_setr_epi8(
        0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15);
    const __m128i reversed = PpcPsqSwapPairBytesInline(source);

    const bool pairedLanesOk =
        PpcGetPs0Inline(roundTrip) == 48.0f &&
        PpcGetPs1Inline(roundTrip) == 80.0f;
    const bool quantizeOk = quantized == 0x060Au;
    const bool byteShuffleOk =
        reversed.b[0] == 7 && reversed.b[1] == 6 &&
        reversed.b[6] == 1 && reversed.b[7] == 0;
    const bool packedBitsOk = unchanged == PpcBitCastToU64Inline(roundTrip);

    // CVTTPS2DQ must truncate toward zero and return INT_MIN for NaN,
    // infinities and out-of-range values without invoking C++ conversion UB.
    __m128 conversionInput{};
    conversionInput.f[0] = 1.75f;
    conversionInput.f[1] = -1.75f;
    conversionInput.f[2] = std::numeric_limits<float>::quiet_NaN();
    conversionInput.f[3] = std::numeric_limits<float>::infinity();
    const __m128i converted = _mm_cvttps_epi32(conversionInput);
    const bool conversionOk =
        MkwScalarReadLe32(&converted.b[0]) == 1u &&
        MkwScalarReadLe32(&converted.b[4]) == 0xFFFFFFFFu &&
        MkwScalarReadLe32(&converted.b[8]) == 0x80000000u &&
        MkwScalarReadLe32(&converted.b[12]) == 0x80000000u;

    __m128 overflowInput{};
    overflowInput.f[0] = 2147483648.0f;
    overflowInput.f[1] = -2147483648.0f;
    const __m128i overflowConverted = _mm_cvttps_epi32(overflowInput);
    const bool overflowOk =
        MkwScalarReadLe32(&overflowConverted.b[0]) == 0x80000000u &&
        MkwScalarReadLe32(&overflowConverted.b[4]) == 0x80000000u;

    return pairedLanesOk && quantizeOk && byteShuffleOk && packedBitsOk &&
           conversionOk && overflowOk ? 1 : 0;
}

