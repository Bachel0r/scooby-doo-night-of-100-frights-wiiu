// The boxes that make the game wait for a controller (controller_input.cpp asks for them). They are drawn by the game's
// own text item function right after its menus, with its lettering and the pause menu's colours. The controller
// pictures on top come from the renderer (DrawNotice, gx2_renderer.cpp).
#include "abi_bridge.h"
#include "memory.h"
#include "ppc_runtime.h"

#include <cstdint>
#include <cstring>

extern "C" void func_800D3B48_game(CpuContext* ctx);  // draws all menu items
extern "C" void func_800D43DC(CpuContext* ctx);       // draws one text item

bool WiiUDebugFlag(const char* name);
extern "C" volatile uint32_t g_wiiuNotice, g_wiiuNoticeDrawn;
volatile uint32_t g_wiiuNotice = 0;       // 0 none, 1 connect the Nunchuk, 2 controller lost
volatile uint32_t g_wiiuNoticeDrawn = 0;  // times the game has drawn it

namespace {
constexpr uint32_t kTextId = 0x5CAE0001u;
constexpr uint32_t kYellow = 0xFFE600FFu, kCyan = 0x00E1E1FFu;
uint32_t g_text = 0;  // while an item is being drawn: where its text is

struct Item { float x, y; uint16_t w, h; uint32_t back, colour; uint16_t cw, ch, step; const char* text; };

void Draw(CpuContext* ctx, const Item& item)
{
    CpuContext call = *ctx;
    call.gpr[1] = (ctx->gpr[1] - 0x240u) & ~31u;
    const uint32_t ent = call.gpr[1] + 0x20u, asset = ent + 0x100u, text = asset + 0xA0u;
    std::memset(Memory::GetPointer(ent, 0x200u), 0, 0x200u);
    Memory::Write8(ent + 4u, 33);
    Memory::Write8(ent + 20u, 1);        // visible
    Memory::Write16(ent + 6u, 8);
    Memory::Write32(ent + 236u, asset);
    Memory::Write32(ent + 248u, asset);
    Memory::Write32(ent + 240u, 6u);     // shown, at full strength
    Memory::Write16(ent + 252u, uint16_t(0x04u | (item.back != 0u ? 0x08u : 0u)));  // centred, with a background
    Memory::WriteFloat32(asset + 28u, item.x);
    Memory::WriteFloat32(asset + 32u, item.y);
    Memory::Write16(asset + 84u, item.w);
    Memory::Write16(asset + 86u, item.h);
    Memory::Write32(asset + 128u, kTextId);
    Memory::Write32(asset + 132u, item.back);
    Memory::Write32(asset + 136u, item.colour);
    for (uint32_t i = 0; i < 4; ++i) Memory::Write16(asset + 140u + 2u * i, 2);
    Memory::Write16(asset + 148u, item.step);
    Memory::Write16(asset + 150u, item.ch);
    Memory::Write16(asset + 152u, item.cw);
    Memory::Write16(asset + 154u, item.ch);
    const uint32_t length = uint32_t(std::strlen(item.text));
    Memory::Write32(text, length);
    std::memcpy(Memory::GetPointer(text + 4u, length + 1u), item.text, length + 1u);
    g_text = text;
    call.gpr[3] = ent;
    func_800D43DC(&call);
    g_text = 0;
}
}  // namespace

// The text of the item being drawn (func_8003FF84 in settings_wiiu.cpp); 0 for every other ID.
uint32_t WiiUNoticeText(uint32_t id) { return id == kTextId ? g_text : 0u; }

extern "C" void func_800D3B48(CpuContext* ctx)
{
    func_800D3B48_game(ctx);
    static const bool lettering = WiiUDebugFlag("lettering_shot");  // for wiiu/tools/make-screens.py
    if (lettering) {
        Draw(ctx, {0, 0, 640, 480, 0x000000FFu, 0xFFFFFFFFu, 18, 24, 18, " "});
        Draw(ctx, {0, 120, 640, 30, 0, 0xFFFFFFFFu, 15, 20, 12, "Touch the screen to play on the GamePad"});
        Draw(ctx, {0, 300, 640, 30, 0, 0xFFFFFFFFu, 15, 20, 12, "Touch the GamePad screen to play on the TV"});
        return;
    }
    const uint32_t notice = g_wiiuNotice;
    if (notice == 0u) return;
    Draw(ctx, {0, 0, 640, 480, 0x00000080u, kCyan, 18, 24, 18, " "});
    Draw(ctx, {76, 106, 488, 268, 0x00B4B4FFu, kCyan, 18, 24, 18, " "});  // the rim
    Draw(ctx, {80, 110, 480, 260, 0x1C1430F0u, kCyan, 18, 24, 18, " "});
    if (notice == 1u) {
        Draw(ctx, {80, 240, 480, 34, 0, kYellow, 21, 28, 18, "Connect the Nunchuk"});
        Draw(ctx, {80, 296, 480, 26, 0, kCyan, 15, 20, 12, "to the Wii Remote,"});
        Draw(ctx, {80, 324, 480, 26, 0, kCyan, 15, 20, 12, "or use another controller"});
    } else {
        Draw(ctx, {80, 240, 480, 34, 0, kYellow, 21, 28, 18, "Controller disconnected"});
        Draw(ctx, {80, 296, 480, 26, 0, kCyan, 15, 20, 12, "Press a button on the controller"});
        Draw(ctx, {80, 324, 480, 26, 0, kCyan, 15, 20, 12, "you want to use"});
    }
    ++g_wiiuNoticeDrawn;
}
