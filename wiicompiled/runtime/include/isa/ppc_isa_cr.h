#pragma once

#include <cmath>
#include <cstdint>

#if defined(__PPC__) && defined(__WIIU__)
// ~24k sites; as ordinary inline functions GCC kept them as calls, with cr living in memory.
#define MKW_CR_HOT inline __attribute__((always_inline))
#else
#define MKW_CR_HOT inline
#endif

MKW_CR_HOT void SetCRResident(uint32_t& cr, uint32_t xer, int field, int32_t a, int32_t b) noexcept {
    uint32_t value = (a < b ? 0x8u : 0u) | (a > b ? 0x4u : 0u) | (a == b ? 0x2u : 0u) | ((xer >> 31) & 1u);
    const int shift = (7 - field) * 4;
    cr = (cr & ~(0xFu << shift)) | (value << shift);
}
MKW_CR_HOT void SetCRResident(uint32_t& cr, uint32_t xer, int field, uint32_t a, uint32_t b) noexcept {
    uint32_t value = (a < b ? 0x8u : 0u) | (a > b ? 0x4u : 0u) | (a == b ? 0x2u : 0u) | ((xer >> 31) & 1u);
    const int shift = (7 - field) * 4;
    cr = (cr & ~(0xFu << shift)) | (value << shift);
}
MKW_CR_HOT void SetCRFloatResident(uint32_t& cr, int field, double a, double b) noexcept {
#if defined(__PPC__) && defined(__WIIU__)
    // fcmpu produces exactly this LT/GT/EQ/FU nibble.
    uint32_t value;
    __asm__("fcmpu 7,%1,%2\n\tmfcr %0" : "=r"(value) : "d"(a), "d"(b) : "cr7");
    value &= 0xFu;
#else
    uint32_t value = (std::isnan(a) || std::isnan(b)) ? 0x1u :
        ((a < b ? 0x8u : 0u) | (a > b ? 0x4u : 0u) | (a == b ? 0x2u : 0u));
#endif
    const int shift = (7 - field) * 4;
    cr = (cr & ~(0xFu << shift)) | (value << shift);
}


inline bool GetCRBitResident(uint32_t cr, int field, int bit) noexcept {
    const int shift = (7 - field) * 4 + (3 - bit);
    return ((cr >> shift) & 1u) != 0u;
}

inline uint32_t PpcCrSetBitResident(uint32_t cr, uint32_t bitIndex, uint32_t value) noexcept {
    const uint32_t mask = 1u << (31u - (bitIndex & 31u));
    return (value & 1u) != 0 ? (cr | mask) : (cr & ~mask);
}

inline uint32_t PpcCrLogicalResident(
    uint32_t cr, uint32_t op, uint32_t bt, uint32_t ba, uint32_t bb) noexcept {
    const auto readBit = [cr](uint32_t index) noexcept {
        return (cr >> (31u - (index & 31u))) & 1u;
    };
    const uint32_t a = readBit(ba);
    const uint32_t b = readBit(bb);
    uint32_t result = 0;
    switch (op & 7u) {
        case 0: result = ~(a | b) & 1u; break;
        case 1: result = a & (~b & 1u); break;
        case 2: result = a ^ b; break;
        case 3: result = ~(a & b) & 1u; break;
        case 4: result = a & b; break;
        case 5: result = ~(a ^ b) & 1u; break;
        case 6: result = (~a & 1u) | b; break;
        case 7: result = a | b; break;
    }
    return PpcCrSetBitResident(cr, bt, result);
}

inline uint32_t PpcMcrfResident(uint32_t cr, uint32_t dstField, uint32_t srcField) noexcept {
    dstField &= 7u;
    srcField &= 7u;
    const uint32_t dstShift = (7u - dstField) * 4u;
    const uint32_t srcShift = (7u - srcField) * 4u;
    const uint32_t field = (cr >> srcShift) & 0xFu;
    return (cr & ~(0xFu << dstShift)) | (field << dstShift);
}
