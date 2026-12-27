// Native replacement for NO100F's skinned-vertex blend (guest fn_80144E8C, a hand-written
// paired-single routine called from fn_80145358). Translated, it costs ~20% of the game
// thread wherever several skinned characters are on screen (inside the mansion the frame
// went from 34 to 40-48 ms). The shard patch (wiiu/tools/patch_no100f_shards.sh) calls
// WiiUSkinBlend at the top of the function; when it returns true the translated body is
// skipped. Every result is written to guest memory exactly as the original does.
//
// Guest arguments (entry registers):
//   r3 weights (4 floats / vertex)     r9  bone indices (u32 / vertex, byte k = bone k)
//   r4 source positions                r6  destination positions
//   r5 source normals                  r7  destination normals
//   r8 bone matrices (64 bytes each)   r10 vertex count
//   stack [r1+8] position component size, [r1+12] normal component size,
//         [r1+16] extra bytes after each normal
//   GQR6 position load/store format, GQR7 normal load/store format.
// Bones 1..3 are used while their weight stays > 0 (the routine stops at the first one that
// is not). Normals are skipped when the source position and normal pointers are the same.
//
// Flags: skin_native_off.flag = always run the translated routine; skin_check.flag = compute
// natively into a scratch copy, let the translated routine run, compare and log the largest
// difference ("skin: check ...").

#include "abi_bridge.h"

#include <cstdint>
#include <cstring>
#include <cstddef>
#include <vector>

void WiiUNativeLog(const char* format, ...);
bool WiiUDebugFlag(const char* name);
void* GuestToHostPtr(uint32_t addr, size_t len);

namespace {

inline uint32_t Be32(const uint8_t* p) { uint32_t v; std::memcpy(&v, p, 4); return v; }  // host is big-endian
inline float BeF(const uint8_t* p) { float v; std::memcpy(&v, p, 4); return v; }

inline float Pow2(int e) {
    // 2^e for |e| <= 32 without libm.
    uint32_t bits = static_cast<uint32_t>(127 + e) << 23;
    float f; std::memcpy(&f, &bits, 4); return f;
}

struct Quant {
    uint32_t ldType = 0, stType = 0;
    float ldScale = 1.0f, stScale = 1.0f;
    bool Init(uint32_t gqr) {
        ldType = (gqr >> 16) & 7u;
        stType = gqr & 7u;
        if ((ldType >= 1u && ldType <= 3u) || (stType >= 1u && stType <= 3u)) return false;
        const uint32_t ls = (gqr >> 24) & 0x3Fu, ss = (gqr >> 8) & 0x3Fu;
        ldScale = ls == 0u ? 1.0f : (ls < 32u ? Pow2(-static_cast<int>(ls)) : Pow2(64 - static_cast<int>(ls)));
        stScale = ss == 0u ? 1.0f : (ss < 32u ? Pow2(static_cast<int>(ss)) : Pow2(-(64 - static_cast<int>(ss))));
        return true;
    }
    float Load(const uint8_t* p) const {
        switch (ldType) {
        case 0: return BeF(p);
        case 4: return static_cast<float>(p[0]) * ldScale;
        case 5: return static_cast<float>(static_cast<uint16_t>((p[0] << 8) | p[1])) * ldScale;
        case 6: return static_cast<float>(static_cast<int8_t>(p[0])) * ldScale;
        default: return static_cast<float>(static_cast<int16_t>((p[0] << 8) | p[1])) * ldScale;
        }
    }
    template <typename T> static T Clamp(float v) {
        constexpr float lo = static_cast<float>(sizeof(T) == 1 ? (T(-1) < 0 ? -128 : 0) : (T(-1) < 0 ? -32768 : 0));
        constexpr float hi = static_cast<float>(sizeof(T) == 1 ? (T(-1) < 0 ? 127 : 255) : (T(-1) < 0 ? 32767 : 65535));
        return static_cast<T>(v < lo ? lo : (v > hi ? hi : v));
    }
    void Store(uint8_t* p, float v) const {
        switch (stType) {
        case 0: {
            uint32_t bits; std::memcpy(&bits, &v, 4);
            if ((bits & 0x7FFFFFFFu) < 0x00800000u) bits &= 0x80000000u;  // flush denormals like psq_st
            std::memcpy(p, &bits, 4);
            return;
        }
        case 4: p[0] = Clamp<uint8_t>(v * stScale); return;
        case 5: { const uint16_t q = Clamp<uint16_t>(v * stScale); p[0] = uint8_t(q >> 8); p[1] = uint8_t(q); return; }
        case 6: p[0] = static_cast<uint8_t>(Clamp<int8_t>(v * stScale)); return;
        default: { const uint16_t q = static_cast<uint16_t>(Clamp<int16_t>(v * stScale)); p[0] = uint8_t(q >> 8); p[1] = uint8_t(q); return; }
        }
    }
};

struct Check {
    bool pending = false;
    uint8_t* pos = nullptr; uint8_t* nrm = nullptr;
    uint32_t count = 0, cs = 0, ncs = 0, nstride = 0;
    Quant qp, qn;
    std::vector<uint8_t> expPos, expNrm;
    uint32_t calls = 0, verts = 0, bad = 0;
    float maxDiff = 0.0f;
};
Check g_check;

inline void StoreF(uint8_t* p, float v)
{
    uint32_t bits; std::memcpy(&bits, &v, 4);
    if ((bits & 0x7FFFFFFFu) < 0x00800000u) bits &= 0x80000000u;  // flush denormals like psq_st
    std::memcpy(p, &bits, 4);
}

// The only format NO100F uses (seen in play): float positions and normals, 4-byte components,
// normals packed (no extra bytes). Same arithmetic, in the same order, as the generic loop, but
// without the per-component format switch and with each bone matrix's 12 used floats read once.
// skin_generic.flag forces the generic loop.
template <bool kNormals>
void BlendFloat(uint32_t n, const uint8_t* w, const uint8_t* idx, const uint8_t* mats, const uint8_t* srcP,
                uint8_t* dstP, const uint8_t* srcN, uint8_t* dstN)
{
    for (uint32_t v = 0; v < n; ++v) {
        const uint8_t* wv = w + v * 16u;
        const float weight[4] = {BeF(wv), BeF(wv + 4), BeF(wv + 8), BeF(wv + 12)};
        const uint32_t bones = Be32(idx + v * 4u);
        const uint32_t used = !(weight[1] > 0.0f) ? 1u : (!(weight[2] > 0.0f) ? 2u : (!(weight[3] > 0.0f) ? 3u : 4u));
        const uint8_t* sp = srcP + v * 12u;
        const float x = BeF(sp), y = BeF(sp + 4), z = BeF(sp + 8);
        float nx = 0.0f, ny = 0.0f, nz = 0.0f;
        if (kNormals) { const uint8_t* sn = srcN + v * 12u; nx = BeF(sn); ny = BeF(sn + 4); nz = BeF(sn + 8); }
        float px = 0.0f, py = 0.0f, pz = 0.0f, ox = 0.0f, oy = 0.0f, oz = 0.0f;
        for (uint32_t b = 0; b < used; ++b) {
            const float* mf = reinterpret_cast<const float*>(mats + ((bones >> (8u * b)) & 0xFFu) * 64u);  // host is big-endian
            const float m0 = mf[0], m1 = mf[1], m2 = mf[2], m4 = mf[4], m5 = mf[5], m6 = mf[6];
            const float m8 = mf[8], m9 = mf[9], m10 = mf[10], m12 = mf[12], m13 = mf[13], m14 = mf[14];
            const float tx = ((m12 + m0 * x) + m4 * y) + m8 * z;
            const float ty = ((m13 + m1 * x) + m5 * y) + m9 * z;
            const float tz = ((m14 + m2 * x) + m6 * y) + m10 * z;
            const float wb = weight[b];
            if (b == 0) { px = tx * wb; py = ty * wb; pz = tz * wb; }
            else { px = tx * wb + px; py = ty * wb + py; pz = tz * wb + pz; }
            if (kNormals) {
                const float ux = (m0 * nx + m4 * ny) + m8 * nz;
                const float uy = (m1 * nx + m5 * ny) + m9 * nz;
                const float uz = (m2 * nx + m6 * ny) + m10 * nz;
                if (b == 0) { ox = ux * wb; oy = uy * wb; oz = uz * wb; }
                else { ox = ux * wb + ox; oy = uy * wb + oy; oz = uz * wb + oz; }
            }
        }
        uint8_t* dp = dstP + v * 12u;
        StoreF(dp, px); StoreF(dp + 4, py); StoreF(dp + 8, pz);
        if (kNormals) { uint8_t* dn = dstN + v * 12u; StoreF(dn, ox); StoreF(dn + 4, oy); StoreF(dn + 8, oz); }
    }
}

}  // namespace

extern "C" bool WiiUSkinBlend(uint32_t r1, uint32_t r3, uint32_t r4, uint32_t r5, uint32_t r6, uint32_t r7,
                              uint32_t r8, uint32_t r9, uint32_t r10, uint32_t gqr6, uint32_t gqr7)
{
    static const bool off = WiiUDebugFlag && WiiUDebugFlag("skin_native_off");
    static const bool check = WiiUDebugFlag && WiiUDebugFlag("skin_check");
    static bool announced = false;
    if (off) return false;
    if (!announced) { announced = true; WiiUNativeLog("skin: native blend on%s", check ? " (check mode)" : ""); }

    const int32_t count = static_cast<int32_t>(r10);
    if (count <= 0) return !check;
    const uint8_t* stack = static_cast<const uint8_t*>(GuestToHostPtr(r1 + 8u, 12u));
    if (!stack) return false;
    const uint32_t cs = Be32(stack), ncs = Be32(stack + 4), extra = Be32(stack + 8);
    if (cs == 0u || cs > 4u || ncs > 4u || extra > 64u) return false;
    Quant qp, qn;
    if (!qp.Init(gqr6) || !qn.Init(gqr7)) return false;
    const bool normals = (r4 - cs) != (r5 - ncs);
    if (normals && ncs == 0u) return false;
    const uint32_t n = static_cast<uint32_t>(count);
    const uint32_t nstride = 3u * ncs + extra;

    const uint8_t* w = static_cast<const uint8_t*>(GuestToHostPtr(r3, n * 16u));
    const uint8_t* idx = static_cast<const uint8_t*>(GuestToHostPtr(r9, n * 4u));
    const uint8_t* mats = static_cast<const uint8_t*>(GuestToHostPtr(r8, 256u * 64u));
    const uint8_t* srcP = static_cast<const uint8_t*>(GuestToHostPtr(r4, n * 3u * cs));
    uint8_t* dstP = static_cast<uint8_t*>(GuestToHostPtr(r6, n * 3u * cs));
    const uint8_t* srcN = normals ? static_cast<const uint8_t*>(GuestToHostPtr(r5, n * nstride)) : nullptr;
    uint8_t* dstN = normals ? static_cast<uint8_t*>(GuestToHostPtr(r7, n * nstride)) : nullptr;
    if (!w || !idx || !mats || !srcP || !dstP || (normals && (!srcN || !dstN))) return false;

    static const bool generic = WiiUDebugFlag && WiiUDebugFlag("skin_generic");
    const bool floats = qp.ldType == 0u && qp.stType == 0u && cs == 4u &&
                        (!normals || (qn.ldType == 0u && qn.stType == 0u && ncs == 4u && extra == 0u));
    if (floats && !check && !generic &&
        (reinterpret_cast<uintptr_t>(mats) & 3u) == 0u) {
        if (normals) BlendFloat<true>(n, w, idx, mats, srcP, dstP, srcN, dstN);
        else BlendFloat<false>(n, w, idx, mats, srcP, dstP, nullptr, nullptr);
        return true;
    }
    uint8_t* outP = dstP;
    uint8_t* outN = dstN;
    if (check) {
        g_check.expPos.assign(dstP, dstP + n * 3u * cs);
        if (normals) g_check.expNrm.assign(dstN, dstN + n * nstride);
        outP = g_check.expPos.data();
        outN = normals ? g_check.expNrm.data() : nullptr;
    }

    for (uint32_t v = 0; v < n; ++v) {
        const uint8_t* wv = w + v * 16u;
        const float w0 = BeF(wv), w1 = BeF(wv + 4), w2 = BeF(wv + 8), w3 = BeF(wv + 12);
        const uint32_t bones = Be32(idx + v * 4u);
        const uint32_t used = !(w1 > 0.0f) ? 1u : (!(w2 > 0.0f) ? 2u : (!(w3 > 0.0f) ? 3u : 4u));
        const float weight[4] = {w0, w1, w2, w3};

        const uint8_t* sp = srcP + v * 3u * cs;
        const float x = qp.Load(sp), y = qp.Load(sp + cs), z = qp.Load(sp + 2u * cs);
        float nx = 0.0f, ny = 0.0f, nz = 0.0f;
        if (normals) {
            const uint8_t* sn = srcN + v * nstride;
            nx = qn.Load(sn); ny = qn.Load(sn + ncs); nz = qn.Load(sn + 2u * ncs);
        }

        float px = 0.0f, py = 0.0f, pz = 0.0f, ox = 0.0f, oy = 0.0f, oz = 0.0f;
        for (uint32_t b = 0; b < used; ++b) {
            const uint8_t* m = mats + ((bones >> (8u * b)) & 0xFFu) * 64u;
            float mf[16];
            for (int k = 0; k < 16; ++k) mf[k] = BeF(m + 4 * k);
            const float tx = ((mf[12] + mf[0] * x) + mf[4] * y) + mf[8] * z;
            const float ty = ((mf[13] + mf[1] * x) + mf[5] * y) + mf[9] * z;
            const float tz = ((mf[14] + mf[2] * x) + mf[6] * y) + mf[10] * z;
            const float wb = weight[b];
            if (b == 0) { px = tx * wb; py = ty * wb; pz = tz * wb; }
            else { px = tx * wb + px; py = ty * wb + py; pz = tz * wb + pz; }
            if (normals) {
                const float ux = (mf[0] * nx + mf[4] * ny) + mf[8] * nz;
                const float uy = (mf[1] * nx + mf[5] * ny) + mf[9] * nz;
                const float uz = (mf[2] * nx + mf[6] * ny) + mf[10] * nz;
                if (b == 0) { ox = ux * wb; oy = uy * wb; oz = uz * wb; }
                else { ox = ux * wb + ox; oy = uy * wb + oy; oz = uz * wb + oz; }
            }
        }
        uint8_t* dp = outP + v * 3u * cs;
        qp.Store(dp, px); qp.Store(dp + cs, py); qp.Store(dp + 2u * cs, pz);
        if (normals) {
            uint8_t* dn = outN + v * nstride;
            qn.Store(dn, ox); qn.Store(dn + ncs, oy); qn.Store(dn + 2u * ncs, oz);
        }
    }

    if (!check) return true;
    g_check.pending = true;
    g_check.pos = dstP; g_check.nrm = dstN;
    g_check.count = n; g_check.cs = cs; g_check.ncs = ncs; g_check.nstride = nstride;
    g_check.qp = qp; g_check.qn = qn;
    return false;  // let the translated routine write the reference result
}

// Called at the translated routine's exit (check mode only does anything).
extern "C" void WiiUSkinBlendAfter()
{
    if (!g_check.pending) return;
    g_check.pending = false;
    auto& c = g_check;
    auto cmp = [&](const uint8_t* ref, const uint8_t* mine, const Quant& q) {
        Quant ld = q;
        ld.ldType = q.stType;  // read back what was stored
        ld.ldScale = q.stScale != 0.0f ? 1.0f / q.stScale : 1.0f;
        const float a = ld.Load(ref), b = ld.Load(mine);
        float d = a - b; if (d < 0) d = -d;
        const float mag = (a < 0 ? -a : a) > 1.0f ? (a < 0 ? -a : a) : 1.0f;
        const float rel = d / mag;
        if (rel > c.maxDiff) c.maxDiff = rel;
        if (rel > 1e-3f) ++c.bad;
    };
    for (uint32_t v = 0; v < c.count; ++v) {
        for (uint32_t k = 0; k < 3u; ++k) {
            const uint32_t o = (v * 3u + k) * c.cs;
            cmp(c.pos + o, c.expPos.data() + o, c.qp);
            if (c.nrm) { const uint32_t on = v * c.nstride + k * c.ncs; cmp(c.nrm + on, c.expNrm.data() + on, c.qn); }
        }
    }
    c.verts += c.count;
    if (++c.calls % 500u == 0u) {
        WiiUNativeLog("skin: check calls %u verts %u bad %u maxrel %.6f (pos fmt %u/%u, nrm fmt %u/%u)", c.calls, c.verts, c.bad,
                      static_cast<double>(c.maxDiff), c.qp.ldType, c.qp.stType, c.qn.ldType, c.qn.stType);
        c.maxDiff = 0.0f; c.bad = 0; c.verts = 0;
    }
}

// Face shapes (guest fn_8000EC6C, positions only): out = scale * (w0 * a + w1 * b) for 16-bit shapes. Translated, every
// value went through two integer-to-double conversions in guest memory, 1.4 ms per face. The shard patch calls this at
// loc_8000EFC0; false = the translated loops run. r1+8 weights (s16), r1+16 shape addresses.
uint32_t g_wiiuMorphValues = 0;

extern "C" bool WiiUMorphBlend(uint32_t r1, uint32_t shapes, uint32_t vertices, uint32_t to, double scale)
{
    if (shapes == 0u || shapes > 2u || vertices == 0u || vertices > 65535u || (to & 3u) != 0u) return false;
    const uint32_t n = vertices * 3u;
    const uint8_t* stack = static_cast<const uint8_t*>(GuestToHostPtr(r1 + 8u, 16u));
    float* out = static_cast<float*>(GuestToHostPtr(to, n * 4u));
    if (!stack || !out) return false;
    int32_t w[2] = {0, 0};
    const int16_t* s[2] = {nullptr, nullptr};
    for (uint32_t i = 0; i < shapes; ++i) {
        const uint32_t at = Be32(stack + 8 + 4 * i);
        w[i] = static_cast<int16_t>((stack[2 * i] << 8) | stack[2 * i + 1]);
        if (w[i] < -16384 || w[i] > 16384) return false;  // keeps the sum below 2^31
        s[i] = static_cast<const int16_t*>(GuestToHostPtr(at, n * 2u));
        if (!s[i] || (at & 1u) != 0u) return false;
    }
    const float k = static_cast<float>(scale);
    if (shapes == 1u) for (uint32_t i = 0; i < n; ++i) out[i] = k * static_cast<float>(w[0] * s[0][i]);
    else for (uint32_t i = 0; i < n; ++i) out[i] = k * static_cast<float>(w[0] * s[0][i] + w[1] * s[1][i]);
    g_wiiuMorphValues += n;
    return true;
}

// Positions into the array the GPU reads (guest fn_8015986C: r3 format, r4 to, r5 float positions, r6 count, r7 stride),
// run for every face and every other model whose shape changed. Format: +0 type (0 u8, 1 s8, 2 u16, 3 s16, 4 float),
// +11 bit 1 = interleaved, +12 fraction bits. Returns the bytes written. 
extern "C" void func_8015986C_game(CpuContext* ctx);

template <typename T>
static void PackPositions(uint8_t* to, const float* from, uint32_t count, uint32_t stride, float scale)
{
    for (; count != 0; --count, to += stride, from += 3) {
        T v[3] = {static_cast<T>(static_cast<int32_t>(from[0] * scale)), static_cast<T>(static_cast<int32_t>(from[1] * scale)),
                  static_cast<T>(static_cast<int32_t>(from[2] * scale))};
        std::memcpy(to, v, sizeof(v));
    }
}

extern "C" void func_8015986C(CpuContext* ctx)
{
    const uint32_t to = ctx->gpr[4], from = ctx->gpr[5], count = ctx->gpr[6];
    uint32_t stride = ctx->gpr[7] & 0xFFu;
    const uint8_t* format = static_cast<const uint8_t*>(GuestToHostPtr(ctx->gpr[3] != 0 ? ctx->gpr[3] : 0x8026F9C0u, 16u));
    const uint32_t type = format ? format[0] : 99u;
    const uint32_t size = type < 2u ? 1u : type < 4u ? 2u : 4u;
    const bool interleaved = format && (format[11] & 2u) != 0u;
    if (type == 4u && !interleaved) stride = 12u;  // one block, whatever the stride says
    const bool ok = type <= 4u && format[12] <= 30u && count != 0u && count <= 65535u && ((from | (to & (size - 1u)) | (stride & (size - 1u))) & 3u) == 0u;
    uint8_t* out = ok ? static_cast<uint8_t*>(GuestToHostPtr(to, (count - 1u) * stride + size * 3u)) : nullptr;
    const float* in = ok ? static_cast<const float*>(GuestToHostPtr(from, count * 12u)) : nullptr;
    if (!out || !in) { func_8015986C_game(ctx); return; }
    if (type == 4u && stride == 12u) std::memmove(out, in, count * 12u);
    else if (type == 4u) for (uint32_t i = 0; i < count; ++i) std::memcpy(out + size_t(i) * stride, in + size_t(i) * 3u, 12u);
    else if (size == 1u) PackPositions<uint8_t>(out, in, count, stride, Pow2(format[12]));
    else PackPositions<uint16_t>(out, in, count, stride, Pow2(format[12]));
    ctx->gpr[3] = interleaved ? size * 3u : (count * size * 3u + 31u) & ~31u;
}

// The game's memmove copies byte by byte, and its memset word by word: 334 calls to the first, among them every
// model whose shape changes. The host's own do the same with whole cache lines.
extern "C" void func_80005274_game(CpuContext* ctx);
extern "C" void func_80005274(CpuContext* ctx)
{
    const uint32_t to = ctx->gpr[3], from = ctx->gpr[4], n = ctx->gpr[5];
    if (n == 0u) return;
    void* out = n < 0x04000000u ? GuestToHostPtr(to, n) : nullptr;
    const void* in = out ? GuestToHostPtr(from, n) : nullptr;
    if (!in) { func_80005274_game(ctx); return; }
    std::memmove(out, in, n);
}
extern "C" void func_8000518C_game(CpuContext* ctx);
extern "C" void func_8000518C(CpuContext* ctx)
{
    const uint32_t to = ctx->gpr[3], n = ctx->gpr[5];
    if (n == 0u) return;
    void* out = n < 0x04000000u ? GuestToHostPtr(to, n) : nullptr;
    if (!out) { func_8000518C_game(ctx); return; }
    std::memset(out, static_cast<int>(ctx->gpr[4] & 0xFFu), n);
}
