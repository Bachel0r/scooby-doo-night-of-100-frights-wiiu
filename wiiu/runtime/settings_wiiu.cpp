// "HD Textures" and "FXAA" in the game's own options pages (main menu MNU3, pause menu MNU4), and today's date there.
//
// The rows are copies of rows the game already has. When a scene is set up the game counts its assets by type and
// fetches them one by one (0x8003FE9C, 0x8003FD6C): the copies are handed out after the real ones, so they are ordinary
// menu items to the game, with its font, highlight, cursor and sounds. Nothing on the disc is changed; if a menu is not
// what is expected, it is left alone. The choices are kept in settings.txt beside the game, written only when changed.
#include "game_data_path.h"
#include "abi_bridge.h"
#include "memory.h"
#include "ppc_runtime.h"

#include <coreinit/time.h>

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <initializer_list>
#include <iterator>
#include <string>
#include <vector>

bool WiiUDebugFlag(const char* name);
void WiiUNativeLog(const char* format, ...);

extern "C" void func_8003FE9C_game(CpuContext* ctx);  // number of assets of a type
extern "C" void func_8003FD6C_game(CpuContext* ctx);  // asset of a type by index (type, index, size out)
extern "C" void func_8003FF84_game(CpuContext* ctx);  // asset by ID (ID, size out)
extern "C" void func_8002FDB0(CpuContext* ctx);       // allocate (heap, size)
extern "C" void func_80108B70_game(CpuContext* ctx);  // OSTicksToCalendarTime
extern "C" void func_8001639C_game(CpuContext* ctx);  // the time as text
extern "C" void func_80016504_game(CpuContext* ctx);  // the date as text

extern "C" volatile uint32_t g_wiiuHdOn, g_wiiuFxaaOn;  // read by the render thread (gx2_renderer.cpp)
volatile uint32_t g_wiiuHdOn = 1, g_wiiuFxaaOn = 1;

namespace {

// Installed: in the title's save area. As a WUHB: beside the game.
const char* Path()
{
    if (!WiiUInstalled()) return "/vol/external01/wiiu/apps/scooby_refrightened_wiiu/settings.txt";
    WiiUSaveAreaReady();
    return "/vol/save/common/settings.txt";
}
constexpr uint32_t Tag(const char (&t)[5]) { return uint32_t(uint8_t(t[0])) << 24 | uint32_t(uint8_t(t[1])) << 16 | uint32_t(uint8_t(t[2])) << 8 | uint8_t(t[3]); }

void Load()
{
    static bool loaded = false;
    if (loaded) return;
    loaded = true;
    if (std::FILE* file = std::fopen(Path(), "r")) {
        char line[64];
        while (std::fgets(line, sizeof(line), file) != nullptr) {
            unsigned on = 1;
            if (std::sscanf(line, "hd_textures=%u", &on) == 1) g_wiiuHdOn = on != 0;
            else if (std::sscanf(line, "fxaa=%u", &on) == 1) g_wiiuFxaaOn = on != 0;
        }
        std::fclose(file);
    }
    if (WiiUDebugFlag("no_hd")) g_wiiuHdOn = 0;
    if (WiiUDebugFlag("no_fxaa")) g_wiiuFxaaOn = 0;
    WiiUNativeLog("settings: HD textures %s, FXAA %s", g_wiiuHdOn ? "on" : "off", g_wiiuFxaaOn ? "on" : "off");
}

void Save()
{
    std::FILE* file = std::fopen(Path(), "w");
    if (file == nullptr) { WiiUNativeLog("settings: could not be saved"); return; }
    std::fprintf(file, "hd_textures=%u\nfxaa=%u\n", unsigned(g_wiiuHdOn), unsigned(g_wiiuFxaaOn));
    std::fclose(file);
    if (WiiUInstalled()) WiiUSaveAreaCommit();
}

// ---- The extra menu items -------------------------------------------------------------------------------------------
constexpr uint32_t kNew = 0x5CAF0000u;  // IDs of the copies: kNew | setting << 8 | what it is
enum : uint32_t { kHd = 0, kFxaa = 1 };
enum : uint32_t { kRow = 1, kValue = 2, kCursor = 3, kGroup = 4, kOn = 5, kOff = 6, kRowText = 7, kValueText = 8 };
constexpr uint32_t kMain = 0, kPause = 0x80;  // added for the pause menu's
constexpr uint32_t Id(uint32_t setting, uint32_t what, uint32_t menu) { return kNew | setting << 8 | what | menu; }

struct Extra { uint32_t type, id, address, size; };
struct Replaced { uint32_t id, address, size; };
struct Count { uint32_t type, real; };
std::vector<Extra> g_extra;        // the copies, in order
std::vector<Replaced> g_replaced;  // the game's own items that got another link or member
std::vector<Count> g_counts;
uint32_t g_room = 0, g_roomEnd = 0;

uint32_t CountReal(CpuContext* ctx, uint32_t type)
{
    CpuContext call = *ctx;
    call.gpr[1] -= 0x20;
    call.gpr[3] = type;
    func_8003FE9C_game(&call);
    return call.gpr[3];
}

using Blob = std::vector<uint8_t>;
uint32_t Get32(const Blob& b, size_t at) { return uint32_t(b[at]) << 24 | uint32_t(b[at + 1]) << 16 | uint32_t(b[at + 2]) << 8 | b[at + 3]; }
void Put16(Blob& b, size_t at, uint32_t v) { b[at] = uint8_t(v >> 8); b[at + 1] = uint8_t(v); }
void Put32(Blob& b, size_t at, uint32_t v) { Put16(b, at, v >> 16); Put16(b, at + 2, v & 0xFFFFu); }
void PutFloat(Blob& b, size_t at, float f) { uint32_t v; std::memcpy(&v, &f, 4); Put32(b, at, v); }

struct Found { uint32_t address = 0, size = 0; };
Found Find(CpuContext* ctx, uint32_t id)
{
    CpuContext call = *ctx;
    call.gpr[1] -= 0x20;
    const uint32_t size = call.gpr[1] + 8;
    Memory::Write32(size, 0);
    call.gpr[3] = id;
    call.gpr[4] = size;
    func_8003FF84_game(&call);
    return {call.gpr[3], Memory::Read32(size)};
}

// A copy of an asset; empty when it isn't there or isn't of the expected size.
Blob Copy(CpuContext* ctx, uint32_t id, uint32_t size)
{
    const Found f = Find(ctx, id);
    if (f.address == 0 || f.size != size || !Memory::Contains(f.address, size) || Memory::Read32(f.address) != id) return {};
    const auto* p = static_cast<const uint8_t*>(Memory::GetPointer(f.address, size));
    return Blob(p, p + size);
}

uint32_t Place(const Blob& b)
{
    const uint32_t size = (uint32_t(b.size()) + 15u) & ~15u;
    if (g_room == 0 || g_room + size > g_roomEnd) return 0;
    const uint32_t at = g_room;
    std::memcpy(Memory::GetPointer(at, b.size()), b.data(), b.size());
    g_room += size;
    return at;
}

struct Link { uint32_t on, send, to; };
void AddLinks(Blob& b, std::initializer_list<Link> links)
{
    for (const Link& l : links) {
        const size_t at = b.size();
        b.resize(at + 32u, 0);
        Put16(b, at, l.on); Put16(b, at + 2, l.send); Put32(b, at + 4, l.to);
        ++b[5];
    }
}
// Takes the links that answer the given events away; the links are the last 32 * count bytes.
void DropLinks(Blob& b, std::initializer_list<uint32_t> events)
{
    const uint32_t count = b[5];
    size_t at = b.size() - 32u * count;
    for (uint32_t i = 0; i < count; ++i) {
        const uint32_t on = Get32(b, at) >> 16;
        bool drop = false;
        for (const uint32_t e : events) drop = drop || e == on;
        if (drop) { b.erase(b.begin() + at, b.begin() + at + 32); --b[5]; } else at += 32;
    }
}
void Rename(Blob& b, std::initializer_list<std::pair<uint32_t, uint32_t>> names)
{
    for (size_t at = 0; at + 4 <= b.size(); at += 4)
        for (const auto& [from, to] : names) if (Get32(b, at) == from) { Put32(b, at, to); break; }
}

bool Add(uint32_t type, const Blob& b, uint32_t id)
{
    const uint32_t at = Place(b);
    if (at == 0) return false;
    g_extra.push_back({type, id, at, uint32_t(b.size())});
    return true;
}
bool Replace(const Blob& b, uint32_t id)
{
    const uint32_t at = Place(b);
    if (at == 0) return false;
    g_replaced.push_back({id, at, uint32_t(b.size())});
    return true;
}
constexpr uint32_t kTextRoom = 32;
bool AddText(uint32_t id, const char* text)
{
    Blob b(kTextRoom, 0);
    Put32(b, 0, uint32_t(std::strlen(text)));
    std::strncpy(reinterpret_cast<char*>(b.data()) + 4, text, kTextRoom - 5);
    return Add(Tag("TEXT"), b, id);
}

const char* Label(uint32_t setting) { return setting == kHd ? "HD Textures" : "FXAA"; }
bool IsOn(uint32_t setting) { return (setting == kHd ? g_wiiuHdOn : g_wiiuFxaaOn) != 0; }

// The texts are read every frame, so changing them here is enough.
void ShowValues()
{
    for (const Extra& e : g_extra) {
        if (e.type != Tag("TEXT")) continue;
        const uint32_t setting = (e.id >> 8) & 1u, what = e.id & 0x7Fu;
        char text[kTextRoom - 4] = {};
        if ((e.id & kPause) == 0) std::snprintf(text, sizeof(text), "%s: %s", Label(setting), IsOn(setting) ? "On" : "Off");
        else if (what == kValueText) std::snprintf(text, sizeof(text), "%s", IsOn(setting) ? "On" : "Off");
        else continue;
        Memory::Write32(e.address, uint32_t(std::strlen(text)));
        std::memcpy(Memory::GetPointer(e.address + 4u, sizeof(text)), text, sizeof(text));
    }
}

void SetY(uint32_t address, float y) { Memory::WriteFloat32(address + 32u, y); }

// Main menu > Options. Rows: name, its cursor picture and that one's two blink timers.
bool BuildMain(CpuContext* ctx)
{
    constexpr uint32_t kSfx = 0x41F6FF46, kSfxText = 0xBC9068D6, kSfxCursor = 0x380BE119, kSfxGroup = 0x72C16CBE,
                       kSfxOn = 0xC2BE2BA9, kSfxOff = 0x6855D6FF, kOptions = 0x2573336C, kConfirm = 0x333C1F32;
    struct Moved { uint32_t item, cursor; float y; };
    // Six rows and the date where there were four: a little closer together.
    constexpr Moved kRows[4] = {{0xF7B264FC, 0xA13417C3, 92}, {0x6855A343, 0x417297B0, 132}, {0x8F2D6816, 0, 172}, {kSfx, kSfxCursor, 212}};
    constexpr float kNewY[2] = {252, 292};

    Blob sfx = Copy(ctx, kSfx, 636), cursor = Copy(ctx, kSfxCursor, 124), group = Copy(ctx, kSfxGroup, 20),
         on = Copy(ctx, kSfxOn, 108), off = Copy(ctx, kSfxOff, 108), options = Copy(ctx, kOptions, 36);
    if (sfx.empty() || cursor.empty() || group.empty() || on.empty() || off.empty() || options.empty() ||
        sfx[5] != 15 || Get32(sfx, 128) != kSfxText || options[9] != 6) return false;

    bool ok = true;
    for (uint32_t s = 0; s < 2; ++s) {
        const uint32_t row = Id(s, kRow, kMain);
        const auto rename = [&](Blob b) {
            Rename(b, {{kSfx, row}, {kSfxText, Id(s, kRowText, kMain)}, {kSfxCursor, Id(s, kCursor, kMain)},
                       {kSfxGroup, Id(s, kGroup, kMain)}, {kSfxOn, Id(s, kOn, kMain)}, {kSfxOff, Id(s, kOff, kMain)}});
            return b;
        };
        Blob item = sfx;
        DropLinks(item, {63, 73, 74});
        item = rename(item);
        AddLinks(item, {{73, 80, row}, {73, 79, s == 0 ? kSfx : Id(0, kRow, kMain)},
                        {63, 24, kConfirm}, {75, 24, kConfirm}, {76, 24, kConfirm}});
        if (s == 0) AddLinks(item, {{74, 80, row}, {74, 79, Id(1, kRow, kMain)}});
        PutFloat(item, 32, kNewY[s]);
        Blob arrow = rename(cursor);
        PutFloat(arrow, 32, kNewY[s] + 2.0f);
        ok = ok && Add(Tag("UIFT"), item, row) && Add(Tag("UI  "), arrow, Id(s, kCursor, kMain)) &&
             Add(Tag("GRUP"), rename(group), Id(s, kGroup, kMain)) && Add(Tag("TIMR"), rename(on), Id(s, kOn, kMain)) &&
             Add(Tag("TIMR"), rename(off), Id(s, kOff, kMain)) && AddText(Id(s, kRowText, kMain), Label(s));
    }
    AddLinks(sfx, {{74, 80, kSfx}, {74, 79, Id(0, kRow, kMain)}});
    PutFloat(sfx, 32, kRows[3].y);
    Put16(options, 8, 8);
    options.resize(44, 0);
    Put32(options, 36, Id(0, kRow, kMain));
    Put32(options, 40, Id(1, kRow, kMain));
    if (!ok || !Replace(sfx, kSfx) || !Replace(options, kOptions)) return false;

    // The music row's cursor is found through its row's links (focus off hides it: event 80, message 4).
    for (const Moved& m : kRows) {
        const Found item = Find(ctx, m.item);
        if (item.address == 0) continue;
        SetY(item.address, m.y);
        uint32_t arrow = m.cursor;
        const uint32_t links = Memory::Read8(item.address + 5u), first = item.address + item.size - 32u * links;
        for (uint32_t i = 0; i < links && arrow == 0; ++i)
            if (Memory::Read32(first + 32u * i) == (80u << 16 | 4u)) arrow = Memory::Read32(first + 32u * i + 4u);
        const Found a = Find(ctx, arrow);
        if (a.address != 0) SetY(a.address, m.y + 2.0f);
    }
    return true;
}

// Pause > Options: names on the left, values on the right, changed with left and right.
bool BuildPause(CpuContext* ctx)
{
    constexpr uint32_t kVib = 0xC65C6B25, kVibText = 0xF42B1465, kVibOn = 0x21218A42, kVibOnText = 0xFB60B4DB, kVibGroup = 0xF6D8EF70,
                       kClick = 0x2A50836F;
    constexpr float kNewY[2] = {290, 330};
    Blob vib = Copy(ctx, kVib, 668), value = Copy(ctx, kVibOn, 156), group = Copy(ctx, kVibGroup, 56);
    if (vib.empty() || value.empty() || group.empty() || vib[5] != 16 || Get32(vib, 128) != kVibText || Get32(value, 128) != kVibOnText ||
        value[5] != 0 || group[9] != 3) return false;

    bool ok = true;
    for (uint32_t s = 0; s < 2; ++s) {
        const uint32_t row = Id(s, kRow, kPause), shown = Id(s, kValue, kPause);
        Blob item = vib;
        DropLinks(item, {73, 75, 76, 79, 80});
        Rename(item, {{kVib, row}, {kVibText, Id(s, kRowText, kPause)}});
        AddLinks(item, {{73, 80, row}, {73, 79, s == 0 ? kVib : Id(0, kRow, kPause)}, {75, 24, kClick}, {76, 24, kClick}, {63, 24, kClick},
                        {79, 24, 0xE15D5D9F}, {79, 79, shown}, {80, 80, shown}});
        if (s == 0) AddLinks(item, {{74, 80, row}, {74, 79, Id(1, kRow, kPause)}});
        PutFloat(item, 32, kNewY[s]);
        Blob right = value;
        Rename(right, {{kVibOn, shown}, {kVibOnText, Id(s, kValueText, kPause)}});
        PutFloat(right, 32, kNewY[s]);
        ok = ok && Add(Tag("UIFT"), item, row) && Add(Tag("UIFT"), right, shown) &&
             AddText(Id(s, kRowText, kPause), Label(s)) && AddText(Id(s, kValueText, kPause), "On");
    }
    AddLinks(vib, {{74, 80, kVib}, {74, 79, Id(0, kRow, kPause)}});
    Put16(group, 8, 7);
    uint8_t members[16];
    for (uint32_t i = 0; i < 4; ++i) {
        const uint32_t id = Id(i / 2, i % 2 == 0 ? kRow : kValue, kPause);
        for (uint32_t k = 0; k < 4; ++k) members[i * 4 + k] = uint8_t(id >> (24 - 8 * k));
    }
    group.insert(group.begin() + 24, members, members + 16);  // after its three members, before its links
    return ok && Replace(vib, kVib) && Replace(group, kVibGroup);
}

// A new scene: its files are in memory, nothing has been counted yet.
void Rebuild(CpuContext* ctx)
{
    Load();
    g_extra.clear();
    g_replaced.clear();
    g_counts.clear();
    g_room = g_roomEnd = 0;
    const bool main = Find(ctx, 0x2573336C).address != 0, pause = Find(ctx, 0xF6D8EF70).address != 0;
    if (!main && !pause) return;
    constexpr uint32_t kRoom = 7168;
    CpuContext call = *ctx;
    call.gpr[1] -= 0x20;
    call.gpr[3] = Memory::Read32(ctx->gpr[13] - 31024);
    call.gpr[4] = kRoom;
    func_8002FDB0(&call);
    if (call.gpr[3] == 0 || !Memory::Contains(call.gpr[3], kRoom)) { WiiUNativeLog("settings: no room for the menu rows"); return; }
    g_room = call.gpr[3];
    g_roomEnd = g_room + kRoom;
    const auto build = [&](bool (*one)(CpuContext*)) {
        const size_t extra = g_extra.size(), replaced = g_replaced.size();
        if (one(ctx)) return true;
        g_extra.resize(extra);
        g_replaced.resize(replaced);
        return false;
    };
    const bool mainOk = main && build(BuildMain), pauseOk = pause && build(BuildPause);
    for (const uint32_t type : {Tag("UI  "), Tag("UIFT"), Tag("GRUP"), Tag("TIMR")}) g_counts.push_back({type, CountReal(ctx, type)});
    ShowValues();
    WiiUNativeLog("settings: rows in the main menu %s, in the pause menu %s, %u bytes left",
                  main ? mainOk ? "yes" : "NO" : "-", pause ? pauseOk ? "yes" : "NO" : "-", unsigned(g_roomEnd - g_room));
}

bool g_wantNow = false;
}  // namespace

// A menu row: change it, keep it.
extern "C" void WiiUToggleSetting(uint32_t setting)
{
    Load();
    if (setting == kHd) g_wiiuHdOn = !g_wiiuHdOn; else g_wiiuFxaaOn = !g_wiiuFxaaOn;
    ShowValues();
    WiiUNativeLog("settings: %s %s", Label(setting), IsOn(setting) ? "on" : "off");
    Save();
}

// Every frame for the item in focus, with this frame's presses (WiiUTextBoxPress).
extern "C" void WiiUSettingsPress(uint32_t box, uint32_t pressed)
{
    const uint32_t id = Memory::Read32(box);
    if ((id & 0xFFFF0000u) != kNew || (id & 0x7Fu) != kRow) return;
    if ((pressed & (0x10000u | 0x20u | 0x80u)) != 0) WiiUToggleSetting((id >> 8) & 1u);  // A, right, left
}

extern "C" void func_8003FE9C(CpuContext* ctx)
{
    const uint32_t type = ctx->gpr[3];
    func_8003FE9C_game(ctx);
    for (const Extra& e : g_extra) if (e.type == type && type != Tag("TEXT")) ++ctx->gpr[3];
}

extern "C" void func_8003FD6C(CpuContext* ctx)
{
    const uint32_t type = ctx->gpr[3], index = ctx->gpr[4], size = ctx->gpr[5];
    if (type == Tag("PICK") && index == 0) Rebuild(ctx);  // the first thing a scene asks for
    for (const Count& c : g_counts) {
        if (c.type != type || index < c.real) continue;
        uint32_t left = index - c.real;
        for (const Extra& e : g_extra) {
            if (e.type != type || left-- != 0) continue;
            if (size != 0) Memory::Write32(size, e.size);
            ctx->gpr[3] = e.address;
            return;
        }
    }
    func_8003FD6C_game(ctx);
    if (g_replaced.empty() || (type != Tag("UIFT") && type != Tag("GRUP")) || !Memory::Contains(ctx->gpr[3], 4)) return;
    const uint32_t id = Memory::Read32(ctx->gpr[3]);
    for (const Replaced& r : g_replaced) {
        if (r.id != id) continue;
        if (size != 0) Memory::Write32(size, r.size);
        ctx->gpr[3] = r.address;
        return;
    }
}

// The hints that name the shoulder buttons, for the buttons player 1's controller has while playing (WiiUGameButtons,
// controller_input.cpp). A, B, X and Y are pictures in the texts and change with the font.
extern "C" volatile uint32_t g_wiiuIconLayout;
namespace {
struct Hint { uint32_t id; const char *find, *wiiu, *remote; };  // no new text may be longer than the old one
constexpr Hint kHints[] = {
    {0x48262228, "Z Button and L Button at the same time", "L Button", "right side of the + Control Pad"},  // soap bubble
    {0x4C89B89F, "Z Button and R Button at the same time", "R Button", "C Button"},  // sneak
    {0x5F258C38, "Z Button and R Button at the same time", "R Button", "C Button"},
    {0x512041B4, "Z Button and R Button at the same time", "R Button", "C Button"},
    {0xD636BC18, "Z + R Button", "R Button", "C Button"},
    {0xC8A43B04, "the R Button", "ZR", "the Z Button"},  // run
};

// The text is changed where it lies, always from what came off the disc.
void FitHint(size_t i, uint32_t address)
{
    static std::string original[std::size(kHints)];
    static uint32_t where[std::size(kHints)] = {}, shown[std::size(kHints)] = {};
    const Hint& h = kHints[i];
    if (!Memory::Contains(address, 4)) return;
    const uint32_t length = Memory::Read32(address);
    if (length > 400u || !Memory::Contains(address, length + 5u)) return;
    char* text = reinterpret_cast<char*>(Memory::GetPointer(address + 4u, length + 1u));
    const std::string now(text, strnlen(text, length));
    if (now.find(h.find) != std::string::npos) {
        original[i] = now;
        where[i] = address;
        shown[i] = 0;
    }
    const uint32_t layout = g_wiiuIconLayout, kind = layout == 0u ? 0u : layout <= 2u ? 1u : 2u;
    if (original[i].empty() || where[i] != address || shown[i] == kind) return;
    std::string next = original[i];
    if (kind != 0u) next.replace(next.find(h.find), std::strlen(h.find), kind == 1u ? h.wiiu : h.remote);
    if (next.size() > original[i].size()) return;
    Memory::Write32(address, uint32_t(next.size()));
    std::memcpy(Memory::GetPointer(address + 4u, uint32_t(next.size()) + 1u), next.c_str(), next.size() + 1u);
    shown[i] = kind;
    WiiUNativeLog("settings: hint %08X: %s", h.id, next.c_str());
}

// hint_test.flag: every hint for every kind of controller, on copies (the log shows them).
void TestHints()
{
    static bool done = false;
    if (done || g_roomEnd - g_room < 256u) return;
    done = true;
    if (!WiiUDebugFlag("hint_test")) return;
    const uint32_t layout = g_wiiuIconLayout;
    for (size_t i = 0; i < std::size(kHints); ++i) {
        const std::string text = std::string("before ") + kHints[i].find + " after";
        Memory::Write32(g_room, uint32_t(text.size()));
        std::memcpy(Memory::GetPointer(g_room + 4u, uint32_t(text.size()) + 1u), text.c_str(), text.size() + 1u);
        for (const uint32_t as : {0u, 2u, 4u, 2u, 0u}) { g_wiiuIconLayout = as; FitHint(i, g_room); }
        WiiUNativeLog("settings: hint test %u: %s", unsigned(i),
                      text == reinterpret_cast<const char*>(Memory::GetPointer(g_room + 4u, 1u)) ? "back as it was" : "WRONG");
    }
    g_wiiuIconLayout = layout;
}
}  // namespace

uint32_t WiiUNoticeText(uint32_t id);  // notice_wiiu.cpp
extern "C" void func_8003FF84(CpuContext* ctx)
{
    const uint32_t id = ctx->gpr[3], size = ctx->gpr[4];
    if (const uint32_t text = WiiUNoticeText(id)) { ctx->gpr[3] = text; return; }
    if ((id & 0xFFFF0000u) == kNew) {
        for (const Extra& e : g_extra) {
            if (e.id != id) continue;
            if (size != 0) Memory::Write32(size, e.size);
            ctx->gpr[3] = e.address;
            return;
        }
    }
    func_8003FF84_game(ctx);
    TestHints();
    for (size_t i = 0; i < std::size(kHints); ++i) if (kHints[i].id == id) FitHint(i, ctx->gpr[3]);
}

// ---- The date and time in the options -------------------------------------------------------------------------------
// The game's clock starts at 1 January 2000 when it is turned on. Only these two texts ask for the time now; the save
// files' dates go through the same conversion and are right already.
extern "C" void func_80108B70(CpuContext* ctx)
{
    const uint32_t out = ctx->gpr[5];
    func_80108B70_game(ctx);
    if (!g_wantNow || !Memory::Contains(out, 40)) return;
    OSCalendarTime now{};
    OSTicksToCalendarTime(OSGetTime(), &now);
    const int32_t fields[10] = {now.tm_sec, now.tm_min, now.tm_hour, now.tm_mday, now.tm_mon, now.tm_year, now.tm_wday, now.tm_yday,
                                now.tm_msec, now.tm_usec};
    for (uint32_t i = 0; i < 10; ++i) Memory::Write32(out + 4 * i, uint32_t(fields[i]));
}
extern "C" void func_8001639C(CpuContext* ctx) { g_wantNow = true; func_8001639C_game(ctx); g_wantNow = false; }
extern "C" void func_80016504(CpuContext* ctx) { g_wantNow = true; func_80016504_game(ctx); g_wantNow = false; }
