// gx_lighting.cpp - Lighting and Channel Control
#include "gx_internal.h"
#include "runtime_log.h"
#if defined(__WIIU__)
#include "wiiu/gx2_lighting_state.h"
#endif
extern "C" unsigned g_spmAudit[8];  // aurora command_processor (SPM diagnostics)
extern "C" int g_spmSweepDump;
bool SpmAuroraDlRecording();  // gx_init.cpp: material lists are recorded at map load

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace {

// GXLightObj is an opaque 64-byte guest object. The Revolution SDK leaves
// three words at the front unused, then stores the exact 13 XF light words
// loaded by GXLoadLightObjImm. Aurora's host-side GXLightObj implementation is
// compact (it starts at color), so a guest pointer must never be passed to the
// host implementation directly.
constexpr uint32_t kLightObjSize = 0x40;
constexpr uint32_t kColorOffset = 0x0c;
constexpr uint32_t kAttnAOffset = 0x10;
constexpr uint32_t kAttnKOffset = 0x1c;
constexpr uint32_t kPositionOffset = 0x28;
constexpr uint32_t kDirectionOffset = 0x34;

bool ValidateGuestLightObj(uint32_t addr, const char* operation) {
    if (addr != 0 && Memory::Contains(addr, kLightObjSize)) {
        return true;
    }
    RT_LOGF(RT_TAG_GX, "%s: invalid GXLightObj @0x%08X\n", operation, addr);
    std::fflush(stderr);
    return false;
}

#if defined(__WIIU__)
uint32_t DrawAuditCounter() { return 0; }
#else
uint32_t DrawAuditCounter() { return g_spmAudit[0]; }
#endif

float ReadGuestLightFloat(uint32_t addr, uint32_t offset) {
    return Memory::ReadFloat32(addr + offset);
}

#if !defined(__WIIU__)
void InitializeHostLightFromGuest(GXLightObj& host, uint32_t guestAddr) {
    GXInitLightColor(&host, DecodeGxColor(Memory::Read32(guestAddr + kColorOffset)));
    GXInitLightAttn(
        &host,
        ReadGuestLightFloat(guestAddr, kAttnAOffset + 0),
        ReadGuestLightFloat(guestAddr, kAttnAOffset + 4),
        ReadGuestLightFloat(guestAddr, kAttnAOffset + 8),
        ReadGuestLightFloat(guestAddr, kAttnKOffset + 0),
        ReadGuestLightFloat(guestAddr, kAttnKOffset + 4),
        ReadGuestLightFloat(guestAddr, kAttnKOffset + 8));
    GXInitLightPos(
        &host,
        ReadGuestLightFloat(guestAddr, kPositionOffset + 0),
        ReadGuestLightFloat(guestAddr, kPositionOffset + 4),
        ReadGuestLightFloat(guestAddr, kPositionOffset + 8));

    // GXInitLightDir negates its arguments before storing them. The guest
    // object already contains those stored XF direction components.
    GXInitLightDir(
        &host,
        -ReadGuestLightFloat(guestAddr, kDirectionOffset + 0),
        -ReadGuestLightFloat(guestAddr, kDirectionOffset + 4),
        -ReadGuestLightFloat(guestAddr, kDirectionOffset + 8));
}
#endif

#if defined(__WIIU__)
std::array<float, 4> NativeColor(GXColor color) {
    return {color.r / 255.0f, color.g / 255.0f, color.b / 255.0f, color.a / 255.0f};
}
void SetChannelColor(uint32_t channel, const std::array<float, 4>& color, bool ambient) {
    auto set = [&](uint32_t index, bool rgb, bool alpha) {
        if (index >= WiiU::GX2::g_channels.size()) return;
        auto& dst = ambient ? WiiU::GX2::g_channels[index].ambient : WiiU::GX2::g_channels[index].material;
        if (rgb) { dst[0] = color[0]; dst[1] = color[1]; dst[2] = color[2]; }
        if (alpha) dst[3] = color[3];
    };
    // g_channels follows the XF channel-control order (COLOR0, COLOR1, ALPHA0, ALPHA1) and the
    // lighting evaluator reads alpha from the ALPHA channel's entry, so the alpha component must
    // land in channels 2/3. Storing it on the colour entry left every material/ambient alpha at
    // its default, which made alpha-faded geometry draw fully opaque.
    if (channel <= 1u) set(channel, true, false);
    else if (channel <= 3u) set(channel, false, true);
    else if (channel <= 5u) { set(channel - 4u, true, false); set(channel - 2u, false, true); }
}
#endif

} // namespace

#if defined(__WIIU__)
extern void WiiUNativeLog(const char* format, ...) __attribute__((weak));
bool WiiUDebugFlag(const char* name) __attribute__((weak));
// NO100F programs lighting through raw XF writes in the gather pipe: GXLoadLightObjImm is
// PARKED and GXSetNumChans runs as guest code, and model display lists carry their own
// channel state. Decode those XF registers into the native lighting state, as the BP
// path does for TEV (gx_pixel.cpp).
//   0x1009 numChans, 0x100A/B ambient 0/1, 0x100C/D material 0/1,
//   0x100E..0x1011 channel control (COLOR0, COLOR1, ALPHA0, ALPHA1),
//   0x0600 + light*16 + word: [3] colour, [4..6] cos attn, [7..9] dist attn,
//   [10..12] position, [13..15] direction.
extern "C" bool WiiUApplyGXLightingXF(uint32_t reg, uint32_t value)
{
    static uint32_t s_xfLightingWrites = 0;
    static const bool disabled = WiiUDebugFlag && WiiUDebugFlag("no_xf_lighting");
    if (disabled) return reg == 0x1009u || (reg >= 0x100Au && reg <= 0x1011u) || (reg >= 0x0600u && reg < 0x0680u);
    if (reg == 0x1009u) {
        WiiU::GX2::g_numChannels = std::min(value & 3u, 2u);
    } else if (reg >= 0x100Au && reg <= 0x100Du) {
        const bool ambient = reg <= 0x100Bu;
        const uint32_t channel = 4u + ((reg - 0x100Au) & 1u);  // GX_COLOR0A0 / GX_COLOR1A1
        SetChannelColor(channel, NativeColor(DecodeGxColor(value)), ambient);
    } else if (reg >= 0x100Eu && reg <= 0x1011u) {
        auto& state = WiiU::GX2::g_channels[reg - 0x100Eu];
        state.materialSource = value & 1u;
        state.enabled = ((value >> 1) & 1u) != 0;
        state.lightMask = ((value >> 2) & 0xFu) | (((value >> 11) & 0xFu) << 4);
        state.ambientSource = (value >> 6) & 1u;
        state.diffuseFn = (value >> 7) & 3u;
        // GX_AF_SPEC=0, GX_AF_SPOT=1, GX_AF_NONE=2: bit 9 = attenuation on, bit 10 = spot.
        state.attenuationFn = ((value >> 9) & 1u) == 0 ? 2u : (((value >> 10) & 1u) != 0 ? 1u : 0u);
    } else if (reg >= 0x0600u && reg < 0x0680u) {
        const uint32_t light = (reg - 0x0600u) >> 4;
        const uint32_t word = (reg - 0x0600u) & 0xFu;
        auto& dst = WiiU::GX2::g_lights[light];
        float f = 0.0f;
        std::memcpy(&f, &value, sizeof(f));
        if (word == 3u) dst.color = NativeColor(DecodeGxColor(value));
        else if (word >= 4u && word <= 6u) dst.attnA[word - 4u] = f;
        else if (word >= 7u && word <= 9u) dst.attnK[word - 7u] = f;
        else if (word >= 10u && word <= 12u) dst.position[word - 10u] = f;
        else if (word >= 13u) dst.direction[word - 13u] = f;
        else return true;
        dst.valid = true;
    } else {
        return false;
    }
    ++s_xfLightingWrites;
    if (WiiUNativeLog && (s_xfLightingWrites <= 24 || (s_xfLightingWrites & 0xFFFFu) == 0))
        WiiUNativeLog("gx: xf lighting #%u reg %04X = %08X", s_xfLightingWrites, reg, value);
    return true;
}
#endif

// ============================================================================
// Light Object Load
// ============================================================================

extern "C" void GX__LoadLightObjImm_80170320(uint32_t la, uint32_t lid) {
    if (!ValidateGuestLightObj(la, "GXLoadLightObjImm")) return;
#if defined(__WIIU__)
    WiiU::GX2::NativeLight decoded{};
    decoded.valid = true;
    decoded.color = NativeColor(DecodeGxColor(Memory::Read32(la + kColorOffset)));
    for (uint32_t i = 0; i < 3; ++i) {
        decoded.attnA[i] = ReadGuestLightFloat(la, kAttnAOffset + i * 4);
        decoded.attnK[i] = ReadGuestLightFloat(la, kAttnKOffset + i * 4);
        decoded.position[i] = ReadGuestLightFloat(la, kPositionOffset + i * 4);
        decoded.direction[i] = ReadGuestLightFloat(la, kDirectionOffset + i * 4);
    }
    for (uint32_t i = 0; i < WiiU::GX2::g_lights.size(); ++i)
        if ((lid & (1u << i)) != 0) WiiU::GX2::g_lights[i] = decoded;
#else
    GXLightObj host{};
    InitializeHostLightFromGuest(host, la);
    GXLoadLightObjImm(&host, static_cast<GXLightID>(lid));
#endif
}
PPC_NATIVE_OVERRIDE_VOID(8000111C, GX__LoadLightObjImm_80170320, (uint32_t la, uint32_t lid), (la, lid));

// ============================================================================
// Channel Control
// ============================================================================

#if defined(__WIIU__)
static void SetChanAmbColorValue(uint32_t c, uint32_t word) { SetChannelColor(c, NativeColor(DecodeGxColor(word)), true); }
static void SetChanMatColorValue(uint32_t c, uint32_t word) { SetChannelColor(c, NativeColor(DecodeGxColor(word)), false); }
#endif
extern "C" void GX__SetChanAmbColor_8017039c(uint32_t c, uint32_t cp) {
    EnsureAuroraFrameActive();
    GXColor color = DecodeGxColor(Memory::Read32(cp));
    { static int n = 0; if (n++ < 60) RT_LOGF(RT_TAG_GX, "[spmchan] amb ch %u %08X\n", c, Memory::Read32(cp)); }
#if defined(__WIIU__)
    (void)color;
    GxQueue::Deferred<&SetChanAmbColorValue>::Call(c, Memory::Read32(cp));
#else
    GXSetChanAmbColor((GXChannelID)c, color);
#endif
}
PPC_NATIVE_OVERRIDE_VOID(800FF474, GX__SetChanAmbColor_8017039c, (uint32_t c, uint32_t cp), (c, cp));

extern "C" void GX__SetChanMatColor_80170474(uint32_t c, uint32_t cp) {
    EnsureAuroraFrameActive();
    GXColor color = DecodeGxColor(Memory::Read32(cp));
    { static int n = 0; if (n++ < 60) RT_LOGF(RT_TAG_GX, "[spmchan] mat ch %u %08X\n", c, Memory::Read32(cp)); }
#if defined(__WIIU__)
    (void)color;
    GxQueue::Deferred<&SetChanMatColorValue>::Call(c, Memory::Read32(cp));
#else
    GXSetChanMatColor((GXChannelID)c, color);
#endif
}
PPC_NATIVE_OVERRIDE_VOID(800FF5DC, GX__SetChanMatColor_80170474, (uint32_t c, uint32_t cp), (c, cp));

extern "C" void GX__SetNumChans_8017054c(uint32_t n) {
#if defined(__WIIU__)
    WiiU::GX2::g_numChannels = n > 2u ? 2u : n;
#else
    GXSetNumChans((u8)n);
#endif
}
// NO100F: the game's own SDK function runs (gxData dirty state is flushed by its __GXSetDirtyState)
// PPC_NATIVE_OVERRIDE_VOID(800FF744, GX__SetNumChans_8017054c, (uint32_t n), (n));

extern "C" void GX__SetChanCtrl_80170570(uint32_t ch, uint32_t en, uint32_t as, uint32_t ms, uint32_t lm, uint32_t df, uint32_t af) {
    static const bool noLight = std::getenv("SPM_NOLIGHT") != nullptr;  // diagnostic: draw unlit to test lighting as the cause of black map geometry
    if (noLight) en = 0;
    { static int n = 0; const CpuContext* x = TryGetCpuContext();
      if ((en | as | ms | lm) != 0 && n++ < 20) RT_LOGF(RT_TAG_GX, "[spmchan] ctrl ch %u en %u amb %u mat %u lights %02x diff %u attn %u lr %08X\n", ch, en, as, ms, lm, df, af, x ? x->lr : 0);
      // mapSetMaterial (lr 0x8008A6AC): name the material being set up, with the renderer's draw counter for matching
      if (x && x->lr == 0x8008A6ACu && ch == 0) {
          static int m = 0;
          static const bool matLog = std::getenv("SPM_DL_HEX") != nullptr;  // diagnostic: names the material lists as they are recorded
          if (matLog && SpmAuroraDlRecording() && m++ < 3000) {
              std::string names;
              auto readStr = [](uint32_t s) {
                  std::string str;
                  if (!Memory::Contains(s, 32)) return str;
                  for (int k = 0; k < 31; ++k) { char c = static_cast<char>(Memory::Read8(s + k)); if (!c) break; if (c < 0x20 || c > 0x7e) { str.clear(); break; } str += c; }
                  return str.size() >= 3 ? str : std::string();
              };
              for (int r = 14; r <= 31; ++r) {
                  const uint32_t p = x->gpr[r];
                  if (!Memory::Contains(p, 16)) continue;
                  std::string s = readStr(p);  // inline name
                  if (s.empty()) { uint32_t q = 0; if (Memory::TryRead32(p, q)) s = readStr(q); }  // name pointer at +0
                  if (s.empty()) { uint32_t q = 0; if (Memory::TryRead32(p, q) && Memory::Contains(q, 8)) { uint32_t q2 = 0; if (Memory::TryRead32(q, q2)) s = readStr(q2); } }  // struct -> name ptr
                  if (!s.empty()) names += " r" + std::to_string(r) + "=" + s;
              }
              RT_LOGF(RT_TAG_GX, "[spmmat] draw %u%s\n", DrawAuditCounter(), names.c_str());
          }
      } }
#if defined(__WIIU__)
    auto set = [&](uint32_t index) {
        if (index >= WiiU::GX2::g_channels.size()) return;
        auto& state = WiiU::GX2::g_channels[index];
        state.enabled = en != 0;
        state.ambientSource = as;
        state.materialSource = ms;
        state.lightMask = lm;
        state.diffuseFn = df;
        state.attenuationFn = af;
        const uint32_t colorChannel = index & 1u;
        WiiU::GX2::g_numChannels = std::max(WiiU::GX2::g_numChannels, colorChannel + 1u);
    };
    if (ch <= 3u) set(ch);
    else if (ch == 4u) { set(0u); set(2u); }
    else if (ch == 5u) { set(1u); set(3u); }
#else
    GXSetChanCtrl((GXChannelID)ch, en!=0, (GXColorSrc)as, (GXColorSrc)ms, lm, (GXDiffuseFn)df, (GXAttnFn)af);
#endif
}
extern "C" void GX__SetChanCtrl_80170570_GxQ(uint32_t ch, uint32_t en, uint32_t as, uint32_t ms, uint32_t lm, uint32_t df, uint32_t af) { GxQueue::Deferred<&GX__SetChanCtrl_80170570>::Call(ch, en, as, ms, lm, df, af); }
PPC_NATIVE_OVERRIDE_VOID(800FF790, GX__SetChanCtrl_80170570_GxQ, (uint32_t ch, uint32_t en, uint32_t as, uint32_t ms, uint32_t lm, uint32_t df, uint32_t af), (ch, en, as, ms, lm, df, af));

