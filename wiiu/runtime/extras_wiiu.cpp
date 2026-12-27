// Three things from FrightWorks (GPLv3): the hubs' holidays follow the real date, the Creeper in the courtyard window,
// and forest beside the title picture in 16:9 (title_backdrop.h).
#include "abi_bridge.h"
#include "memory.h"
#include "ppc_runtime.h"
#include "title_backdrop.h"

#include <coreinit/time.h>

#include <cstdio>

bool WiiUDebugFlag(const char* name);
void WiiUNativeLog(const char* format, ...);

extern "C" void func_80016644_game(CpuContext* ctx);  // month, 1-12
extern "C" void func_80016674_game(CpuContext* ctx);  // day of the month
extern "C" void func_800D2D28_game(CpuContext* ctx);  // registers a level's material map (r3 asset ID)
extern "C" void func_800458D4_game(CpuContext* ctx);  // reads a model (r4 ID, r5 data, r6 size, r7 size out)
extern "C" void func_8003FF84(CpuContext* ctx);       // find asset (ID, size out)
extern "C" void func_8002FDB0(CpuContext* ctx);       // allocate (heap, size)

namespace {

// Only the holiday code of H001 and H002 asks for the date. The game's clock starts at 1 January 2000, so it was
// New Year's fireworks every day. holiday.txt beside the game, "MMDD", picks another day.
void Today(int& month, int& day)
{
    static int fixed = -1;
    if (fixed < 0) {
        fixed = 0;
        if (std::FILE* file = std::fopen("/vol/external01/wiiu/apps/scooby_refrightened_wiiu/holiday.txt", "r")) {
            if (std::fscanf(file, "%d", &fixed) != 1 || fixed < 101 || fixed > 1231) fixed = 0;
            std::fclose(file);
        }
    }
    if (fixed != 0) { month = fixed / 100; day = fixed % 100; return; }
    OSCalendarTime now{};
    OSTicksToCalendarTime(OSGetTime(), &now);
    month = now.tm_mon + 1;
    day = now.tm_mday;
}

struct Asset { uint32_t address = 0, size = 0; };
Asset Find(CpuContext* ctx, uint32_t id)
{
    CpuContext call = *ctx;
    call.gpr[1] -= 0x20;
    const uint32_t size = call.gpr[1] + 8;
    Memory::Write32(size, 0);
    call.gpr[3] = id;
    call.gpr[4] = size;
    func_8003FF84(&call);
    return {call.gpr[3], Memory::Read32(size)};
}

// The disc has the 18 pictures of the animation, but the courtyard's material map is empty. Every piece is checked:
// anything unexpected is left as it is.
constexpr uint32_t kMapper = 0x120B8722, kWorld = 0x09B27E09, kSurface = 0x6C86C1C1, kGroup = 0x472FDC66, kWindow = 0x36F3752C;
constexpr uint32_t kMaterial = 71, kMaterials = 76, kFrames = 18;

uint32_t At(uint32_t address) { return address != 0 && Memory::Contains(address, 4) ? Memory::Read32(address) : 0; }

bool WindowFits(CpuContext* ctx, const Asset& mapper)
{
    if (mapper.size != 8 || At(mapper.address) != kMapper || Memory::Read32(mapper.address + 4) != 0) return false;
    const uint32_t world = At(At(At(At(0x80245CF4) + 0x40)));
    if (world == 0 || Find(ctx, kWorld).address != world || At(world + 0x14) != kMaterials) return false;
    const uint32_t material = At(At(world + 0x10) + kMaterial * 4), window = Find(ctx, kWindow).address;
    if (window == 0 || At(material) != window) return false;
    const Asset surface = Find(ctx, kSurface), group = Find(ctx, kGroup);
    if (surface.size != 208 || At(surface.address) != kSurface || At(surface.address + 0x34) != 1 || At(surface.address + 0x3C) != kGroup) return false;
    if (group.size != 84 || At(group.address) != kGroup || (At(group.address + 8) >> 16) != kFrames) return false;
    for (uint32_t i = 0; i < kFrames; ++i)
        if (Find(ctx, Memory::Read32(group.address + 12 + 4 * i)).address == 0) return false;
    return true;
}
}  // namespace

extern "C" void func_80016644(CpuContext* ctx) { int m, d; Today(m, d); ctx->gpr[3] = static_cast<uint32_t>(m); }
extern "C" void func_80016674(CpuContext* ctx)
{
    int m, d;
    Today(m, d);
    WiiUNativeLog("date: %d.%d.", d, m);
    ctx->gpr[3] = static_cast<uint32_t>(d);
}

extern "C" void func_800D2D28(CpuContext* ctx)
{
    const uint32_t id = ctx->gpr[3], count = ctx->gpr[13] - 29436, slot = ctx->gpr[13] - 32296;
    if (id != kMapper || Memory::Read32(count) != 0 || !WindowFits(ctx, Find(ctx, id))) { func_800D2D28_game(ctx); return; }
    CpuContext call = *ctx;
    call.gpr[3] = Memory::Read32(ctx->gpr[13] - 31024);
    call.gpr[4] = 16;
    func_8002FDB0(&call);
    const uint32_t map = call.gpr[3];
    if (map == 0 || !Memory::Contains(map, 16)) { func_800D2D28_game(ctx); return; }
    const uint32_t words[4] = {kMapper, 1, kSurface, kMaterial};
    for (uint32_t i = 0; i < 4; ++i) Memory::Write32(map + 4 * i, words[i]);
    Memory::Write32(slot, map);
    Memory::Write32(count, 1);
    ctx->gpr[3] = map;
    WiiUNativeLog("window: the courtyard animation is back");
}

// The title's picture was made for 4:3; beside it the courtyard behind showed. Its model gets more of its own forest on
// both sides, and its texture stops at the edges instead of repeating.
extern "C" void func_800458D4(CpuContext* ctx)
{
    const uint32_t data = ctx->gpr[5], size = ctx->gpr[6];
    bool wider = false;
    if (ctx->gpr[4] == No100fTitleBackdrop::kModelId && Memory::Contains(data, size)) {
        const auto model = No100fTitleBackdrop::BuildModel(Memory::GetPointer(data, size), size);
        if (!model.empty()) {
            CpuContext call = *ctx;
            call.gpr[3] = Memory::Read32(ctx->gpr[13] - 31024);
            call.gpr[4] = static_cast<uint32_t>(model.size());
            func_8002FDB0(&call);
            const uint32_t buffer = call.gpr[3];
            if (buffer != 0 && Memory::Contains(buffer, model.size())) {
                std::memcpy(Memory::GetPointer(buffer, model.size()), model.data(), model.size());
                ctx->gpr[5] = buffer;
                ctx->gpr[6] = static_cast<uint32_t>(model.size());
                wider = true;
            }
        }
    }
    func_800458D4_game(ctx);
    if (!wider) return;
    const uint32_t geometry = At(ctx->gpr[3] + 0x18), texture = At(At(At(geometry + 0x20)));
    const uint32_t flags = At(texture + 0x50), u = (flags >> 8) & 15u;
    const bool ours = At(geometry + 0x10) == No100fTitleBackdrop::kTriangles && (u == 1u || u == 3u);
    if (ours) Memory::Write32(texture + 0x50, (flags & ~0xF00u) | 0x300u);
    WiiUNativeLog("title: forest on both sides%s", ours ? "" : " (texture edges not set)");
}
