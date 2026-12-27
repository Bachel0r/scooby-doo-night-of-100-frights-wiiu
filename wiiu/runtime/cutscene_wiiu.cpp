// Live story cutscenes: plays the in-engine scenes of the PS2/Xbox version where the GameCube plays a Bink movie.
//
// From FrightWorks-no100f (GPL-3.0), wiicompiled/runtime/src/hle/no100f_cutscene.cpp, which worked out the hooks and the
// drawing. The game kept every cutscene manager and the soundtracks; the scenes come from the player's own disc as
// cutscenes/<asset id>.csn beside the game. Without a file for a scene (or when one cannot be used) the movie plays.
//
// Wii U: a scene is up to 83 MB, so only its header and models are read at the start and a thread reads the time
// chunks (about a second each, at most 0.7 MB) ahead of the clock. The game's functions are renamed func_X_game by
// patch_no100f_shards.sh, and the func_X below take their place for every caller. no_live_scenes.flag: movies only.
#include "game_data_path.h"
#include "abi_bridge.h"
#include "memory.h"
#include "cutscene_csn.h"
#include "native_log.h"

#include <coreinit/mutex.h>
#include <coreinit/thread.h>
#include <coreinit/time.h>

#include <strings.h>
#include <cstdio>
#include <initializer_list>
#include <memory>

bool WiiUDebugFlag(const char* name);
extern "C" void WiiUEndsAtExit(OSThread* thread);  // native_game_main.cpp
extern "C" volatile uint32_t g_wiiuQuitting;
extern "C" volatile uint32_t g_wiiuInBackground;

#define GAME(address) extern "C" void func_##address(CpuContext* ctx);
#define HOOKED(address) extern "C" void func_##address##_game(CpuContext* ctx);
HOOKED(80046054)  // cutscene manager event (r4 manager, r5 event)
HOOKED(80045F08)  // cutscene manager update (r3 manager, f1 step)
HOOKED(800ABBA4)  // movie player
HOOKED(8001E9DC)  // camera update (r3 camera)
HOOKED(8006CA9C)  // projectile render: where the PS2 drew its scenes
HOOKED(80014A20)  // shadow render: the see-through parts come after it
HOOKED(800CFD14)  // scene exit
HOOKED(800CEF98)  // scene reset
HOOKED(80104724)  // OSAllocFromHeap (heap, size)
HOOKED(80104820)  // OSFreeToHeap (heap, block)
GAME(8000E978) GAME(8000E910) GAME(8000E89C) GAME(8000E828)  // model: load, unload, next atomic, bone count
GAME(8000E39C) GAME(8000EBA4) GAME(8000E4C0) GAME(8002D3A0)  // render, morph render, bone matrices, quaternion to matrix
GAME(80007400) GAME(80007394) GAME(800072F4)                 // camera position, field of view, clip planes
GAME(8003D074) GAME(8003CDEC) GAME(8003D318)                 // sound play, stop, stop all
GAME(80048B2C) GAME(80048BE0) GAME(8003FF84)                 // event (from, to, event), event (to, event), find asset
GAME(80160B10) GAME(8002FD90) GAME(8002FD70) GAME(800C4A54)  // render state, allocate, free, emitter by ID
GAME(8010491C)                                               // OSCreateHeap

extern uint32_t g_wiiuMorphValues;

namespace {
using namespace Csn;

constexpr uint32_t kGlobals = 0x80245190, kCutsceneManager = kGlobals + 0x860, kPlayer = kGlobals + 0x1F8;
constexpr uint32_t kCameraMatrix = kGlobals + 0xC0, kCameraFov = kGlobals + 0x110, kPad0 = kGlobals + 0x1F0;
constexpr uint32_t kSkippable = 0x80270AB0, kMovieCallReturn = 0x8004613C;
constexpr uint32_t kSkipButtons = 0x70000;  // A, X or Y (the Wii U's B, A and Y during play)
constexpr float kSkipAfter = 4.0f;
constexpr uint32_t kMaxBones = 64, kMatrixBytes = 64;
constexpr uint32_t kUserDataOffset = 0x80278280 - 0x6D20;
constexpr uint32_t kEventReset = 0x0A, kEventPlay = 0x18, kEventStart = 0xBE, kPlayerControlOff = 8, kPlayerInvisible = 4;
constexpr uint32_t kCullMode = 0x14, kCullNone = 1, kCullBack = 2;
constexpr uint32_t kHeapTable = 0x80271308, kOsHeap = 0x80270788, kOwnBase = 0x92000000, kOwnSize = 0x01000000;

struct ClipWindow { uint32_t csn, frame0, frame1; float nearClip, farClip; };
constexpr ClipWindow kClipWindows[] = {
    {0xA1F375F2, 0, 1391, 1.0f, 200.0f}, {0xA1F375F3, 2287, 2400, 2.0f, 200.0f},
    {0xA1F375F4, 0, 4000, 1.0f, 200.0f}, {0xA1F375F8, 0, 5000, 0.5f, 100.0f}};
constexpr uint32_t kCullBackModels[] = {0x5C67A73F, 0x14A6D84B, 0x0BCFC105, 0x82DED3F8};

// ---- The chunk reader ------------------------------------------------------------------------------------------

struct Slot { int32_t index = -1; bool ready = false, failed = false; std::vector<uint8_t> bytes; };
struct Stream {
    std::FILE* file = nullptr;
    std::vector<uint32_t> offsets;
    int32_t want = 0;       // the chunk the scene is at; it and the two after it are kept
    Slot slots[3];          // chunk n lives in slot n % 3
    bool busy = false;      // the thread is reading into a slot
};
Stream g_stream;
OSMutex g_mutex;
OSThread g_thread;
constexpr uint32_t kStackBytes = 32u * 1024u;
alignas(16) uint8_t g_stack[kStackBytes];
bool g_threadStarted = false;

struct Lock { Lock() { OSLockMutex(&g_mutex); } ~Lock() { OSUnlockMutex(&g_mutex); } };

int ReaderMain(int, void*)
{
    while (!g_wiiuQuitting) {
        std::FILE* file = nullptr;
        Slot* slot = nullptr;
        uint32_t at = 0, size = 0;
        if (!g_wiiuInBackground) {
            Lock lock;
            Stream& s = g_stream;
            for (int32_t i = s.want; s.file != nullptr && i < s.want + 3 && i + 1 < int32_t(s.offsets.size()); ++i) {
                Slot& candidate = s.slots[i % 3];
                if (candidate.index == i) continue;
                candidate.index = i; candidate.ready = candidate.failed = false;
                slot = &candidate; file = s.file; at = s.offsets[i]; size = s.offsets[i + 1] - at;
                s.busy = true;
                break;
            }
        }
        if (slot == nullptr) { OSSleepTicks(OSMillisecondsToTicks(file != nullptr || g_stream.file != nullptr ? 10 : 50)); continue; }
        slot->bytes.resize(size);
        const bool ok = std::fseek(file, long(at), SEEK_SET) == 0 && std::fread(slot->bytes.data(), 1, size, file) == size;
        Lock lock;
        slot->ready = ok; slot->failed = !ok;
        g_stream.busy = false;
    }
    return 0;
}

bool StartReader()
{
    if (g_threadStarted) return true;
    OSInitMutex(&g_mutex);
    if (!OSCreateThread(&g_thread, ReaderMain, 0, nullptr, g_stack + kStackBytes, kStackBytes, 19, OS_THREAD_ATTRIB_AFFINITY_CPU2)) return false;
    OSSetThreadName(&g_thread, "scooby-scenes");
    WiiUEndsAtExit(&g_thread);
    OSResumeThread(&g_thread);
    return g_threadStarted = true;
}

void StopStream()
{
    if (!g_threadStarted) return;
    for (;;) {
        {
            Lock lock;
            if (!g_stream.busy) {
                if (g_stream.file != nullptr) std::fclose(g_stream.file);
                g_stream = Stream{};
                return;
            }
        }
        OSSleepTicks(OSMillisecondsToTicks(2));
    }
}

// ---- Calls into the game ---------------------------------------------------------------------------------------

// On the caller's own context, with its registers put back afterwards.
uint32_t Call(CpuContext* ctx, void (*fn)(CpuContext*), std::initializer_list<uint32_t> gprs, std::initializer_list<double> fprs = {})
{
    uint32_t gpr[32];
    PPC_FPR fpr[32];
    std::memcpy(gpr, ctx->gpr, sizeof(gpr));
    std::memcpy(fpr, ctx->fpr, sizeof(fpr));
    const auto cr = ctx->cr; const auto lr = ctx->lr; const auto ctr = ctx->ctr; const auto xer = ctx->xer;
    int r = 3, f = 1;
    for (uint32_t v : gprs) ctx->gpr[r++] = v;
    for (double v : fprs) ctx->fpr[f++].d = v;
    fn(ctx);
    const uint32_t result = ctx->gpr[3];
    std::memcpy(ctx->gpr, gpr, sizeof(gpr));
    std::memcpy(ctx->fpr, fpr, sizeof(fpr));
    ctx->cr = cr; ctx->lr = lr; ctx->ctr = ctr; ctx->xer = xer;
    return result;
}

// A scene's models need 1-3 MB, more than the game's heap has free in a level. While this file's calls run, the game's
// allocations come from a heap of our own in MEM2, which a GameCube game never uses; a free goes to the block's heap.
int32_t g_ownHeap = -1;
int g_route = 0;
struct Route { Route() { ++g_route; } ~Route() { --g_route; } };

bool EnsureOwnHeap(CpuContext* ctx)
{
    if (g_ownHeap >= 0) return true;
    if (!Memory::Contains(kOwnBase, kOwnSize)) return false;
    const uint32_t table = Memory::Read32(kHeapTable), count = Memory::Read32(kHeapTable + 4);
    if (count == 0 || count > 64 || !Memory::Contains(table, count * 12)) return false;
    bool free = false;
    for (uint32_t i = 0; i < count; ++i) free |= int32_t(Memory::Read32(table + 12 * i)) < 0;
    uint32_t start = kOwnBase;
    if (!free) {  // the table is exactly as large as the game needed: move it to our memory, one entry longer
        for (uint32_t i = 0; i < count * 3; ++i) Memory::Write32(kOwnBase + 4 * i, Memory::Read32(table + 4 * i));
        Memory::Write32(kOwnBase + 12 * count, 0xFFFFFFFFu);
        Memory::Write32(kOwnBase + 12 * count + 4, 0);
        Memory::Write32(kOwnBase + 12 * count + 8, 0);
        Memory::Write32(kHeapTable, kOwnBase);
        Memory::Write32(kHeapTable + 4, count + 1);
        start = kOwnBase + 0x400;
    }
    g_ownHeap = int32_t(Call(ctx, func_8010491C, {start, kOwnBase + kOwnSize}));
    WiiUNativeLog("scene: own heap %d", int(g_ownHeap));
    return g_ownHeap >= 0;
}

uint32_t Allocate(CpuContext* ctx, uint32_t size)
{
    const uint32_t p = Call(ctx, func_8002FD90, {size + 32});
    return p != 0 && Memory::Contains(p, size + 32) ? p : 0;
}
void Free(CpuContext* ctx, uint32_t p) { if (p != 0) Call(ctx, func_8002FD70, {p}); }
uint32_t Align32(uint32_t p) { return (p + 31u) & ~31u; }
void WriteV3(uint32_t at, float x, float y, float z)
{
    Memory::WriteFloat32(at, x); Memory::WriteFloat32(at + 4, y); Memory::WriteFloat32(at + 8, z);
}
void WriteQuat(uint32_t at, const Quat& q) { WriteV3(at, q.x, q.y, q.z); Memory::WriteFloat32(at + 12, q.w); }
void WriteMatrix(uint32_t at, const float m[3][3], const Vec3& pos)
{
    for (int r = 0; r < 3; ++r) { WriteV3(at + 16 * r, m[r][0], m[r][1], m[r][2]); Memory::Write32(at + 16 * r + 12, r == 0 ? 3 : 0); }
    WriteV3(at + 0x30, pos.x, pos.y, pos.z);
    Memory::Write32(at + 0x3C, 0);
}

// ---- One scene -------------------------------------------------------------------------------------------------

struct LoadedModel { uint32_t id = 0, atomic = 0, matrices = 0, raw = 0; bool owned = false; };
struct Session {
    uint32_t manager = 0, asset = 0;
    std::vector<uint8_t> header;
    Cutscene cs;
    std::vector<LoadedModel> models;
    uint32_t scratch = 0, quats = 0, trans = 0, mat = 0, morphArgs = 0, morphRaw = 0, morphTargets = 0, morphBytes = 0;
    std::vector<std::pair<uint32_t, bool>> morphable, seeThrough;  // by atomic
    struct Deferred { size_t anim; uint32_t atomic; float distance; };
    std::vector<Deferred> deferred;
    std::vector<Quat> q;
    std::vector<Vec3> tr;
    bool playing = false;
    float time = 0, levelFov = 0;
    OSTime lastStep = 0, started = 0;
    int32_t chunkIndex = -1;
    Chunk chunk;
    uint32_t sound = 0, waits = 0, frames = 0;
    OSTime drawTicks = 0, poseTicks = 0, faceTicks = 0, bodyTicks = 0, copyTicks = 0;
    uint32_t faces = 0, bodies = 0; uint32_t valuesBefore = g_wiiuMorphValues;

    const LoadedModel* Model(uint32_t id) const
    {
        for (const auto& m : models) if (m.id == id && m.atomic != 0) return &m;
        return nullptr;
    }
    bool Last() const { return size_t(chunkIndex) + 1 >= cs.ChunkCount(); }
};
std::unique_ptr<Session> g;

// 1 the chunk is in place, 0 not read yet, -1 it cannot be read.
int TakeChunk(int32_t index)
{
    Lock lock;
    const Slot& slot = g_stream.slots[index % 3];
    if (slot.index != index || (!slot.ready && !slot.failed)) return 0;
    if (slot.failed || !g->chunk.Parse(slot.bytes.data(), slot.bytes.size())) return -1;
    g->chunkIndex = index;
    g_stream.want = index;  // the chunk before it may be overwritten now
    return 1;
}

void Release(CpuContext* ctx)
{
    if (!g) return;
    StopStream();
    Route route;
    if (g->sound != 0) Call(ctx, func_8003CDEC, {g->sound});
    if (g->playing) {
        Call(ctx, func_800072F4, {}, {0.0, 0.0});
        if (g->levelFov > 0) {
            Memory::WriteFloat32(kCameraFov, g->levelFov);
            if (const uint32_t camera = Memory::Read32(kGlobals)) Call(ctx, func_80007394, {camera}, {g->levelFov});
        }
    }
    for (auto& m : g->models) {
        if (m.owned && m.atomic != 0) Call(ctx, func_8000E910, {m.atomic});
        Free(ctx, m.raw);
    }
    Free(ctx, g->morphRaw);
    Free(ctx, g->scratch);
    if (g->frames != 0)
        WiiUNativeLog("scene: per frame poses %u us, %u faces %u us (copy %u us, %u values), %u parts %u us", unsigned(OSTicksToMicroseconds(g->poseTicks) / g->frames),
                      unsigned(g->faces / g->frames), unsigned(OSTicksToMicroseconds(g->faceTicks) / g->frames),
                      unsigned(OSTicksToMicroseconds(g->copyTicks) / g->frames), unsigned((g_wiiuMorphValues - g->valuesBefore) / g->frames),
                      unsigned(g->bodies / g->frames), unsigned(OSTicksToMicroseconds(g->bodyTicks) / g->frames));
    if (g->frames != 0)
        WiiUNativeLog("scene: %08X released, %u frames, %u us each to draw, waited for the card in %u", unsigned(g->cs.id), unsigned(g->frames),
                      unsigned(OSTicksToMicroseconds(g->drawTicks) / g->frames), unsigned(g->waits));
    g.reset();
}

bool Load(CpuContext* ctx, uint32_t manager)
{
    static const bool off = WiiUDebugFlag("no_live_scenes");
    const uint32_t asset = Memory::Read32(manager + 0x10);
    if (off || asset == 0 || !Memory::Contains(asset, 0xC8)) return false;
    const uint32_t id = Memory::Read32(asset + 8);
    char path[128];
    std::snprintf(path, sizeof(path), "%s/cutscenes/%08x.csn", WiiUDataFolder(), unsigned(id));
    std::FILE* file = std::fopen(path, "rb");
    if (file == nullptr) { WiiUNativeLog("scene: no file for %08X, the movie plays", unsigned(id)); return false; }
    const OSTime t0 = OSGetTime();
    auto s = std::make_unique<Session>();
    std::vector<uint8_t> data(0x50);
    bool ok = std::fread(data.data(), 1, data.size(), file) == data.size() && U32(data.data()) == kMagic && U32(data.data() + 4) == id;
    const uint32_t headerSize = ok ? U32(data.data() + 28) : 0;
    ok = ok && headerSize >= 0x50 && headerSize < 1024u * 1024u;
    if (ok) {
        s->header.resize(headerSize);
        ok = std::fseek(file, 0, SEEK_SET) == 0 && std::fread(s->header.data(), 1, headerSize, file) == headerSize && s->cs.ParseHeader(s->header.data(), headerSize);
    }
    const uint32_t first = ok ? s->cs.chunkOffsets.front() : 0;
    ok = ok && first >= headerSize && first < 8u * 1024u * 1024u && StartReader() && EnsureOwnHeap(ctx);
    if (ok) {
        data.resize(first);
        ok = std::fseek(file, 0, SEEK_SET) == 0 && std::fread(data.data(), 1, first, file) == first;
    }
    if (!ok) { std::fclose(file); WiiUNativeLog("scene: %08X cannot be used, the movie plays", unsigned(id)); return false; }

    StopStream();
    { Lock lock; g_stream.offsets = s->cs.chunkOffsets; g_stream.want = 0; g_stream.file = file; }  // reading ahead from here
    s->manager = manager; s->asset = asset;
    g = std::move(s);  // Release cleans up from here
    Route route;
    g->scratch = Allocate(ctx, kMaxBones * (16 + 12) + kMatrixBytes + 32 + 96);
    if (g->scratch == 0) { Release(ctx); return false; }
    g->quats = Align32(g->scratch);
    g->trans = Align32(g->quats + kMaxBones * 16);
    g->mat = Align32(g->trans + kMaxBones * 12);
    g->morphArgs = Align32(g->mat + kMatrixBytes);
    uint32_t built = 0, resident = 0, missing = 0;
    for (const auto& m : g->cs.models) {
        LoadedModel lm;
        lm.id = m.id;
        if (m.size == 0) {  // already in the level
            lm.atomic = Call(ctx, func_8003FF84, {m.id, g->mat});
            resident += lm.atomic != 0;
        } else if (uint64_t(m.offset) + m.size <= data.size()) {
            if (const uint32_t raw = Allocate(ctx, m.size)) {
                const uint32_t to = Align32(raw);
                std::memcpy(Memory::GetPointer(to, m.size), data.data() + m.offset, m.size);
                lm.atomic = Call(ctx, func_8000E978, {to, m.size});
                lm.owned = lm.atomic != 0;
                Free(ctx, raw);
                built += lm.owned;
            }
        }
        if (lm.atomic != 0) {
            lm.raw = Allocate(ctx, (kMaxBones + 1) * kMatrixBytes);
            lm.matrices = Align32(lm.raw);
            if (lm.raw == 0) { if (lm.owned) Call(ctx, func_8000E910, {lm.atomic}); lm.atomic = 0; }
        }
        missing += lm.atomic == 0;
        g->models.push_back(lm);
    }
    WiiUNativeLog("scene: %08X ready in %u ms: %u chunks, models built %u, in the level %u, missing %u", unsigned(id),
                  unsigned(OSTicksToMilliseconds(OSGetTime() - t0)), unsigned(g->cs.ChunkCount()), unsigned(built), unsigned(resident), unsigned(missing));
    if (built == 0) { Release(ctx); return false; }
    return true;
}

bool Start(CpuContext* ctx)
{
    int got = 0;
    for (int i = 0; i < 400 && (got = TakeChunk(0)) == 0; ++i) OSSleepTicks(OSMillisecondsToTicks(5));
    if (got != 1) return false;
    g->playing = true;
    g->started = g->lastStep = OSGetTime();
    g->levelFov = Memory::ReadFloat32(kCameraFov);
    Call(ctx, func_80048BE0, {kPlayer, kPlayerControlOff});
    Call(ctx, func_80048BE0, {kPlayer, kPlayerInvisible});
    Call(ctx, func_8003D318, {});
    if (g->chunk.sound != 0) {
        const uint32_t handle = Call(ctx, func_8003D074, {g->chunk.sound, 0x7F, 0, 0}, {1.0, 1.0, 0.0});
        g->sound = handle >= 0xFFFFFFFEu ? 0 : handle;
        WiiUNativeLog("scene: sound %08X, handle %X", unsigned(g->chunk.sound), unsigned(handle));
    }
    return true;
}

// The model's world and bone matrices at the scene's time.
bool Pose(CpuContext* ctx, const AnimationBlock& a, const LoadedModel& m)
{
    std::vector<Quat>& q = g->q;
    std::vector<Vec3>& tr = g->tr;
    a.skb.Eval(g->cs.TrackTime(g->time, int32_t(a.index)) - g->chunk.start, q, tr);
    if (q.empty()) return false;
    const uint32_t bones = std::min(Call(ctx, func_8000E828, {m.atomic}), kMaxBones);
    if (bones == 0) {  // a rigid prop
        WriteQuat(g->quats, q[0]);
        Call(ctx, func_8002D3A0, {g->quats, m.matrices});
        Memory::Write32(m.matrices + 0x0C, 3);
        WriteV3(m.matrices + 0x30, tr[0].x + a.translate.x, tr[0].y + a.translate.y, tr[0].z + a.translate.z);
        return true;
    }
    Vec3 pos = a.translate;
    for (uint32_t b = 0; b <= a.rootIndex && b < q.size() && std::fabs(q[b].w) >= 0.9999f; ++b) {
        pos = {pos.x + tr[b].x, pos.y + tr[b].y, pos.z + tr[b].z};
        tr[b] = {};
    }
    const float identity[3][3] = {{1, 0, 0}, {0, 1, 0}, {0, 0, 1}};
    WriteMatrix(m.matrices, identity, pos);
    for (uint32_t b = 0; b < bones; ++b) {
        const Vec3 v = b < tr.size() ? tr[b] : Vec3{};
        WriteQuat(g->quats + 16 * b, b < q.size() ? q[b] : Quat{});
        WriteV3(g->trans + 12 * b, v.x, v.y, v.z);
    }
    Call(ctx, func_8000E4C0, {m.atomic, g->quats, g->trans, m.matrices + kMatrixBytes});
    return true;
}

// The game's morph render keeps its state in the geometry's first user-data array and does not check that it is its own.
bool Morphable(uint32_t atomic, uint32_t geometry)
{
    for (const auto& [a, ok] : g->morphable) if (a == atomic) return ok;
    bool ok = true;
    const uint32_t ext = geometry + Memory::Read32(kUserDataOffset);
    if (!Memory::Contains(ext, 8) || Memory::Read32(ext) != 0) {
        const uint32_t arrays = Memory::Contains(ext, 8) ? Memory::Read32(ext + 4) : 0;
        const uint32_t name = Memory::Contains(arrays, 16) ? Memory::Read32(arrays) : 0;
        ok = name != 0 && Memory::Contains(name, 11) && std::memcmp(Memory::GetPointer(name, 11), "MORPHSTATE", 11) == 0;
    }
    g->morphable.emplace_back(atomic, ok);
    return ok;
}

bool DrawMorphed(CpuContext* ctx, const AnimationBlock& a, uint32_t atomic, uint32_t matrices)
{
    const uint32_t geometry = Memory::Read32(atomic + 0x18);
    if (!Memory::Contains(geometry, 0x18)) return false;
    const uint32_t vertices = Memory::Read32(geometry + 0x14);
    for (const auto& m : g->chunk.morphs) {
        if (m.anim != a.index || m.vertices != vertices) continue;
        if (!Morphable(atomic, geometry)) return false;
        const OSTime c0 = OSGetTime();
        uint32_t key[2];
        int32_t weight = 0;
        m.Blend(g->cs.TrackTime(g->time, int32_t(a.index)), key[0], key[1], weight);
        const uint32_t values = m.vertices * 3u, bytes = Align32(values * 2u);
        if (bytes * 2 > g->morphBytes) {
            Free(ctx, g->morphRaw);
            g->morphRaw = Allocate(ctx, bytes * 2);
            g->morphTargets = Align32(g->morphRaw);
            g->morphBytes = g->morphRaw != 0 ? bytes * 2 : 0;
            if (g->morphRaw == 0) return false;
        }
        for (uint32_t i = 0; i < 2; ++i) {
            const uint32_t to = g->morphTargets + bytes * i;
            const uint8_t* src = m.Target(key[i]);
            auto* dst = reinterpret_cast<uint16_t*>(Memory::GetPointer(to, bytes));
            for (uint32_t v = 0; v < values; ++v) dst[v] = U16(src + 2 * v);
            Memory::Write32(g->morphArgs + 4 * i, to);
            Memory::Write32(g->morphArgs + 8 + 4 * i, 0);
        }
        Memory::Write16(g->morphArgs + 0x10, uint16_t(0x4000 - weight));
        Memory::Write16(g->morphArgs + 0x12, uint16_t(weight));
        Memory::Write32(g->morphArgs + 0x14, 0);
        g->copyTicks += OSGetTime() - c0;
        Call(ctx, func_8000EBA4, {atomic, matrices, g->morphArgs, g->morphArgs + 0x10, 0}, {m.scale / 16384.0});
        return true;
    }
    return false;
}

// Drawn with the scene's see-through objects: the texture "tv_close", or a material that is not opaque.
bool SeeThrough(uint32_t atomic)
{
    for (const auto& [a, yes] : g->seeThrough) if (a == atomic) return yes;
    bool yes = false;
    const uint32_t geometry = Memory::Read32(atomic + 0x18);
    if (Memory::Contains(geometry, 0x28)) {
        const uint32_t materials = Memory::Read32(geometry + 0x20), count = Memory::Read32(geometry + 0x24);
        for (uint32_t i = 0; i < count && i < 256 && Memory::Contains(materials + 4 * i, 4); ++i) {
            const uint32_t material = Memory::Read32(materials + 4 * i);
            if (!Memory::Contains(material, 8)) continue;
            const uint32_t texture = i == 0 ? Memory::Read32(material) : 0;
            if (texture != 0 && Memory::Contains(texture + 0x10, 32)) {
                const auto* name = reinterpret_cast<const char*>(Memory::GetPointer(texture + 0x10, 32));
                yes |= strncasecmp(name, "tv_close", 32) == 0;
            }
            yes |= Memory::Read8(material + 7) != 0xFF;
        }
    }
    g->seeThrough.emplace_back(atomic, yes);
    return yes;
}

void DrawAtomic(CpuContext* ctx, const AnimationBlock& a, uint32_t atomic, uint32_t matrices)
{
    const OSTime t0 = OSGetTime();
    if (DrawMorphed(ctx, a, atomic, matrices)) { g->faceTicks += OSGetTime() - t0; ++g->faces; return; }
    Call(ctx, func_8000E39C, {atomic, matrices});
    g->bodyTicks += OSGetTime() - t0; ++g->bodies;
}

void Render(CpuContext* ctx)
{
    const OSTime t0 = OSGetTime();
    g->deferred.clear();
    Route route;
    const float camera[3] = {Memory::ReadFloat32(kCameraMatrix + 0x30), Memory::ReadFloat32(kCameraMatrix + 0x34), Memory::ReadFloat32(kCameraMatrix + 0x38)};
    uint32_t drawn = 0;
    for (size_t i = 0; i < g->chunk.anims.size(); ++i) {
        const AnimationBlock& a = g->chunk.anims[i];
        const LoadedModel* m = g->Model(a.modelId);
        const OSTime p0 = OSGetTime();
        const bool posed = m != nullptr && Pose(ctx, a, *m);
        g->poseTicks += OSGetTime() - p0;
        if (!posed) continue;
        const bool cullBack = std::find(std::begin(kCullBackModels), std::end(kCullBackModels), a.modelId) != std::end(kCullBackModels);
        if (cullBack) Call(ctx, func_80160B10, {kCullMode, kCullBack});
        float distance = 0;
        for (int k = 0; k < 3; ++k) { const float d = Memory::ReadFloat32(m->matrices + 0x30 + 4 * k) - camera[k]; distance += d * d; }
        uint32_t atomic = m->atomic;
        for (uint32_t k = 0; atomic != 0 && k < 64; ++k) {
            if (g->cs.Visible(a.index, k, g->time)) {
                if (SeeThrough(atomic)) g->deferred.push_back({i, atomic, distance});
                else DrawAtomic(ctx, a, atomic, m->matrices);
                ++drawn;
            }
            atomic = Call(ctx, func_8000E89C, {atomic});
        }
        if (cullBack) Call(ctx, func_80160B10, {kCullMode, kCullNone});
    }
    if (g->frames++ == 0)
        WiiUNativeLog("scene: first frame, %u figures, %u parts (%u see-through), %u faces", unsigned(g->chunk.anims.size()), unsigned(drawn),
                      unsigned(g->deferred.size()), unsigned(g->chunk.morphs.size()));
    g->drawTicks += OSGetTime() - t0;
}

void RenderDeferred(CpuContext* ctx)
{
    std::stable_sort(g->deferred.begin(), g->deferred.end(), [](const auto& x, const auto& y) { return x.distance > y.distance; });
    Route route;
    for (const auto& d : g->deferred) {
        if (d.anim >= g->chunk.anims.size()) continue;
        const AnimationBlock& a = g->chunk.anims[d.anim];
        if (const LoadedModel* m = g->Model(a.modelId)) DrawAtomic(ctx, a, d.atomic, m->matrices);
    }
    g->deferred.clear();
}

void Camera(CpuContext* ctx)
{
    const CameraBlock& camera = g->chunk.camera;
    const uint32_t rwCamera = Memory::Read32(kGlobals);
    if (!camera.valid || rwCamera == 0) return;
    const float t = g->cs.TrackTime(g->time, -1);
    camera.skb.Eval(t - g->chunk.start, g->q, g->tr);
    // The key's rotation inverted and turned half round about Y.
    float rows[3][3];
    QuatToRows({g->q[0].x, g->q[0].y, g->q[0].z, -g->q[0].w}, rows);
    for (int c = 0; c < 3; ++c) { rows[0][c] = -rows[0][c]; rows[2][c] = -rows[2][c]; }
    WriteMatrix(g->mat, rows, {g->tr[0].x + camera.translate.x, g->tr[0].y + camera.translate.y, g->tr[0].z + camera.translate.z});
    Call(ctx, func_80007400, {rwCamera, g->mat});
    std::memcpy(Memory::GetPointer(kCameraMatrix, kMatrixBytes), Memory::GetPointer(g->mat, kMatrixBytes), kMatrixBytes);
    const float fov = camera.Fov(t);
    if (fov > 0) { Call(ctx, func_80007394, {rwCamera}, {fov}); Memory::WriteFloat32(kCameraFov, fov); }
}

// Emitter windows of the manager's asset: starts at +0x14, ends at +0x50, IDs at +0x8C, 15 each.
void UpdateEmitters(CpuContext* ctx, bool allOff)
{
    for (uint32_t i = 0; i < 15; ++i) {
        const uint32_t id = Memory::Read32(g->asset + 0x8C + 4 * i);
        const uint32_t e = id != 0 ? Call(ctx, func_800C4A54, {id}) : 0;
        if (e == 0 || !Memory::Contains(e + 0x18)) continue;
        const float start = Memory::ReadFloat32(g->asset + 0x14 + 4 * i), end = Memory::ReadFloat32(g->asset + 0x50 + 4 * i);
        const uint8_t flags = Memory::Read8(e + 0x18);
        if (!allOff && g->time >= start && g->time <= end) Memory::Write8(e + 0x18, flags | 1u);
        else if (allOff || g->time > end) Memory::Write8(e + 0x18, flags & ~1u);
    }
}

void UpdateClip(CpuContext* ctx)
{
    const uint32_t frame = uint32_t(std::max(0.0f, g->time * 30.0f));
    double nearClip = 0, farClip = 0;
    for (const auto& w : kClipWindows)
        if (w.csn == g->cs.id && frame >= w.frame0 && frame <= w.frame1) { nearClip = w.nearClip; farClip = w.farClip; }
    Call(ctx, func_800072F4, {}, {nearClip, farClip});
}

bool Playing() { return g && g->playing && Memory::Read32(kCutsceneManager) == g->manager; }

void SceneEnds(CpuContext* ctx)
{
    if (!g) return;
    if (g->playing) UpdateEmitters(ctx, true);
    Release(ctx);
}
}  // namespace

extern "C" void func_80046054(CpuContext* ctx)
{
    const uint32_t manager = ctx->gpr[4], event = ctx->gpr[5];
    if (event == kEventReset && g && g->manager == manager) Release(ctx);
    func_80046054_game(ctx);
    if (event != kEventStart || Memory::Read32(kCutsceneManager) != manager) return;
    if (g && g->manager != manager) Release(ctx);
    if (!g) Load(ctx, manager);
}

extern "C" void func_80045F08(CpuContext* ctx)
{
    const uint32_t manager = ctx->gpr[3];
    const float dt = static_cast<float>(ctx->fpr[1].d);
    if (g && g->manager != manager) Release(ctx);
    if (!g) { func_80045F08_game(ctx); return; }
    const uint32_t state = Memory::Read32(manager + 0x20);
    if (!g->playing) {
        if (!(state & 1u)) { func_80045F08_game(ctx); return; }
        if (!Start(ctx)) {
            WiiUNativeLog("scene: the first chunk did not come, the movie plays");
            Release(ctx);
            func_80045F08_game(ctx);
            return;
        }
        Memory::Write32(manager + 0x20, state & ~1u);
        Call(ctx, func_80048B2C, {manager, manager, kEventPlay});  // unlocks it in the gallery; the movie call is skipped
        g->lastStep = OSGetTime();
        return;
    }
    // The game caps its step; the soundtrack does not. Catch up after a stall, but not after a pause (HOME menu).
    const OSTime now = OSGetTime();
    const float real = float(OSTicksToMicroseconds(now - g->lastStep)) * 1e-6f;
    g->lastStep = now;
    if (dt > 0.0f && dt < 1.0f) g->time += real - dt > 0.05f && real < 1.2f ? real : dt;
    bool broken = false;
    while (g->time > g->chunk.end && !g->Last()) {
        const int got = TakeChunk(g->chunkIndex + 1);
        if (got == 0) { ++g->waits; break; }  // the poses hold until the card has delivered
        if (got < 0) { broken = true; break; }
    }
    UpdateEmitters(ctx, false);
    UpdateClip(ctx);
    bool skip = false;
    if (Memory::Read32(kSkippable) != 0 && g->time > kSkipAfter) {
        const uint32_t pad = Memory::Read32(kPad0);
        skip = pad != 0 && Memory::Contains(pad + 0x30, 4) && (Memory::Read32(pad + 0x30) & kSkipButtons) != 0;
    }
    if (!skip && !broken && !(g->Last() && g->time >= g->chunk.end)) return;
    WiiUNativeLog("scene: %s at %.1f s, %.1f s real", skip ? "skipped" : broken ? "stopped, damaged file" : "finished", double(g->time),
                  double(OSTicksToMilliseconds(now - g->started)) / 1000.0);
    UpdateEmitters(ctx, true);
    Release(ctx);
    func_80045F08_game(ctx);  // the play handler left the end flag set: the game ends the scene itself
}

extern "C" void func_800ABBA4(CpuContext* ctx)
{
    if (g && ctx->lr == kMovieCallReturn && Memory::Read32(kCutsceneManager) == g->manager) {
        WiiUNativeLog("scene: %08X plays live instead of the movie", unsigned(g->cs.id));
        ctx->gpr[3] = 0;
        return;
    }
    func_800ABBA4_game(ctx);
}

extern "C" void func_8001E9DC(CpuContext* ctx)
{
    const bool ours = ctx->gpr[3] == kGlobals && Playing();
    func_8001E9DC_game(ctx);
    if (ours) Camera(ctx);
}
extern "C" void func_8006CA9C(CpuContext* ctx)
{
    if (Playing()) Render(ctx);
    func_8006CA9C_game(ctx);
}
extern "C" void func_80014A20(CpuContext* ctx)
{
    func_80014A20_game(ctx);
    if (Playing() && !g->deferred.empty()) RenderDeferred(ctx);
}
extern "C" void func_800CFD14(CpuContext* ctx) { SceneEnds(ctx); func_800CFD14_game(ctx); }
extern "C" void func_800CEF98(CpuContext* ctx) { SceneEnds(ctx); func_800CEF98_game(ctx); }

extern "C" void func_80104724(CpuContext* ctx)
{
    const uint32_t heap = ctx->gpr[3], size = ctx->gpr[4];
    if (g_route > 0 && g_ownHeap >= 0 && heap == Memory::Read32(kOsHeap)) {
        ctx->gpr[3] = uint32_t(g_ownHeap);
        func_80104724_game(ctx);
        if (ctx->gpr[3] != 0) return;
        ctx->gpr[3] = heap; ctx->gpr[4] = size;
    }
    func_80104724_game(ctx);
}
extern "C" void func_80104820(CpuContext* ctx)
{
    if (g_ownHeap >= 0) {
        const uint32_t block = ctx->gpr[4];
        if (block >= kOwnBase && block < kOwnBase + kOwnSize) ctx->gpr[3] = uint32_t(g_ownHeap);
        else if (ctx->gpr[3] == uint32_t(g_ownHeap)) ctx->gpr[3] = Memory::Read32(kOsHeap);
    }
    func_80104820_game(ctx);
}
