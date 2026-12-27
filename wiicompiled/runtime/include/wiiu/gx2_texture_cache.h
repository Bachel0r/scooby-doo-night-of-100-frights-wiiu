#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <vector>
#include <cstdio>
#include <unordered_set>
#include <utility>
#include "gx_guest_write.h"

extern "C" volatile uint32_t g_wiiuDrawLogWindow __attribute__((weak));  // gx_copy_wiiu.cpp
extern void WiiUNativeLog(const char* format, ...) __attribute__((weak));
bool WiiUDebugFlag(const char* name) __attribute__((weak));  // wiiu/runtime/native_deferred_services.cpp

namespace WiiU::GX2 {

struct NativeTextureImage {
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t wrapS = 0;
    uint32_t wrapT = 0;
    uint32_t minFilter = 0;
    uint32_t magFilter = 0;
    uint32_t maxAniso = 0;
    uint32_t generation = 0;
    bool valid = false;
    // Source of a colour-indexed image, kept so a later TLUT load can re-decode it
    // (GX looks the palette up at draw time; the game may load it after the texture).
    const uint8_t* ciSource = nullptr;
    size_t ciSourceSize = 0;
    uint32_t format = 0, tlut = 0, maxMipLevel = 0;
    bool mipmap = false;
    // Nonzero: this texmap samples the GPU-side result of the GXCopyTex made to that guest
    // address (masked), not decoded guest RAM. The renderer owns that texture.
    uint32_t efbCopyAddr = 0;
    // Identity of the image (guest location, layout, sampled content, palette). The renderer
    // uploads each key once; when the key is already uploaded rgba stays empty.
    uint64_t cacheKey = 0;
    // Colour-indexed images: key of the indices alone. The palette is looked up at draw time
    // (as GX does), see ResolveNativeCITexture.
    uint64_t sourceKey = 0;
    // The picture's own identity, wherever it is in memory: finds its high-resolution version (hd.bin).
    // Set with rgba.
    uint64_t contentKey = 0;
    std::vector<uint8_t> rgba;
    std::vector<std::vector<uint8_t>> mipRgba;
};

inline std::array<NativeTextureImage, 8> g_nativeTextureImages{};
// Keys the renderer currently holds a GPU texture for (it adds and removes them).
inline std::unordered_set<uint64_t> g_nativeUploadedTextureKeys{};
inline uint64_t HashBytes(uint64_t hash, const uint8_t* data, size_t size) {
    for (size_t i = 0; i < size; ++i) { hash ^= data[i]; hash *= 0x100000001B3ull; }
    return hash;
}
inline uint64_t HashWord(uint64_t hash, uint64_t value) {
    for (int i = 0; i < 8; ++i) { hash ^= (value >> (i * 8)) & 0xFFu; hash *= 0x100000001B3ull; }
    return hash;
}
inline uint64_t NativeTextureSourceHash(const uint8_t* source, size_t size, uint32_t format, uint32_t width,
                                       uint32_t height, uint32_t levels) {
    uint64_t hash = 0xCBF29CE484222325ull;
    hash = HashWord(hash, reinterpret_cast<uintptr_t>(source));
    hash = HashWord(hash, size);
    hash = HashWord(hash, (uint64_t(format) << 48) | (uint64_t(levels) << 40) | (uint64_t(width) << 20) | height);
    if (size <= 16384u) {
        hash = HashBytes(hash, source, size);
    } else {
        // Large images: both ends plus 1024 evenly spread 8-byte samples.
        hash = HashBytes(hash, source, 256);
        hash = HashBytes(hash, source + size - 256, 256);
        const size_t step = (size - 8) / 1024u;
        for (size_t at = 0; at + 8 <= size; at += step) hash = HashBytes(hash, source + at, 8);
    }
    return hash;
}
// The source hash above, remembered per (address, size, layout) while the guest-write generation of
// the image's MEM1 range is unchanged (DC flushes, DMA, DVD and ARAM bump it, as GX requires before
// the GPU reads CPU-written texels). Every entry is re-hashed after ~128 frames as a safety net.
// Statistics: hits, hashes, stale (a re-hash that found different bytes under the same generation).
inline uint32_t g_nativeTexMemoStats[3] = {};
inline uint32_t g_nativeTexMemoClock = 0;  // bumped once per frame by the renderer's frame end
struct NativeTexMemo { const uint8_t* source; size_t size; uint64_t layout, generation, hash; uint32_t checked; };
inline std::array<NativeTexMemo, 1024> g_nativeTexMemo{};
inline uint64_t NativeTextureSourceHashMemo(const uint8_t* source, size_t size, uint32_t format, uint32_t width,
                                           uint32_t height, uint32_t levels) {
    static const bool off = ::WiiUDebugFlag && ::WiiUDebugFlag("no_tex_memo");
    static const uintptr_t mem1 = [] {
        try {
            const auto b = reinterpret_cast<uintptr_t>(Memory::GetPointer(0x80000000u, 1));
            const auto m = reinterpret_cast<uintptr_t>(Memory::GetPointer(0x80000000u + 0x00F00000u, 1));
            return m == b + 0x00F00000u ? b : uintptr_t(0);
        } catch (...) { return uintptr_t(0); }
    }();
    const uintptr_t q = reinterpret_cast<uintptr_t>(source);
    if (off || mem1 == 0 || q < mem1 || q + size > mem1 + Memory::kMem1Size || size == 0)
        return NativeTextureSourceHash(source, size, format, width, height, levels);
    const uint64_t layout = (uint64_t(format) << 48) | (uint64_t(levels) << 40) | (uint64_t(width) << 20) | height;
    const uint64_t generation = GxGuestWrite::GenerationForRange(static_cast<uint32_t>(q - mem1), static_cast<uint32_t>(size));
    NativeTexMemo& m = g_nativeTexMemo[((q >> 5) ^ (q >> 15) ^ size) & (g_nativeTexMemo.size() - 1u)];
    const bool same = m.source == source && m.size == size && m.layout == layout;
    if (same && generation != GxGuestWrite::kUntracked && m.generation == generation &&
        g_nativeTexMemoClock - m.checked < 128u) {
        ++g_nativeTexMemoStats[0];
        return m.hash;
    }
    const uint64_t hash = NativeTextureSourceHash(source, size, format, width, height, levels);
    ++g_nativeTexMemoStats[1];
    if (same && m.generation == generation && generation != GxGuestWrite::kUntracked && m.hash != hash)
        ++g_nativeTexMemoStats[2];
    m = NativeTexMemo{source, size, layout, generation, hash, g_nativeTexMemoClock};
    return hash;
}
inline uint64_t NativeTextureKey(const uint8_t* source, size_t size, uint32_t format, uint32_t width,
                                 uint32_t height, uint32_t levels, const std::vector<uint8_t>* palette) {
    uint64_t hash = NativeTextureSourceHashMemo(source, size, format, width, height, levels);
    if (palette) hash = HashBytes(hash, palette->data(), palette->size());
    return hash == 0 ? 1 : hash;
}
// Guest destinations of GXCopyTex seen so far (masked to 28 bits; 0 = unused).
inline std::array<uint32_t, 8> g_nativeEfbCopyAddrs{};
inline uint32_t g_nativeEfbCopyNext = 0;
inline uint32_t MaskEfbCopyAddr(uint32_t addr) { return addr & 0x0FFFFFFFu; }
inline int FindNativeEfbCopy(uint32_t addr) {
    addr = MaskEfbCopyAddr(addr);
    for (size_t i = 0; i < g_nativeEfbCopyAddrs.size(); ++i)
        if (g_nativeEfbCopyAddrs[i] == addr) return static_cast<int>(i);
    return -1;
}
inline int RegisterNativeEfbCopy(uint32_t addr) {
    const int found = FindNativeEfbCopy(addr);
    if (found >= 0) return found;
    const uint32_t index = g_nativeEfbCopyNext++ % g_nativeEfbCopyAddrs.size();
    g_nativeEfbCopyAddrs[index] = MaskEfbCopyAddr(addr);
    return static_cast<int>(index);
}
// Diagnostics (read by the Wii U GXCopyDisp log).
struct NativeTextureStats { uint32_t stored=0, rejected=0, invalidates=0, drawsTextured=0, drawsUntextured=0, cacheHits=0; };
inline NativeTextureStats g_nativeTextureStats{};
inline std::array<std::vector<uint8_t>, 20> g_nativeTlutRGBA{};
inline std::array<uint64_t, 20> g_nativeTlutHash{};
inline std::array<uint32_t, 20> g_nativeTlutFormat{};

struct NativeTexCoordState {
    uint16_t scaleS = 1;
    uint16_t scaleT = 1;
    bool scaleEnabled = false;
    bool biasS = false;
    bool biasT = false;
};
inline std::array<NativeTexCoordState, 8> g_nativeTexCoordState{};

inline void SetNativeTexCoordScale(uint32_t coord, bool enabled, uint16_t s, uint16_t t) {
    if (coord >= g_nativeTexCoordState.size()) return;
    auto& state = g_nativeTexCoordState[coord];
    state.scaleEnabled = enabled;
    state.scaleS = s; state.scaleT = t;
}
inline void SetNativeTexCoordBias(uint32_t coord, bool s, bool t) {
    if (coord >= g_nativeTexCoordState.size()) return;
    g_nativeTexCoordState[coord].biasS = s;
    g_nativeTexCoordState[coord].biasT = t;
}
inline void ClearNativeGXTexture(uint32_t map);

inline void InvalidateNativeGXTextures() {
    ++g_nativeTextureStats.invalidates;
    for (uint32_t i=0; i<g_nativeTextureImages.size(); ++i) ClearNativeGXTexture(i);
}


inline uint32_t GXTextureDataSize(uint32_t width, uint32_t height, uint32_t format,
                                  bool mipmap, uint32_t maxMipLevel) {
    if (width == 0 || height == 0 || width > 4096 || height > 4096 || maxMipLevel > 12) return 0;
    uint32_t bw=0,bh=0,bytes=0;
    switch(format) {
    case 0: case 8: bw=8; bh=8; bytes=32; break;
    case 1: case 2: case 9: bw=8; bh=4; bytes=32; break;
    case 3: case 4: case 5: case 10: bw=4; bh=4; bytes=32; break;
    case 6: bw=4; bh=4; bytes=64; break;
    case 14: bw=8; bh=8; bytes=32; break;
    default: return 0;
    }
    uint64_t total=0;
    const uint32_t levels=mipmap ? maxMipLevel+1u : 1u;
    for(uint32_t level=0;level<levels;++level) {
        const uint32_t w=std::max(1u,width>>level), h=std::max(1u,height>>level);
        const uint64_t bx=(static_cast<uint64_t>(w)+bw-1u)/bw;
        const uint64_t by=(static_cast<uint64_t>(h)+bh-1u)/bh;
        total+=bx*by*bytes;
        if(total>0xFFFFFFFFu) return 0;
    }
    return static_cast<uint32_t>(total);
}

// Must match key() in the PC tool that writes hd.bin (liste.py).
inline uint64_t NativeTextureContentKey(const uint8_t* source, uint32_t size, uint32_t width, uint32_t height, uint32_t format) {
    uint32_t a = 0x811C9DC5u, c = 0x9747B28Cu;
    const auto mix = [&](uint32_t v) {
        a = (a ^ v) * 0x01000193u; a ^= a >> 15;
        c += v; c = ((c << 13) | (c >> 19)) * 0x85EBCA77u + 0xE6546B64u;
    };
    for (uint32_t i = 0; i + 4u <= size; i += 4u)
        mix((uint32_t(source[i]) << 24) | (uint32_t(source[i + 1]) << 16) | (uint32_t(source[i + 2]) << 8) | source[i + 3]);
    mix((width << 16) | height);
    mix(format);
    return (uint64_t(a) << 32) | c;
}
inline uint16_t ReadBE16(const uint8_t* p) {
    return static_cast<uint16_t>((static_cast<uint16_t>(p[0]) << 8) | p[1]);
}

inline void PutRGBA(std::vector<uint8_t>& out, uint32_t width, uint32_t height,
                    uint32_t x, uint32_t y, uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
    if (x >= width || y >= height) return;
    const size_t at = (static_cast<size_t>(y) * width + x) * 4u;
    out[at + 0] = r; out[at + 1] = g; out[at + 2] = b; out[at + 3] = a;
}

inline uint8_t Expand4(uint32_t v) { return static_cast<uint8_t>((v & 0xFu) * 17u); }
inline uint8_t Expand5(uint32_t v) { return static_cast<uint8_t>((v & 0x1Fu) * 255u / 31u); }
inline uint8_t Expand6(uint32_t v) { return static_cast<uint8_t>((v & 0x3Fu) * 255u / 63u); }

inline void DecodeRGB565(uint16_t c, uint8_t& r, uint8_t& g, uint8_t& b) {
    r = Expand5((c >> 11) & 31u);
    g = Expand6((c >> 5) & 63u);
    b = Expand5(c & 31u);
}
inline bool StoreNativeGXTexture(uint32_t map, uint32_t width, uint32_t height,
                                 uint32_t format, uint32_t wrapS, uint32_t wrapT,
                                 uint32_t minFilter, uint32_t magFilter,
                                 bool mipmap, uint32_t maxMipLevel, uint32_t maxAniso,
                                 const uint8_t* source, size_t sourceSize, uint32_t tlut);
inline void RedecodeNativeCITextures(uint32_t tlut);
inline bool StoreNativeGXTlut(uint32_t slot, uint32_t format, uint32_t entries,
                              const uint8_t* source, size_t sourceSize) {
    if (slot >= g_nativeTlutRGBA.size() || !source || !entries || entries > 16384 ||
        sourceSize < static_cast<size_t>(entries)*2u || format > 2u) return false;
    std::vector<uint8_t> rgba;
    try { rgba.resize(static_cast<size_t>(entries)*4u); } catch (...) { return false; }
    for(uint32_t i=0;i<entries;++i) {
        const uint16_t v=ReadBE16(source+i*2u);
        uint8_t r=0,g=0,b=0,a=255;
        // IA8 entry: first byte alpha, second intensity (same layout as an IA8 texel).
        if(format==0) { a=static_cast<uint8_t>(v>>8); r=g=b=static_cast<uint8_t>(v); }
        else if(format==1) DecodeRGB565(v,r,g,b);
        else if(v&0x8000u) { r=Expand5((v>>10)&31u); g=Expand5((v>>5)&31u); b=Expand5(v&31u); }
        else { a=static_cast<uint8_t>(((v>>12)&7u)*255u/7u); r=Expand4((v>>8)&15u); g=Expand4((v>>4)&15u); b=Expand4(v&15u); }
        const size_t at=static_cast<size_t>(i)*4u;
        rgba[at]=r; rgba[at+1]=g; rgba[at+2]=b; rgba[at+3]=a;
    }
    g_nativeTlutFormat[slot]=format;
    if (g_nativeTlutRGBA[slot]==rgba) return true;
    g_nativeTlutHash[slot]=HashBytes(0xCBF29CE484222325ull, rgba.data(), rgba.size());
    if (&::g_wiiuDrawLogWindow && ::g_wiiuDrawLogWindow == 2 && ::WiiUNativeLog) {
        static uint32_t n = 0;
        if (++n <= 60)
            ::WiiUNativeLog("ci: load tlut=%u fmt=%u entries=%u src=%p hash=%08X", slot, format, entries,
                            source, static_cast<unsigned>(g_nativeTlutHash[slot]));
    }
    g_nativeTlutRGBA[slot]=std::move(rgba);
    static const bool redecode = ::WiiUDebugFlag && ::WiiUDebugFlag("ci_redecode");
    if (redecode) RedecodeNativeCITextures(slot);
    return true;
}


inline bool DecodeGXTextureToRGBA8(const uint8_t* source, size_t sourceSize,
                                   uint32_t width, uint32_t height, uint32_t format,
                                   std::vector<uint8_t>& output,
                                   const std::vector<uint8_t>* palette = nullptr) {
    if (!source || width == 0 || height == 0 || width > 4096 || height > 4096) return false;
    if (format>=8 && format<=10 && (!palette || palette->empty() || palette->size()%4u)) return false;

    uint32_t blockW = 0, blockH = 0, blockBytes = 0;
    switch (format) {
    case 0: blockW=8; blockH=8; blockBytes=32; break; // I4
    case 1: blockW=8; blockH=4; blockBytes=32; break; // I8
    case 2: blockW=8; blockH=4; blockBytes=32; break; // IA4
    case 3: blockW=4; blockH=4; blockBytes=32; break; // IA8
    case 4: blockW=4; blockH=4; blockBytes=32; break; // RGB565
    case 5: blockW=4; blockH=4; blockBytes=32; break; // RGB5A3
    case 6: blockW=4; blockH=4; blockBytes=64; break; // RGBA8
    case 8: blockW=8; blockH=8; blockBytes=32; break; // C4
    case 9: blockW=8; blockH=4; blockBytes=32; break; // C8
    case 10: blockW=4; blockH=4; blockBytes=32; break; // C14X2
    case 14: blockW=8; blockH=8; blockBytes=32; break; // CMPR
    default: return false; // CI formats need guest TLUT state; never decode their indices as grayscale.
    }

    const size_t blocksX = (static_cast<size_t>(width) + blockW - 1u) / blockW;
    const size_t blocksY = (static_cast<size_t>(height) + blockH - 1u) / blockH;
    const size_t required = blocksX * blocksY * blockBytes;
    const size_t pixelBytes = static_cast<size_t>(width) * height * 4u;
    if (required > sourceSize || pixelBytes / 4u != static_cast<size_t>(width) * height) return false;

    try { output.assign(pixelBytes, 0); } catch (...) { return false; }

    for (size_t by = 0; by < blocksY; ++by) {
        for (size_t bx = 0; bx < blocksX; ++bx) {
            const uint8_t* block = source + (by * blocksX + bx) * blockBytes;
            for (uint32_t y = 0; y < blockH; ++y) {
                for (uint32_t x = 0; x < blockW; ++x) {
                    const uint32_t px = static_cast<uint32_t>(bx * blockW + x);
                    const uint32_t py = static_cast<uint32_t>(by * blockH + y);
                    if (px >= width || py >= height || format == 14) continue;
                    uint8_t r=0, g=0, b=0, a=255;
                    const size_t i = static_cast<size_t>(y) * blockW + x;
                    if(format>=8 && format<=10) {
                        uint32_t index=0;
                        if(format==8) { const uint8_t v=block[i/2u]; index=(i&1u)?(v&15u):(v>>4); }
                        else if(format==9) index=block[i];
                        else index=ReadBE16(block+i*2u)&0x3FFFu;
                        const size_t pi=static_cast<size_t>(index)*4u;
                        if(pi+3u>=palette->size()) continue;
                        PutRGBA(output,width,height,px,py,(*palette)[pi],(*palette)[pi+1],(*palette)[pi+2],(*palette)[pi+3]);
                        continue;
                    }
                    switch (format) {
                    case 0: {
                        const uint8_t packed = block[i / 2u];
                        const uint8_t intensity = Expand4((i & 1u) ? packed : packed >> 4);
                        r=g=b=a=intensity;  // GX intensity formats replicate I into alpha
                        break;
                    }
                    case 1: r=g=b=a=block[i]; break;
                    case 2: {
                        const uint8_t v=block[i];
                        a=Expand4(v >> 4); r=g=b=Expand4(v);
                        break;
                    }
                    case 3: {
                        a=block[i*2u]; r=g=b=block[i*2u+1u];
                        break;
                    }
                    case 4: DecodeRGB565(ReadBE16(block+i*2u),r,g,b); break;
                    case 5: {
                        const uint16_t v=ReadBE16(block+i*2u);
                        if (v & 0x8000u) {
                            r=Expand5((v>>10)&31u); g=Expand5((v>>5)&31u); b=Expand5(v&31u);
                        } else {
                            a=static_cast<uint8_t>(((v>>12)&7u)*255u/7u);
                            r=Expand4((v>>8)&15u); g=Expand4((v>>4)&15u); b=Expand4(v&15u);
                        }
                        break;
                    }
                    case 6: {
                        a=block[i*2u]; r=block[i*2u+1u];
                        g=block[32u+i*2u]; b=block[32u+i*2u+1u];
                        break;
                    }
                    }
                    PutRGBA(output,width,height,px,py,r,g,b,a);
                }
            }
            if (format == 14) {
                for (uint32_t sub=0; sub<4; ++sub) {
                    const uint32_t ox=(sub&1u)*4u, oy=(sub>>1u)*4u;
                    const uint8_t* d=block+sub*8u;
                    uint8_t c0r,c0g,c0b,c1r,c1g,c1b;
                    DecodeRGB565(ReadBE16(d),c0r,c0g,c0b);
                    DecodeRGB565(ReadBE16(d+2),c1r,c1g,c1b);
                    uint8_t colors[4][4]={{c0r,c0g,c0b,255},{c1r,c1g,c1b,255},{0,0,0,255},{0,0,0,255}};
                    const uint16_t c0=ReadBE16(d), c1=ReadBE16(d+2);
                    if(c0>c1) {
                        for(uint32_t k=0;k<3;++k) {
                            colors[2][k]=static_cast<uint8_t>((3u*colors[1][k]+5u*colors[0][k])/8u);
                            colors[3][k]=static_cast<uint8_t>((3u*colors[0][k]+5u*colors[1][k])/8u);
                        }
                    } else {
                        for(uint32_t k=0;k<3;++k) {
                            colors[2][k]=static_cast<uint8_t>((colors[0][k]+colors[1][k])/2u);
                            colors[3][k]=colors[2][k];
                        }
                        colors[3][3]=0;
                    }
                    const uint32_t bits=(static_cast<uint32_t>(d[4])<<24)|(static_cast<uint32_t>(d[5])<<16)|
                                        (static_cast<uint32_t>(d[6])<<8)|d[7];
                    for(uint32_t y=0;y<4;++y) for(uint32_t x=0;x<4;++x) {
                        const uint32_t ci=(bits>>(30u-2u*(y*4u+x)))&3u;
                        const uint8_t* c=colors[ci];
                        PutRGBA(output,width,height,static_cast<uint32_t>(bx*blockW)+ox+x,
                                static_cast<uint32_t>(by*blockH)+oy+y,c[0],c[1],c[2],c[3]);
                    }
                }
            }
        }
    }
    return true;
}

inline bool IsNativeGXTextureFormatSupported(uint32_t format) {
    switch (format) {
    case 0: case 1: case 2: case 3: case 4: case 5: case 6:
    case 8: case 9: case 10: case 14:
        return true;
    default: return false;
    }
}

inline bool StoreNativeGXTexture(uint32_t map, uint32_t width, uint32_t height,
                                 uint32_t format, uint32_t wrapS, uint32_t wrapT,
                                 uint32_t minFilter, uint32_t magFilter,
                                 bool mipmap, uint32_t maxMipLevel, uint32_t maxAniso,
                                 const uint8_t* source, size_t sourceSize, uint32_t tlut) {
    if (map >= g_nativeTextureImages.size() || !IsNativeGXTextureFormatSupported(format) ||
        !source || maxMipLevel > 12u) return false;
    const std::vector<uint8_t>* palette=(format>=8 && format<=10 && tlut<g_nativeTlutRGBA.size())?&g_nativeTlutRGBA[tlut]:nullptr;
    const uint32_t levelCount = mipmap ? maxMipLevel + 1u : 1u;
    const uint64_t key = NativeTextureKey(source, sourceSize, format, width, height, levelCount, palette);
    const bool ci = format>=8 && format<=10;
    auto& image=g_nativeTextureImages[map];
    if (ci) {
        // Defer the palette: just record the indices; the renderer resolves at draw time.
        const uint64_t sourceKey = NativeTextureKey(source, sourceSize, format, width, height, levelCount, nullptr);
        if (!(image.valid && image.ciSource == source && image.sourceKey == sourceKey && image.tlut == tlut &&
              image.wrapS == wrapS && image.wrapT == wrapT && image.minFilter == minFilter &&
              image.magFilter == magFilter && image.efbCopyAddr == 0)) {
            image.width=width; image.height=height; image.wrapS=wrapS; image.wrapT=wrapT;
            image.minFilter=minFilter; image.magFilter=magFilter; image.maxAniso=maxAniso;
            image.rgba.clear(); image.mipRgba.clear();
            image.valid=true; ++image.generation; image.efbCopyAddr=0; image.cacheKey=0;
            image.sourceKey=sourceKey;
        }
        image.ciSource = source; image.ciSourceSize = sourceSize;
        image.format = format; image.tlut = tlut; image.mipmap = mipmap; image.maxMipLevel = maxMipLevel;
        ++g_nativeTextureStats.cacheHits;
        return true;
    }
    if (g_nativeUploadedTextureKeys.count(key) != 0) {
        // Already on the GPU: no decode. Only the sampler state may differ.
        if (!(image.valid && image.cacheKey == key && image.efbCopyAddr == 0 && image.wrapS == wrapS &&
              image.wrapT == wrapT && image.minFilter == minFilter && image.magFilter == magFilter)) {
            image.width=width; image.height=height; image.wrapS=wrapS; image.wrapT=wrapT;
            image.minFilter=minFilter; image.magFilter=magFilter; image.maxAniso=maxAniso;
            image.rgba.clear(); image.mipRgba.clear();
            image.valid=true; ++image.generation; image.efbCopyAddr=0; image.cacheKey=key;
        }
        image.ciSource = ci ? source : nullptr; image.ciSourceSize = ci ? sourceSize : 0;
        image.format = format; image.tlut = tlut; image.mipmap = mipmap; image.maxMipLevel = maxMipLevel;
        ++g_nativeTextureStats.cacheHits;
        return true;
    }
    std::vector<std::vector<uint8_t>> decoded;
    try { decoded.resize(levelCount); } catch (...) { return false; }
    size_t offset = 0;
    for (uint32_t level=0; level<levelCount; ++level) {
        const uint32_t levelWidth=std::max(1u,width>>level);
        const uint32_t levelHeight=std::max(1u,height>>level);
        const uint32_t levelSize=GXTextureDataSize(levelWidth,levelHeight,format,false,0u);
        if (levelSize==0u || offset>sourceSize || levelSize>sourceSize-offset ||
            !DecodeGXTextureToRGBA8(source+offset,levelSize,levelWidth,levelHeight,
                                    format,decoded[level],palette)) return false;
        offset+=levelSize;
    }
    {
        // tex_dump.flag: once the level runs (first GXCopyTex seen), write newly decoded images.
        static const bool dump = ::WiiUDebugFlag && ::WiiUDebugFlag("tex_dump");
        static uint32_t dumped = 0;
        if (dump && dumped < 80 && width >= 32 && height >= 32 && (format == 4u || format == 14u)) {
            char path[128];
            std::snprintf(path, sizeof(path), "/vol/external01/wiiu/apps/scooby_refrightened_wiiu/tex_%02u_fmt%u_%ux%u_%p.ppm",
                          dumped++, format, width, height, source);
            if (std::FILE* f = std::fopen(path, "wb")) {
                std::fprintf(f, "P6\n%u %u\n255\n", width, height);
                const auto& px = decoded[0];
                for (size_t i = 0; i + 3 < px.size(); i += 4) std::fwrite(&px[i], 1, 3, f);
                std::fclose(f);
            }
        }
    }
    auto& slot=g_nativeTextureImages[map];
    slot.width=width; slot.height=height; slot.wrapS=wrapS; slot.wrapT=wrapT;
    slot.minFilter=minFilter; slot.magFilter=magFilter; slot.maxAniso=maxAniso;
    slot.rgba=std::move(decoded[0]); slot.mipRgba.clear();
    for (uint32_t level=1; level<levelCount; ++level)
        slot.mipRgba.push_back(std::move(decoded[level]));
    slot.valid=true; ++slot.generation; slot.efbCopyAddr=0; slot.cacheKey=key;
    slot.contentKey = width <= 256u && height <= 256u
        ? NativeTextureContentKey(source, GXTextureDataSize(width,height,format,false,0u), width, height, format) : 0;
    slot.ciSource = ci ? source : nullptr; slot.ciSourceSize = ci ? sourceSize : 0;
    slot.format = format; slot.tlut = tlut; slot.mipmap = mipmap; slot.maxMipLevel = maxMipLevel;
    ++g_nativeTextureStats.stored;
    return true;
}

// Point texmap `map` at the copy made to `addr`, if there is one. Returns false otherwise.
inline bool BindNativeEfbCopy(uint32_t map, uint32_t addr, uint32_t width, uint32_t height,
                              uint32_t wrapS, uint32_t wrapT, uint32_t minFilter,
                              uint32_t magFilter, uint32_t maxAniso) {
    if (map >= g_nativeTextureImages.size() || FindNativeEfbCopy(addr) < 0) return false;
    auto& slot = g_nativeTextureImages[map];
    const uint32_t masked = MaskEfbCopyAddr(addr);
    if (slot.valid && slot.efbCopyAddr == masked && slot.wrapS == wrapS && slot.wrapT == wrapT &&
        slot.minFilter == minFilter && slot.magFilter == magFilter) return true;
    slot.width = width; slot.height = height; slot.wrapS = wrapS; slot.wrapT = wrapT;
    slot.minFilter = minFilter; slot.magFilter = magFilter; slot.maxAniso = maxAniso;
    slot.rgba.clear(); slot.mipRgba.clear(); slot.ciSource = nullptr; slot.ciSourceSize = 0;
    slot.efbCopyAddr = masked; slot.valid = true; ++slot.generation;
    return true;
}

// Draw time: give a colour-indexed image its key for the palette loaded now, and decode it
// when that combination is not on the GPU yet.
inline bool ResolveNativeCITexture(NativeTextureImage& image) {
    if (!image.valid || !image.ciSource || image.tlut >= g_nativeTlutRGBA.size()) return false;
    uint64_t key = HashWord(image.sourceKey, g_nativeTlutHash[image.tlut]);
    if (key == 0) key = 1;
    if (&::g_wiiuDrawLogWindow && ::g_wiiuDrawLogWindow == 2 && ::WiiUNativeLog) {
        static uint32_t n = 0;
        if (++n <= 60)
            ::WiiUNativeLog("ci: resolve fmt=%u %ux%u src=%p tlut=%u palette=%u entries hash=%08X%s",
                            image.format, image.width, image.height, image.ciSource, image.tlut,
                            static_cast<unsigned>(g_nativeTlutRGBA[image.tlut].size() / 4u),
                            static_cast<unsigned>(g_nativeTlutHash[image.tlut]),
                            key == image.cacheKey ? " same" : " NEW");
    }
    if (key == image.cacheKey && (g_nativeUploadedTextureKeys.count(key) || !image.rgba.empty())) return true;
    image.cacheKey = key;
    image.rgba.clear(); image.mipRgba.clear();
    if (g_nativeUploadedTextureKeys.count(key)) return true;
    const std::vector<uint8_t>* palette = &g_nativeTlutRGBA[image.tlut];
    const uint32_t levelCount = image.mipmap ? image.maxMipLevel + 1u : 1u;
    size_t offset = 0;
    for (uint32_t level = 0; level < levelCount; ++level) {
        const uint32_t levelWidth = std::max(1u, image.width >> level);
        const uint32_t levelHeight = std::max(1u, image.height >> level);
        const uint32_t levelSize = GXTextureDataSize(levelWidth, levelHeight, image.format, false, 0u);
        std::vector<uint8_t> pixels;
        if (levelSize == 0u || offset > image.ciSourceSize || levelSize > image.ciSourceSize - offset ||
            !DecodeGXTextureToRGBA8(image.ciSource + offset, levelSize, levelWidth, levelHeight,
                                    image.format, pixels, palette)) return false;
        if (level == 0) {
            // ci_dump.flag: write the first 6 palette-decoded images as PPM files next to the WUHB.
            static const bool dump = ::WiiUDebugFlag && ::WiiUDebugFlag("ci_dump");
            static uint32_t dumped = 0;
            if (dump && dumped < 6 && levelWidth >= 64) {
                char path[128];
                std::snprintf(path, sizeof(path), "/vol/external01/wiiu/apps/scooby_refrightened_wiiu/ci_%u_fmt%u_%ux%u_%08X.ppm",
                              dumped++, image.format, levelWidth, levelHeight,
                              static_cast<unsigned>(g_nativeTlutHash[image.tlut]));
                if (std::FILE* f = std::fopen(path, "wb")) {
                    std::fprintf(f, "P6\n%u %u\n255\n", levelWidth, levelHeight);
                    for (size_t i = 0; i + 3 < pixels.size(); i += 4) std::fwrite(&pixels[i], 1, 3, f);
                    std::fclose(f);
                }
            }
            image.rgba = std::move(pixels);
            image.contentKey = levelWidth <= 256u && levelHeight <= 256u
                ? NativeTextureContentKey(image.ciSource, levelSize, levelWidth, levelHeight, image.format) : 0;
        } else image.mipRgba.push_back(std::move(pixels));
        offset += levelSize;
    }
    ++g_nativeTextureStats.stored;
    return true;
}

inline void RedecodeNativeCITextures(uint32_t tlut) {
    for (uint32_t map=0; map<g_nativeTextureImages.size(); ++map) {
        const auto& slot=g_nativeTextureImages[map];
        if (!slot.valid || !slot.ciSource || slot.tlut!=tlut) continue;
        StoreNativeGXTexture(map, slot.width, slot.height, slot.format, slot.wrapS, slot.wrapT,
                             slot.minFilter, slot.magFilter, slot.mipmap, slot.maxMipLevel,
                             slot.maxAniso, slot.ciSource, slot.ciSourceSize, slot.tlut);
    }
}

inline void ClearNativeGXTexture(uint32_t map) {
    if (map >= g_nativeTextureImages.size()) return;
    auto& slot=g_nativeTextureImages[map]; slot.valid=false; slot.rgba.clear(); slot.mipRgba.clear(); ++slot.generation;
}

} // namespace WiiU::GX2

