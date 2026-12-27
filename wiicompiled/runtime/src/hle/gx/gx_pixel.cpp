#include <filesystem>
#include "runtime_log.h"
// gx_pixel.cpp - Pixel Processing, Blending, and Fog
#include "gx_internal.h"
#if defined(__WIIU__)
#include "wiiu/gx2_tev_state.h"
#if defined(__WIIU__)
#include "wiiu/gx2_texture_cache.h"
#include <algorithm>
#endif
extern void WiiUNativeLog(const char* format, ...) __attribute__((weak));
#endif

#if defined(__WIIU__)
#define GX_HLE_HOST_CALL(...) ((void)0)
#else
#define GX_HLE_HOST_CALL(...) do { __VA_ARGS__; } while (0)
#endif


namespace {
uint32_t sWiiUBlendMode = GX_BM_NONE;
uint32_t sWiiUSrcBlend = GX_BL_SRCALPHA;
uint32_t sWiiUDstBlend = GX_BL_INVSRCALPHA;
uint32_t sWiiULogicOp = GX_LO_COPY;
bool sWiiUColorUpdate = true;
bool sWiiUAlphaUpdate = true;
uint32_t sWiiUDepthTest = 1;
uint32_t sWiiUDepthCompare = GX_LEQUAL;
uint32_t sWiiUDepthWrite = 1;
uint32_t sWiiUCullMode = GX_CULL_BACK;
uint32_t sWiiUAlphaCompare[5] = {GX_ALWAYS, 0, GX_AOP_AND, GX_ALWAYS, 0};
uint32_t sWiiUFogType = GX_FOG_NONE;
float sWiiUFogValues[8] = {0.0f, 1.0f, 0.1f, 1000.0f, 0.0f, 0.0f, 0.0f, 1.0f};
}

// ============================================================================
// Blend Mode
// ============================================================================

extern "C" void GX__SetBlendMode_8017277c(uint32_t t, uint32_t s, uint32_t d, uint32_t op) {
    if (SpmDumpFrame()) RT_LOGF(RT_TAG_GX, "[drawdump] blend %u %u %u %u\n", t, s, d, op);
#if defined(__WIIU__)
    {
        static uint32_t blendLogs = 0;
        if (WiiUNativeLog && blendLogs < 8) { ++blendLogs; WiiUNativeLog("gx: GXSetBlendMode %u %u %u %u", t, s, d, op); }
    }
    sWiiUBlendMode = t;
    sWiiUSrcBlend = s;
    sWiiUDstBlend = d;
    sWiiULogicOp = op;
#endif
    GX_HLE_HOST_CALL(GXSetBlendMode(static_cast<GXBlendMode>(t), static_cast<GXBlendFactor>(s),
                   static_cast<GXBlendFactor>(d), static_cast<GXLogicOp>(op)));
}
extern "C" void GX__SetBlendMode_8017277c_GxQ(uint32_t t, uint32_t s, uint32_t d, uint32_t op) { GxQueue::Deferred<&GX__SetBlendMode_8017277c>::Call(t, s, d, op); }
PPC_NATIVE_OVERRIDE_VOID(80101E2C, GX__SetBlendMode_8017277c_GxQ, (uint32_t t, uint32_t s, uint32_t d, uint32_t op), (t, s, d, op));

extern "C" void GX__SetColorUpdate_801727cc(uint32_t en) {
#if defined(__WIIU__)
    sWiiUColorUpdate = en != 0;
#endif
    GX_HLE_HOST_CALL(GXSetColorUpdate(static_cast<GXBool>(en)));
}
extern "C" void GX__SetColorUpdate_801727cc_GxQ(uint32_t en) { GxQueue::Deferred<&GX__SetColorUpdate_801727cc>::Call(en); }
PPC_NATIVE_OVERRIDE_VOID(80101F30, GX__SetColorUpdate_801727cc_GxQ, (uint32_t en), (en));

extern "C" void GX__SetAlphaUpdate_801727f8(uint32_t en) {
#if defined(__WIIU__)
    sWiiUAlphaUpdate = en != 0;
#endif
    GX_HLE_HOST_CALL(GXSetAlphaUpdate(static_cast<GXBool>(en)));
}
extern "C" void GX__SetAlphaUpdate_801727f8_GxQ(uint32_t en) { GxQueue::Deferred<&GX__SetAlphaUpdate_801727f8>::Call(en); }
PPC_NATIVE_OVERRIDE_VOID(80101F70, GX__SetAlphaUpdate_801727f8_GxQ, (uint32_t en), (en));

extern "C" void WiiUSetGXDepthMode(uint32_t test, uint32_t compare, uint32_t write)
{
    sWiiUDepthTest = test != 0;
    sWiiUDepthCompare = compare <= GX_ALWAYS ? compare : GX_LEQUAL;
    sWiiUDepthWrite = write != 0;
}
#if defined(__WIIU__)
namespace {
// Shadow of the BP register file. Games whose TEV setters are not overridden (NO100F) program the TEV
// only through the gather pipe, so the Wii U renderer's TEV state is decoded from these writes.
uint32_t sWiiUBpShadow[256]{};
uint32_t sWiiUBpMask = 0x00FFFFFFu;

uint32_t HwColorChannelToGX(uint32_t hw)
{
    switch (hw) {
    case 0: return GX_COLOR0A0;
    case 1: return GX_COLOR1A1;
    case 5: return GX_ALPHA_BUMP;
    case 6: return GX_ALPHA_BUMPN;
    default: return GX_COLOR_ZERO;
    }
}

void DecodeTevOrder(uint32_t reg, uint32_t value)
{
    const uint32_t first = (reg - 0x28u) * 2u;
    for (uint32_t half = 0; half < 2u; ++half) {
        const uint32_t bits = (value >> (half * 12u)) & 0xFFFu;
        auto& stage = WiiU::GX2::g_tevState.stages[first + half];
        const bool enabled = (bits & 0x40u) != 0;
        stage.texMap = enabled ? (bits & 7u) : 0xFFu;
        stage.texCoord = (bits >> 3) & 7u;
        stage.colorChannel = HwColorChannelToGX((bits >> 7) & 7u);
    }
}

// Shared op/bias/scale encoding of the colour and alpha combiners: bias 3 selects the compare ops.
void DecodeTevOp(uint32_t value, uint32_t& op, uint32_t& bias, uint32_t& scale, uint32_t& clamp, uint32_t& out)
{
    const uint32_t hwBias = (value >> 16) & 3u;
    const uint32_t sub = (value >> 18) & 1u;
    const uint32_t hwScale = (value >> 20) & 3u;
    clamp = (value >> 19) & 1u;
    out = (value >> 22) & 3u;
    if (hwBias == 3u) {
        op = GX_TEV_COMP_R8_GT + ((hwScale << 1) | sub);
        bias = GX_TB_ZERO;
        scale = GX_CS_SCALE_1;
    } else {
        op = sub ? GX_TEV_SUB : GX_TEV_ADD;
        bias = hwBias;
        scale = hwScale;
    }
}

void DecodeTevColorEnv(uint32_t stageIndex, uint32_t value)
{
    auto& stage = WiiU::GX2::g_tevState.stages[stageIndex];
    stage.colorIn[0] = (value >> 12) & 15u;
    stage.colorIn[1] = (value >> 8) & 15u;
    stage.colorIn[2] = (value >> 4) & 15u;
    stage.colorIn[3] = value & 15u;
    DecodeTevOp(value, stage.colorOp, stage.colorBias, stage.colorScale, stage.colorClamp, stage.colorOut);
}

void DecodeTevAlphaEnv(uint32_t stageIndex, uint32_t value)
{
    auto& stage = WiiU::GX2::g_tevState.stages[stageIndex];
    stage.colorSwap = value & 3u;
    stage.texSwap = (value >> 2) & 3u;
    stage.alphaIn[0] = (value >> 13) & 7u;
    stage.alphaIn[1] = (value >> 10) & 7u;
    stage.alphaIn[2] = (value >> 7) & 7u;
    stage.alphaIn[3] = (value >> 4) & 7u;
    DecodeTevOp(value, stage.alphaOp, stage.alphaBias, stage.alphaScale, stage.alphaClamp, stage.alphaOut);
}

int16_t SignExtend11(uint32_t v)
{
    v &= 0x7FFu;
    return static_cast<int16_t>((v & 0x400u) ? static_cast<int32_t>(v) - 0x800 : static_cast<int32_t>(v));
}

void DecodeTevRegister(uint32_t reg, uint32_t value)
{
    const uint32_t id = (reg - 0xE0u) >> 1;
    const bool bg = (reg & 1u) != 0;
    auto& tev = WiiU::GX2::g_tevState;
    if ((value >> 23) & 1u) { // konstant colour
        if (bg) { tev.konstColor[id][2] = value & 0xFFu; tev.konstColor[id][1] = (value >> 12) & 0xFFu; }
        else    { tev.konstColor[id][0] = value & 0xFFu; tev.konstColor[id][3] = (value >> 12) & 0xFFu; }
    } else {
        if (bg) { tev.color[id][2] = SignExtend11(value); tev.color[id][1] = SignExtend11(value >> 12); }
        else    { tev.color[id][0] = SignExtend11(value); tev.color[id][3] = SignExtend11(value >> 12); }
    }
}

void DecodeKSel(uint32_t reg, uint32_t value)
{
    const uint32_t index = reg - 0xF6u;
    auto& tev = WiiU::GX2::g_tevState;
    const uint32_t table = index >> 1;
    const uint32_t component = (index & 1u) * 2u;
    tev.swapTable[table][component] = value & 3u;
    tev.swapTable[table][component + 1u] = (value >> 2) & 3u;
    tev.stages[index * 2u].konstColorSel = (value >> 4) & 0x1Fu;
    tev.stages[index * 2u].konstAlphaSel = (value >> 9) & 0x1Fu;
    tev.stages[index * 2u + 1u].konstColorSel = (value >> 14) & 0x1Fu;
    tev.stages[index * 2u + 1u].konstAlphaSel = (value >> 19) & 0x1Fu;
}
} // namespace
#endif

#if defined(__WIIU__)
namespace {
// Texture registers written straight into the FIFO (display lists or inlined GX code) rather
// than through the hooked GXLoadTexObj. Mode0/1 and image0 are shadowed; the image3 (address)
// write makes the texmap current, as on hardware where the address is the last register set.
uint32_t TexMapForBp(uint32_t reg, uint32_t base0, uint32_t base4) {
    if (reg >= base0 && reg < base0 + 4u) return reg - base0;
    if (reg >= base4 && reg < base4 + 4u) return reg - base4 + 4u;
    return 0xFFu;
}
uint32_t g_bpTexMode0[8]{}, g_bpTexMode1[8]{}, g_bpTexImage0[8]{}, g_bpTexTlut[8]{};
uint32_t g_bpTexLoads = 0, g_bpTexRejects = 0;
void ApplyBpTextureAddress(uint32_t map, uint32_t value) {
    const uint32_t image0 = g_bpTexImage0[map];
    const uint32_t width = (image0 & 0x3FFu) + 1u;
    const uint32_t height = ((image0 >> 10) & 0x3FFu) + 1u;
    const uint32_t format = (image0 >> 20) & 0xFu;
    const uint32_t mode0 = g_bpTexMode0[map];
    const uint32_t wrapS = mode0 & 3u, wrapT = (mode0 >> 2) & 3u;
    const uint32_t magFilter = (mode0 >> 4) & 1u;  // GX_NEAR=0, GX_LINEAR=1
    static constexpr uint32_t kMinFilter[8] = {0, 2, 4, 0, 1, 3, 5, 1};  // hw code -> GXTexFilter
    const uint32_t minFilter = kMinFilter[(mode0 >> 5) & 7u];
    const bool mipmap = minFilter >= 2u;
    const uint32_t maxLod = mipmap ? std::min<uint32_t>(((g_bpTexMode1[map] >> 8) & 0xFFu) / 16u, 10u) : 0u;
    const uint32_t address = (value & 0x00FFFFFFu) << 5;
    const uint32_t tmem = ((g_bpTexTlut[map] & 0x3FFu) << 9) + 0x80000u;
    const uint32_t tlut = tmem >= 0xC0000u ? std::min<uint32_t>((tmem - 0xC0000u) / 0x2000u, 19u) : 0u;
    const uint32_t size = WiiU::GX2::GXTextureDataSize(width, height, format, mipmap, maxLod);
    const auto* bytes = size ? static_cast<const uint8_t*>(GuestToHostPtr(address, size)) : nullptr;
    const bool ok = WiiU::GX2::BindNativeEfbCopy(map, address, width, height, wrapS, wrapT,
                                                 minFilter, magFilter, 0) ||
        (bytes && WiiU::GX2::StoreNativeGXTexture(map, width, height, format, wrapS, wrapT, minFilter,
                                                  magFilter, mipmap, maxLod, 0, bytes, size, tlut));
    if (ok) ++g_bpTexLoads; else ++g_bpTexRejects;
    if (WiiUNativeLog && (g_bpTexLoads + g_bpTexRejects) <= 12)
        WiiUNativeLog("gx: BP texture map=%u %ux%u fmt=%u addr=%08X wrap=%u,%u filt=%u,%u mip=%d tlut=%u -> %s",
                      map, width, height, format, address, wrapS, wrapT, minFilter, magFilter,
                      mipmap ? 1 : 0, tlut, ok ? "stored" : "rejected");
}
} // namespace
extern "C" uint32_t WiiUBpTextureLoads() { return g_bpTexLoads; }
#endif

extern "C" uint32_t g_wiiuBpWrites[256] = {};
extern "C" uint32_t g_wiiuBpLast[256] = {};
extern "C" void WiiUApplyGXBPRegister(uint32_t reg, uint32_t value)
{
#if defined(__WIIU__)
    reg &= 0xFFu;
    if (reg == 0x41u) {
        static uint32_t cmodeLogs = 0;
        if (WiiUNativeLog && cmodeLogs < 8) { ++cmodeLogs; WiiUNativeLog("gx: BP cmode0 raw=%06X mask=%06X", value, sWiiUBpMask); }
    }
    if (reg == 0xFEu) { // BP mask: applies to the next BP write only
        sWiiUBpMask = value & 0x00FFFFFFu;
        return;
    }
    value = (sWiiUBpShadow[reg] & ~sWiiUBpMask) | (value & sWiiUBpMask);
    sWiiUBpMask = 0x00FFFFFFu;
    sWiiUBpShadow[reg] = value;
    ++g_wiiuBpWrites[reg];
    g_wiiuBpLast[reg] = value;
    if (reg >= 0x28u && reg <= 0x2Fu) { DecodeTevOrder(reg, value); return; }
    if (reg >= 0x80u && reg <= 0xBBu) {
        static const bool off = WiiUDebugFlag && WiiUDebugFlag("no_bp_textures");
        if (!off) {
            uint32_t map;
            if ((map = TexMapForBp(reg, 0x80u, 0xA0u)) < 8u) g_bpTexMode0[map] = value;
            else if ((map = TexMapForBp(reg, 0x84u, 0xA4u)) < 8u) g_bpTexMode1[map] = value;
            else if ((map = TexMapForBp(reg, 0x88u, 0xA8u)) < 8u) g_bpTexImage0[map] = value;
            else if ((map = TexMapForBp(reg, 0x98u, 0xB8u)) < 8u) g_bpTexTlut[map] = value;
            else if ((map = TexMapForBp(reg, 0x94u, 0xB4u)) < 8u) ApplyBpTextureAddress(map, value);
        }
        return;
    }
    if (reg >= 0xC0u && reg <= 0xDFu) {
        if (reg & 1u) DecodeTevAlphaEnv((reg - 0xC0u) >> 1, value);
        else DecodeTevColorEnv((reg - 0xC0u) >> 1, value);
        return;
    }
    if (reg >= 0xE0u && reg <= 0xE7u) { DecodeTevRegister(reg, value); return; }
    if (reg >= 0xF6u && reg <= 0xFDu) { DecodeKSel(reg, value); return; }
    if (reg == 0xF3u) { // alpha compare
        sWiiUAlphaCompare[0] = (value >> 16) & 7u;
        sWiiUAlphaCompare[1] = value & 0xFFu;
        sWiiUAlphaCompare[2] = (value >> 22) & 3u;
        sWiiUAlphaCompare[3] = (value >> 19) & 7u;
        sWiiUAlphaCompare[4] = (value >> 8) & 0xFFu;
        return;
    }
    if (reg == 0x00u) WiiU::GX2::g_tevState.stageCount = ((value >> 10) & 0xFu) + 1u;
#endif
    switch (reg) {
    case 0x00: { // GENMODE cull field
        const uint32_t hwCull = (value >> 14) & 3u;
        sWiiUCullMode = hwCull == 1u ? GX_CULL_FRONT
                     : hwCull == 2u ? GX_CULL_BACK
                     : hwCull == 3u ? GX_CULL_ALL
                                    : GX_CULL_NONE;
        break;
    }
    case 0x20:
    case 0x21:
        WiiUApplyGXScissorBPRegister(reg, value);
        break;
    case 0x40: // PE Z mode
        WiiUSetGXDepthMode(value & 1u, (value >> 1) & 7u, (value >> 4) & 1u);
        break;
    case 0x41: { // PE color mode 0
        const bool blendEnable = (value & 1u) != 0;
        const bool logicEnable = (value & 2u) != 0;
        const bool subtract = (value & 0x800u) != 0;
        sWiiUBlendMode = blendEnable ? (subtract ? GX_BM_SUBTRACT : GX_BM_BLEND)
                       : logicEnable ? GX_BM_LOGIC : GX_BM_NONE;
        sWiiUSrcBlend = (value >> 8) & 7u;
        sWiiUDstBlend = (value >> 5) & 7u;
        sWiiULogicOp = (value >> 12) & 15u;
        sWiiUColorUpdate = (value & 8u) != 0;
        sWiiUAlphaUpdate = (value & 16u) != 0;
        break;
    }
    default:
        break;
    }
}

extern "C" void WiiUGetGXPixelMode(uint32_t out[6])
{
    out[0] = sWiiUBlendMode;
    out[1] = sWiiUSrcBlend;
    out[2] = sWiiUDstBlend;
    out[3] = sWiiULogicOp;
    out[4] = sWiiUColorUpdate;
    out[5] = sWiiUAlphaUpdate;
}

extern "C" void WiiUGetGXAlphaCompare(uint32_t out[5])
{
    for (uint32_t i = 0; i < 5; ++i) out[i] = sWiiUAlphaCompare[i];
}

extern "C" void WiiUGetGXDepthMode(uint32_t out[3])
{
    out[0] = sWiiUDepthTest;
    out[1] = sWiiUDepthCompare;
    out[2] = sWiiUDepthWrite;
}

// ============================================================================
// Z Buffer
// ============================================================================

extern "C" void GX__SetZMode_80172824(uint32_t ce, uint32_t f, uint32_t ue) {
    if (SpmDumpFrame()) RT_LOGF(RT_TAG_GX, "[drawdump] zmode %u %u %u\n", ce, f, ue);
#if defined(__WIIU__)
    WiiUSetGXDepthMode(ce, f, ue);
#endif
    GX_HLE_HOST_CALL(GXSetZMode(static_cast<GXBool>(ce), static_cast<GXCompare>(f), static_cast<GXBool>(ue)));
}
extern "C" void GX__SetZMode_80172824_GxQ(uint32_t ce, uint32_t f, uint32_t ue) { GxQueue::Deferred<&GX__SetZMode_80172824>::Call(ce, f, ue); }
PPC_NATIVE_OVERRIDE_VOID(80101FB0, GX__SetZMode_80172824_GxQ, (uint32_t ce, uint32_t f, uint32_t ue), (ce, f, ue));

extern "C" void GX__SetZCompLoc_80172858(uint32_t bt) {
    GX_HLE_HOST_CALL(GXSetZCompLoc(static_cast<GXBool>(bt)));
}
extern "C" void GX__SetZCompLoc_80172858_GxQ(uint32_t bt) { GxQueue::Deferred<&GX__SetZCompLoc_80172858>::Call(bt); }
PPC_NATIVE_OVERRIDE_VOID(80102028, GX__SetZCompLoc_80172858_GxQ, (uint32_t bt), (bt));

// ============================================================================
// Pixel Format and Dither
// ============================================================================

extern "C" void GX__SetPixelFmt_80172888(uint32_t pf, uint32_t zf) {
    GX_HLE_HOST_CALL(GXSetPixelFmt(static_cast<GXPixelFmt>(pf), static_cast<GXZFmt16>(zf)));
}
extern "C" void GX__SetPixelFmt_80172888_GxQ(uint32_t pf, uint32_t zf) { GxQueue::Deferred<&GX__SetPixelFmt_80172888>::Call(pf, zf); }
PPC_NATIVE_OVERRIDE_VOID(80102068, GX__SetPixelFmt_80172888_GxQ, (uint32_t pf, uint32_t zf), (pf, zf));

extern "C" void GX__SetDither_80172930(uint32_t d) {
    GX_HLE_HOST_CALL(GXSetDither(static_cast<GXBool>(d)));
}
extern "C" void GX__SetDither_80172930_GxQ(uint32_t d) { GxQueue::Deferred<&GX__SetDither_80172930>::Call(d); }
PPC_NATIVE_OVERRIDE_VOID(80102178, GX__SetDither_80172930_GxQ, (uint32_t d), (d));

extern "C" void GX__SetDstAlpha_8017295c(uint32_t en, uint32_t a) {
    GX_HLE_HOST_CALL(GXSetDstAlpha(static_cast<GXBool>(en), static_cast<u8>(a)));
}
extern "C" void GX__SetDstAlpha_8017295c_GxQ(uint32_t en, uint32_t a) { GxQueue::Deferred<&GX__SetDstAlpha_8017295c>::Call(en, a); }
PPC_NATIVE_OVERRIDE_VOID(801021B8, GX__SetDstAlpha_8017295c_GxQ, (uint32_t en, uint32_t a), (en, a));

// ============================================================================
// Fog and Alpha Compare
// ============================================================================

#if defined(__WIIU__)
static void SetFogHost(uint32_t t, float sz, float ez, float nz, float fz, uint32_t word);
#endif
extern "C" void GX__SetFog_801722cc(uint32_t t, float sz, float ez, float nz, float fz, uint32_t cp) {
#if defined(__WIIU__)
    GxQueue::Deferred<&SetFogHost>::Call(t, sz, ez, nz, fz, Memory::Read32(cp));
#endif
    GX_HLE_HOST_CALL(GXSetFog((GXFogType)t, sz, ez, nz, fz, DecodeGxColor(Memory::Read32(cp))));
}
#if defined(__WIIU__)
static void SetFogHost(uint32_t t, float sz, float ez, float nz, float fz, uint32_t word) {
    const GXColor color = DecodeGxColor(word);
    sWiiUFogType = t;
    sWiiUFogValues[0] = sz; sWiiUFogValues[1] = ez;
    sWiiUFogValues[2] = nz; sWiiUFogValues[3] = fz;
    sWiiUFogValues[4] = color.r / 255.0f;
    sWiiUFogValues[5] = color.g / 255.0f;
    sWiiUFogValues[6] = color.b / 255.0f;
    sWiiUFogValues[7] = color.a / 255.0f;
}
#endif
PPC_NATIVE_OVERRIDE_VOID(80101B7C, GX__SetFog_801722cc, (uint32_t t, float sz, float ez, float nz, float fz, uint32_t cp), (t, sz, ez, nz, fz, cp));

extern "C" void WiiUGetGXFog(uint32_t* type, float out[8])
{
    if (type != nullptr) *type = sWiiUFogType;
    if (out != nullptr) for (uint32_t i = 0; i < 8; ++i) out[i] = sWiiUFogValues[i];
}

extern "C" void GX__SetAlphaCompare_80172088(uint32_t c0, uint32_t r0, uint32_t op, uint32_t c1, uint32_t r1) {
    if (SpmDumpFrame()) RT_LOGF(RT_TAG_GX, "[drawdump] alphacmp %u %u %u %u %u\n", c0, r0, op, c1, r1);
    g_alphaCompareValid = true;
#if defined(__WIIU__)
    sWiiUAlphaCompare[0] = c0;
    sWiiUAlphaCompare[1] = r0;
    sWiiUAlphaCompare[2] = op;
    sWiiUAlphaCompare[3] = c1;
    sWiiUAlphaCompare[4] = r1;
#endif
#if defined(__WIIU__)
    constexpr bool s_alphaExperiment = false;  // no desktop filesystem probes under Cafe
#else
    static const bool s_alphaExperiment = std::filesystem::exists("alphatest_off.txt");  // SPM bring-up experiment
#endif
    if (s_alphaExperiment && c0 == 6 && r0 == 128) { c0 = 7; op = 1; c1 = 7; }
    GX_HLE_HOST_CALL(GXSetAlphaCompare((GXCompare)c0, (u8)r0, (GXAlphaOp)op, (GXCompare)c1, (u8)r1));
}
PPC_NATIVE_OVERRIDE_VOID(80001178, GX__SetAlphaCompare_80172088, (uint32_t c0, uint32_t r0, uint32_t op, uint32_t c1, uint32_t r1), (c0, r0, op, c1, r1));

extern "C" void GX__SetZTexture_801720c0(uint32_t op, uint32_t f, uint32_t b) { GX_HLE_HOST_CALL(GXSetZTexture((GXZTexOp)op, (GXTexFmt)f, b)); }
PPC_NATIVE_OVERRIDE_VOID(8000117c, GX__SetZTexture_801720c0, (uint32_t op, uint32_t f, uint32_t b), (op, f, b));

// ============================================================================
// Culling and Clipping
// ============================================================================

bool SpmAuroraDlRecording();
extern "C" void GX__SetCullMode_8016f3b8(uint32_t m) {
#if defined(__WIIU__)
    sWiiUCullMode = m <= GX_CULL_ALL ? m : GX_CULL_BACK;
#endif
    if (SpmDumpFrame()) RT_LOGF(RT_TAG_GX, "[drawdump] cull %u\n", m);
    { static int n = 0; const CpuContext* x = TryGetCpuContext();
      const uint32_t lr = x ? x->lr : 0;  // mapdrv/mobjdrv live around 0x80080000-0x8008C000
      if (lr >= 0x80080000u && lr < 0x8008C000u && n++ < 4000) RT_LOGF(RT_TAG_GX, "[spmcull] mode %u lr %08X\n", m, lr); }
    { static int k = 0; if (SpmAuroraDlRecording() && k++ < 6000) RT_LOGF(RT_TAG_GX, "[spmrec] cull %u\n", m); }
    GX_HLE_HOST_CALL(GXSetCullMode(static_cast<GXCullMode>(m)));
}
PPC_NATIVE_OVERRIDE_VOID(80001180, GX__SetCullMode_8016f3b8, (uint32_t m), (m));

extern "C" void WiiUGetGXCullMode(uint32_t* out)
{
    if (out != nullptr) *out = sWiiUCullMode;
}

extern "C" void GX__SetCoPlanar_8016f3e0(uint32_t en) { GX_HLE_HOST_CALL(GXSetCoPlanar((GXBool)en)); }
PPC_NATIVE_OVERRIDE_VOID(80001184, GX__SetCoPlanar_8016f3e0, (uint32_t en), (en));

extern "C" void GX__SetClipMode_8017351c(uint32_t m) { GX_HLE_HOST_CALL(GXSetClipMode((GXClipMode)m)); }
extern "C" void GX__SetClipMode_8017351c_GxQ(uint32_t m) { GxQueue::Deferred<&GX__SetClipMode_8017351c>::Call(m); }
PPC_NATIVE_OVERRIDE_VOID(80102af8, GX__SetClipMode_8017351c_GxQ, (uint32_t m), (m));

