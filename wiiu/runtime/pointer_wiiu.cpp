// Pointing at menus with a Wii Remote. The game's menu items know their place and size, and which item is above,
// below and beside them (links that answer the D-pad by moving the focus). Pointing at an item gives the item in
// focus the same D-pad presses it takes to get there, one a frame, so the game's own highlight, sounds and rules
// are used; the map's areas work the same way. A then chooses, as always.
#include "memory.h"

#include <cmath>
#include <cstdint>
#include <cstring>

#include <coreinit/time.h>

void WiiUNativeLog(const char* format, ...);

// Where the remote points on the game's 640x480 picture (controller_input.cpp); the renderer draws the pointer.
extern "C" volatile uint32_t g_wiiuPointerOn, g_wiiuPointerMenuMs;
extern "C" volatile float g_wiiuPointerX, g_wiiuPointerY;
volatile uint32_t g_wiiuPointerMenuMs = 0;  // last time a menu with a choice was up

namespace {

constexpr uint32_t kItems = 0x80248A28u;      // every UI item of the scene
constexpr uint32_t kItemCount = 0x80278280u - 29432u;
constexpr uint32_t kMaxItems = 1024;
struct Item { uint32_t ent, id; float x, y, w, h; bool visible; };
Item s_items[kMaxItems];

uint32_t ReadItems()
{
    const uint32_t n = Memory::Read32(kItemCount);
    if (n > kMaxItems) return 0;
    uint32_t found = 0;
    for (uint32_t i = 0; i < n; ++i) {
        const uint32_t e = Memory::Read32(kItems + i * 4u);
        if (!Memory::Contains(e, 0xF8u)) continue;
        const uint32_t a = Memory::Read32(e + 236u);
        if (!Memory::Contains(a, 88u)) continue;
        s_items[found++] = {e, Memory::Read32(e), Memory::ReadFloat32(a + 28u), Memory::ReadFloat32(a + 32u),
                            float(Memory::Read16(a + 84u)), float(Memory::Read16(a + 86u)),
                            (Memory::Read8(e + 20u) & 1u) != 0u && (Memory::Read32(e + 240u) & 4u) != 0u};
    }
    return found;
}

int FindItem(uint32_t n, uint32_t id)
{
    for (uint32_t i = 0; i < n; ++i) if (s_items[i].id == id) return int(i);
    return -1;
}

// Can it be reached on this page? The map's "selected" pictures are hidden until they have the focus, but the
// area's own picture is shown in the same place. Areas of the map's other pages are not.
bool OnPage(uint32_t n, int item)
{
    const Item& a = s_items[item];
    if (a.visible) return true;
    for (uint32_t i = 0; i < n; ++i) {
        const Item& b = s_items[i];
        if (b.visible && int(i) != item && std::fabs(a.x - b.x) < 1.5f && std::fabs(a.y - b.y) < 1.5f && a.w == b.w && a.h == b.h) return true;
    }
    return false;
}

} // namespace

// Called every frame for each item that has the focus and listens to the pad (WiiUTextBoxPress), before it looks at
// this frame's presses.
extern "C" void WiiUPointerMenu(uint32_t box, uint32_t pressed)
{
    static uint32_t s_goal = 0, s_lastHit = 0, s_from = 0, s_tries = 0;
    if (g_wiiuPointerOn == 0u) { s_goal = s_lastHit = 0; return; }
    const uint32_t n = ReadItems();
    int start = -1;
    for (uint32_t i = 0; i < n; ++i) if (s_items[i].ent == box) { start = int(i); break; }
    if (start < 0) return;

    // Every item the D-pad can reach from here, and the first press on the way to it.
    static int16_t queue[kMaxItems];
    static uint8_t firstPress[kMaxItems];
    std::memset(firstPress, 0, sizeof(firstPress));
    uint32_t head = 0, tail = 0;
    queue[tail++] = int16_t(start);
    while (head < tail) {
        const int at = queue[head++];
        const uint32_t e = s_items[at].ent, links = Memory::Read32(e + 8u), count = Memory::Read8(e + 5u);
        if (count == 0u || !Memory::Contains(links, count * 32u)) continue;
        for (uint32_t k = 0; k < count; ++k) {
            const uint32_t on = Memory::Read16(links + k * 32u), send = Memory::Read16(links + k * 32u + 2u);
            if (on < 73u || on > 76u || (send != 79u && send != 94u)) continue;
            const int to = FindItem(n, Memory::Read32(links + k * 32u + 4u));
            if (to < 0 || to == start || firstPress[to] != 0u || !OnPage(n, to)) continue;
            static constexpr uint8_t kPress[4] = {0x10, 0x40, 0x20, 0x80};  // up, down, right, left
            firstPress[to] = at == start ? kPress[on - 73u] : firstPress[at];
            queue[tail++] = int16_t(to);
        }
    }
    if (tail < 2u) return;  // nothing to choose between
    g_wiiuPointerMenuMs = uint32_t(OSTicksToMilliseconds(OSGetSystemTime()));

    // What does it point at? The nearest middle wins where items overlap.
    int hit = -1;
    float best = 1e9f;
    const float x = g_wiiuPointerX, y = g_wiiuPointerY;
    for (uint32_t i = 0; i < tail; ++i) {
        const Item& it = s_items[queue[i]];
        if (x < it.x - 4.0f || x > it.x + it.w + 4.0f || y < it.y - 2.0f || y > it.y + it.h + 2.0f) continue;
        const float dy = std::fabs(y - it.y - it.h * 0.5f), dx = std::fabs(x - it.x - it.w * 0.5f);
        const float d = it.w > 100.0f ? dy : dx + dy;
        if (d < best) { best = d; hit = queue[i]; }
    }
    // Only pointing at something new moves the focus: resting on an item must not fight the D-pad.
    const uint32_t hitId = hit >= 0 ? s_items[hit].id : 0u;
    if (hitId != 0u && hitId != s_lastHit) { s_goal = hitId; s_tries = 0; s_from = 0; }
    s_lastHit = hitId;
    if (pressed != 0u) { s_goal = 0; return; }
    if (s_goal == 0u) return;
    const int goal = FindItem(n, s_goal);
    if (goal < 0 || goal == start || firstPress[goal] == 0u) { s_goal = 0; return; }
    if (s_from == box) {  // the press did nothing yet: a locked area, or the menu is still opening
        if (++s_tries > 20u) { s_goal = 0; return; }
        if (s_tries % 5u != 0u) return;
    } else { s_from = box; s_tries = 0; }
    Memory::Write32(box + 244u, Memory::Read32(box + 244u) | firstPress[goal]);
    Memory::Write32(box + 240u, Memory::Read32(box + 240u) | 64u);
    static uint32_t logs = 0;
    if (logs++ < 40u) WiiUNativeLog("pointer: %.0f,%.0f on %08X, focus %08X gets press %02X (%u items)", x, y, s_goal,
                                    s_items[start].id, unsigned(firstPress[goal]), unsigned(tail));
}
