// Reader and evaluator for the CSN in-engine cutscene assets on the PS2 and Xbox discs of NO100F.
// Format and evaluation follow FrightWorks-no100f (GPL-3.0), wiicompiled/runtime/include/hle/no100f_csn.h, which
// documents the format. Written for the Wii U: the chunks are streamed, so header and chunks are separate buffers.
//
// Little-endian throughout. Header (0x50 bytes): 'CTSN', asset ID, model count, chunk count, 3 buffer sizes, header
// size, visibility count and words, break count. Then the model table {1, ID, size, offset}, chunk offsets (one more
// than chunks), visibility {anim, atomic, frame0, frame1, bits}, breaks {time, index}, the models (RenderWare clumps)
// and the time chunks {start, end, blocks, index} with blocks {type, ID, size, 0} + payload padded to 16.
#pragma once
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <utility>
#include <vector>

namespace Csn {

constexpr uint32_t kMagic = 0x4E535443u, kSkbMagic = 0x31424B53u, kMphMagic = 0x3148504Du;
constexpr float kFrame = 1.0f / 30.0f;
enum BlockType : uint32_t { kAnimation = 2, kCamera = 3, kMorph = 4, kSound = 5 };

inline uint32_t U32(const uint8_t* p) { return uint32_t(p[0]) | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24; }
inline uint16_t U16(const uint8_t* p) { return uint16_t(p[0] | p[1] << 8); }
inline float S16(const uint8_t* p) { return float(int16_t(U16(p))); }
inline float F32(const uint8_t* p) { const uint32_t u = U32(p); float f; std::memcpy(&f, &u, 4); return f; }

struct Quat { float x = 0, y = 0, z = 0, w = 1; };
struct Vec3 { float x = 0, y = 0, z = 0; };
inline Vec3 V3(const uint8_t* p) { return {F32(p), F32(p + 4), F32(p + 8)}; }
struct Model { uint32_t id, size, offset; };
struct Break { float time; int32_t index; };
struct Visibility { uint16_t anim, atomic, frame0, frame1; const uint8_t* bits; };

// A view of one 'SKB1' keyframe set: keys {u16 time, s16 quaternion[4], s16 translation[3]}, times, and per time step
// and bone the index of the key at or before it.
struct Skb {
    const uint8_t *keys = nullptr, *times = nullptr, *offsets = nullptr;
    uint32_t bones = 0, timeCount = 0, keyCount = 0;
    Vec3 scale;

    bool Parse(const uint8_t* p, size_t size) {
        if (size < 0x1C || U32(p) != kSkbMagic) return false;
        bones = U16(p + 8); timeCount = U16(p + 10); keyCount = U32(p + 12); scale = V3(p + 16);
        if (bones == 0 || timeCount < 2 || keyCount < 2 || keyCount > size / 16) return false;
        keys = p + 0x1C; times = keys + size_t(keyCount) * 16; offsets = times + size_t(timeCount) * 4;
        return 0x1C + size_t(keyCount) * 16 + size_t(timeCount) * 4 + size_t(timeCount - 1) * bones * 2 <= size;
    }
    float Time(uint32_t i) const { return F32(times + 4 * std::min(i, timeCount - 1)); }

    // Every bone's pose at t (seconds from the chunk's start), held at the ends.
    void Eval(float t, std::vector<Quat>& q, std::vector<Vec3>& tr) const {
        q.resize(bones); tr.resize(bones);
        t = std::clamp(t, Time(0), Time(timeCount - 1));
        uint32_t step = 0, hi = timeCount - 1;
        while (hi - step > 1) { const uint32_t mid = (step + hi) / 2; (Time(mid) <= t ? step : hi) = mid; }
        for (uint32_t b = 0; b < bones; ++b) {
            const uint32_t k = std::min<uint32_t>(U16(offsets + 2 * (size_t(step) * bones + b)), keyCount - 2);
            const uint8_t *a = keys + 16 * size_t(k), *c = a + 16;
            const float ta = Time(U16(a)), tc = Time(U16(c));
            const float u = tc > ta ? std::clamp((t - ta) / (tc - ta), 0.0f, 1.0f) : 0.0f, v = 1.0f - u;
            float qa[4], qc[4], dot = 0;
            for (int i = 0; i < 4; ++i) { qa[i] = S16(a + 2 + 2 * i); qc[i] = S16(c + 2 + 2 * i); dot += qa[i] * qc[i]; }
            const float w = dot < 0 ? -u : u;  // the shorter way round
            for (int i = 0; i < 4; ++i) qa[i] = qa[i] * v + qc[i] * w;
            const float n = std::sqrt(qa[0] * qa[0] + qa[1] * qa[1] + qa[2] * qa[2] + qa[3] * qa[3]);
            q[b] = n > 1.0f ? Quat{qa[0] / n, qa[1] / n, qa[2] / n, qa[3] / n} : Quat{};
            tr[b] = {(S16(a + 10) * v + S16(c + 10) * u) * scale.x, (S16(a + 12) * v + S16(c + 12) * u) * scale.y,
                     (S16(a + 14) * v + S16(c + 14) * u) * scale.z};
        }
    }
};

struct AnimationBlock { uint32_t index, modelId, rootIndex; Vec3 translate; Skb skb; };

struct CameraBlock {
    bool valid = false;
    Vec3 translate;
    std::vector<std::pair<float, float>> fov;  // time from the cutscene start, degrees
    Skb skb;
    float Fov(float t) const {
        if (fov.empty()) return 0;
        if (t <= fov.front().first) return fov.front().second;
        for (size_t i = 1; i < fov.size(); ++i) {
            if (t >= fov[i].first) continue;
            const auto &a = fov[i - 1], &b = fov[i];
            return b.first > a.first ? a.second + (b.second - a.second) * (t - a.first) / (b.first - a.first) : a.second;
        }
        return fov.back().second;
    }
};

// Faces and mouths: {u32 n, {f32 time, u32 0}[n]} padded to 16, 'MPH1' header, n sets of s16 vertex positions.
struct MorphBlock {
    uint32_t anim = 0, count = 0, vertices = 0;
    float scale = 0;
    const uint8_t *times = nullptr, *targets = nullptr;
    size_t stride = 0;  // bytes

    bool Parse(uint32_t animation, const uint8_t* p, size_t size) {
        if (size < 4) return false;
        anim = animation; count = U32(p);
        if (count == 0 || count > 65535) return false;
        const size_t head = ((size_t(count) * 2 + 4) & ~size_t(3)) * 4;
        if (head + 0x20 > size || U32(p + head) != kMphMagic) return false;
        const uint8_t* m = p + head;
        vertices = U16(m + 6); scale = F32(m + 12);
        stride = ((size_t(vertices) * 3 + 7) & ~size_t(7)) * ((U32(m + 8) & 1u) ? 4u : 2u);  // bit 0: normals follow
        times = p + 4; targets = m + 0x20;
        return vertices != 0 && head + 0x20 + count * stride <= size;
    }
    const uint8_t* Target(uint32_t i) const { return targets + i * stride; }
    // The two sets to blend at t (from the cutscene start) and the second one's weight in 1/16384ths.
    void Blend(float t, uint32_t& a, uint32_t& b, int32_t& weight) const {
        a = b = 0; weight = 0;
        if (count < 2) return;
        for (b = 1; b < count - 1 && F32(times + 8 * b) < t; ++b) {}
        a = b - 1;
        const float t0 = F32(times + 8 * a), t1 = F32(times + 8 * b);
        weight = int32_t(std::clamp(t1 > t0 ? 16384.0f * (t - t0) / (t1 - t0) : 16384.0f, 0.0f, 16384.0f));
    }
};

// One time chunk, about a second. Views into the bytes it was parsed from.
struct Chunk {
    float start = 0, end = 0;
    uint32_t sound = 0;
    std::vector<AnimationBlock> anims;
    std::vector<MorphBlock> morphs;
    CameraBlock camera;

    bool Parse(const uint8_t* p, size_t size) {
        *this = {};
        if (size < 16) return false;
        start = F32(p); end = F32(p + 4);
        const uint32_t blocks = U32(p + 8);
        uint32_t animation = 0;
        size_t o = 16;
        for (uint32_t i = 0; i < blocks; ++i) {
            if (o + 16 > size) return false;
            const uint32_t type = U32(p + o), id = U32(p + o + 4), bytes = U32(p + o + 8);
            o += 16;
            if (bytes > size - o) return false;
            const uint8_t* d = p + o;
            o += (size_t(bytes) + 15) & ~size_t(15);
            if (type == kAnimation) {
                AnimationBlock a{};
                a.index = animation++;
                if (bytes < 16 || !a.skb.Parse(d + 16, bytes - 16)) continue;
                a.modelId = id; a.rootIndex = U32(d); a.translate = V3(d + 4);
                anims.push_back(a);
            } else if (type == kMorph) {
                MorphBlock m;
                if (m.Parse(id, d, bytes)) morphs.push_back(m);
            } else if (type == kSound) {
                if (sound == 0) sound = id;
            } else if (type == kCamera && !camera.valid && bytes >= 20) {
                CameraBlock c;
                size_t at = 16;
                if (U32(d + 16) != kSkbMagic) {
                    const uint32_t n = U32(d + 16);
                    if (n > bytes / 8 || 20 + size_t(n) * 8 > bytes) continue;
                    for (uint32_t k = 0; k < n; ++k) c.fov.emplace_back(F32(d + 20 + 8 * k), F32(d + 24 + 8 * k));
                    at = 20 + size_t(n) * 8;
                }
                c.translate = V3(d + 4);
                c.valid = c.skb.Parse(d + at, bytes - at);
                if (c.valid) camera = c;
            }
        }
        return true;
    }
};

struct Cutscene {
    uint32_t id = 0;
    std::vector<Model> models;
    std::vector<uint32_t> chunkOffsets;  // one more than there are chunks
    std::vector<Visibility> visibility;
    std::vector<Break> breaks;

    size_t ChunkCount() const { return chunkOffsets.empty() ? 0 : chunkOffsets.size() - 1; }

    bool ParseHeader(const uint8_t* p, size_t size) {
        if (size < 0x50 || U32(p) != kMagic) return false;
        id = U32(p + 4);
        const uint32_t modelCount = U32(p + 8), chunks = U32(p + 12), header = U32(p + 28);
        const uint32_t visCount = U32(p + 32), visWords = U32(p + 36), breakCount = U32(p + 40);
        if (header > size || modelCount > 4096 || chunks == 0 || chunks > 65536 || visWords > size / 4 || breakCount > size / 8) return false;
        size_t o = 0x50;
        if (o + size_t(modelCount) * 16 + (size_t(chunks) + 1) * 4 + size_t(visWords) * 4 + size_t(breakCount) * 8 > header) return false;
        for (uint32_t i = 0; i < modelCount; ++i, o += 16) models.push_back({U32(p + o + 4), U32(p + o + 8), U32(p + o + 12)});
        for (uint32_t i = 0; i <= chunks; ++i, o += 4) {
            chunkOffsets.push_back(U32(p + o));
            if (i != 0 && chunkOffsets[i] < chunkOffsets[i - 1]) return false;
        }
        const size_t visEnd = o + size_t(visWords) * 4;
        for (uint32_t i = 0; i < visCount; ++i) {
            if (o + 8 > visEnd) return false;
            const Visibility v{U16(p + o), U16(p + o + 2), U16(p + o + 4), U16(p + o + 6), p + o + 8};
            if (v.frame1 < v.frame0) return false;
            o += 8 + (size_t((v.frame1 - v.frame0) >> 5) + 1) * 4;
            if (o > visEnd) return false;
            visibility.push_back(v);
        }
        o = visEnd;
        for (uint32_t i = 0; i < breakCount; ++i, o += 8) breaks.push_back({F32(p + o), int32_t(U32(p + o + 4))});
        return true;
    }
    // Atomics without an entry always show.
    bool Visible(uint32_t anim, uint32_t atomic, float t) const {
        const int frame = int(std::floor(t * 30.0f));
        for (const auto& v : visibility) {
            if (v.anim != anim || v.atomic != atomic) continue;
            if (frame < v.frame0 || frame > v.frame1) return false;
            const uint32_t f = uint32_t(frame - v.frame0);
            return (U32(v.bits + 4 * (f >> 5)) >> (f & 31u)) & 1u;
        }
        return true;
    }
    // The time to sample a track at (-1 = camera): held during the last frame before a cut, so nothing blends across.
    float TrackTime(float t, int32_t index) const {
        for (const auto& b : breaks) if (b.index == index && t >= b.time - kFrame && t < b.time) return b.time - kFrame;
        return t;
    }
};

// Rotation rows (right, up, at) of a unit quaternion, RenderWare style.
inline void QuatToRows(const Quat& q, float m[3][3]) {
    const float xx = q.x * q.x, yy = q.y * q.y, zz = q.z * q.z, xy = q.x * q.y, xz = q.x * q.z, yz = q.y * q.z;
    const float wx = q.w * q.x, wy = q.w * q.y, wz = q.w * q.z;
    m[0][0] = 1 - 2 * (yy + zz); m[0][1] = 2 * (xy + wz);     m[0][2] = 2 * (xz - wy);
    m[1][0] = 2 * (xy - wz);     m[1][1] = 1 - 2 * (xx + zz); m[1][2] = 2 * (yz + wx);
    m[2][0] = 2 * (xz + wy);     m[2][1] = 2 * (yz - wx);     m[2][2] = 1 - 2 * (xx + yy);
}

}  // namespace Csn
