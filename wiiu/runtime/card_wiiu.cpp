// Wii U memory card for the GameCube CARD calls (hle/storage/card_gc.cpp drives it, like Aurora's host card
// on PC). Slot A is a GCI folder in the title's own save area (installed as a WUP: NAND or USB, listed in Data
// Management; as a WUHB under Aroma the system redirects it to the SD card):
//   /vol/save/common/Card A/<maker>-<game>-<file name>.gci
// If the save area cannot be opened, the folder falls back to the SD card next to the WUHB (saves/Card A).
// Each file is Dolphin's GCI layout (64-byte big-endian directory entry followed by the 8 KiB blocks), so saves
// can be copied to and from Dolphin or the PC build. Slot B is empty. The whole card is held in memory and a file
// is written back every time the game changes it.
#include "game_data_path.h"
#include "card_host_wiiu.h"

#include <coreinit/filesystem.h>
#include <coreinit/time.h>
#include <nn/save.h>

#include <dirent.h>
#include <sys/stat.h>

#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

void WiiUNativeLog(const char* format, ...);
bool WiiUDebugFlag(const char* name);

namespace WiiUCard {
namespace {

constexpr const char* kSaveRoot = "/vol/save/common";
constexpr const char* kSdRoot = "/vol/external01/wiiu/apps/scooby_refrightened_wiiu/saves";
std::string g_root;                                 // kSaveRoot or kSdRoot
std::string g_folder;                               // g_root + "/Card A"
bool g_saveArea = false;
FSClient g_fsClient;
FSCmdBlock g_fsCmd;
bool g_fsReady = false;
constexpr u32 kSectorSize = 8192;
constexpr s32 kMemSizeMbits = 16;                 // a 251-block card
constexpr u32 kUserBlocks = 251;
constexpr u32 kHeaderSize = 0x40;

struct File {
    bool used = false;
    u8 entry[kHeaderSize];                          // GCI directory entry, big-endian as on the card
    std::vector<u8> data;                           // whole blocks
    std::string path;
};

File g_files[CARD_MAX_FILE];
char g_game[4] = {'G', 'I', 'H', 'E'};
char g_maker[2] = {'7', '8'};
bool g_ready = false;

u32 Get32(const u8* p) { return (u32(p[0]) << 24) | (u32(p[1]) << 16) | (u32(p[2]) << 8) | p[3]; }
u16 Get16(const u8* p) { return u16((p[0] << 8) | p[1]); }
void Put32(u8* p, u32 v) { p[0] = u8(v >> 24); p[1] = u8(v >> 16); p[2] = u8(v >> 8); p[3] = u8(v); }
void Put16(u8* p, u16 v) { p[0] = u8(v >> 8); p[1] = u8(v); }

std::string EntryName(const u8* e)
{
    char name[CARD_FILENAME_MAX + 1] = {};
    std::memcpy(name, e + 0x08, CARD_FILENAME_MAX);
    return name;
}
bool OurGame(const u8* e) { return std::memcmp(e, g_game, 4) == 0 && std::memcmp(e + 4, g_maker, 2) == 0; }

u32 NowSeconds() { return u32(OSTicksToSeconds(OSGetTime())); }  // both count from 2000-01-01, as the GameCube does

u32 UsedBlocks()
{
    u32 n = 0;
    for (const File& f : g_files) if (f.used) n += u32(f.data.size() / kSectorSize);
    return n;
}

std::string SafeFileName(const u8* e)
{
    std::string s(reinterpret_cast<const char*>(e + 4), 2);
    s += '-';
    s.append(reinterpret_cast<const char*>(e), 4);
    s += '-';
    for (char c : EntryName(e)) s += (c == '/' || c == '\\' || c == ':' || c == '*' || c == '?' || c == '"' || c == '<' || c == '>' || c == '|') ? '_' : c;
    return g_folder + "/" + s + ".gci";
}

void MakeFolders()
{
    mkdir(g_root.c_str(), 0777);
    mkdir(g_folder.c_str(), 0777);
}

bool FolderUsable()
{
    MakeFolders();
    struct stat st {};
    return stat(g_folder.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
}

void PickFolder()
{
    if (!g_root.empty()) return;
    if (SAVEInit() == SAVE_STATUS_OK && SAVEInitCommonSaveDir() == SAVE_STATUS_OK) {
        g_root = kSaveRoot;
        g_folder = g_root + "/Card A";
        if (FolderUsable()) {
            g_saveArea = true;
            if (FSAddClient(&g_fsClient, FS_ERROR_FLAG_ALL) == FS_STATUS_OK) {
                FSInitCmdBlock(&g_fsCmd);
                g_fsReady = true;
            }
            return;
        }
        WiiUNativeLog("card: save area %s not usable, using the SD card", g_folder.c_str());
    } else {
        WiiUNativeLog("card: SAVEInit failed, using the SD card");
    }
    g_root = kSdRoot;
    g_folder = g_root + "/Card A";
    MakeFolders();
}

// The save area only keeps what is committed with a quota flush (what the console does when a game saves).
void Commit()
{
    if (!g_saveArea || !g_fsReady) return;
    const FSStatus r = SAVEFlushQuota(&g_fsClient, &g_fsCmd, 0xFF, FS_ERROR_FLAG_ALL);
    if (r != FS_STATUS_OK) WiiUNativeLog("card: SAVEFlushQuota failed (%d)", int(r));
}

bool Store(File& f)
{
    if (f.path.empty()) f.path = SafeFileName(f.entry);
    const std::string tmp = f.path + ".tmp";
    std::FILE* out = std::fopen(tmp.c_str(), "wb");
    if (out == nullptr) {
        MakeFolders();
        out = std::fopen(tmp.c_str(), "wb");
    }
    if (out == nullptr) {
        WiiUNativeLog("card: cannot write %s", tmp.c_str());
        return false;
    }
    bool ok = std::fwrite(f.entry, 1, kHeaderSize, out) == kHeaderSize &&
              std::fwrite(f.data.data(), 1, f.data.size(), out) == f.data.size();
    ok = (std::fclose(out) == 0) && ok;
    if (!ok) {
        std::remove(tmp.c_str());
        WiiUNativeLog("card: write failed for %s", f.path.c_str());
        return false;
    }
    std::remove(f.path.c_str());
    if (std::rename(tmp.c_str(), f.path.c_str()) != 0) {
        WiiUNativeLog("card: rename failed for %s", f.path.c_str());
        return false;
    }
    Commit();
    return true;
}

int LoadFrom(const std::string& folder)
{
    DIR* dir = opendir(folder.c_str());
    if (dir == nullptr) {
        WiiUNativeLog("card: cannot open %s", folder.c_str());
        return 0;
    }
    int slot = 0, loaded = 0;
    while (dirent* d = readdir(dir)) {
        const std::string name = d->d_name;
        if (name.size() < 5 || name.compare(name.size() - 4, 4, ".gci") != 0) continue;
        const std::string path = folder + "/" + name;
        std::FILE* in = std::fopen(path.c_str(), "rb");
        if (in == nullptr) continue;
        File f;
        f.path = path;
        bool ok = std::fread(f.entry, 1, kHeaderSize, in) == kHeaderSize;
        const u32 blocks = ok ? Get16(f.entry + 0x38) : 0;
        if (ok && blocks > 0 && blocks <= kUserBlocks) {
            f.data.resize(size_t(blocks) * kSectorSize);
            ok = std::fread(f.data.data(), 1, f.data.size(), in) == f.data.size();
        } else {
            ok = false;
        }
        std::fclose(in);
        if (!ok) {
            WiiUNativeLog("card: skipped %s (not a GCI file)", name.c_str());
            continue;
        }
        while (slot < CARD_MAX_FILE && g_files[slot].used) ++slot;
        if (slot >= CARD_MAX_FILE) break;
        f.used = true;
        g_files[slot] = std::move(f);
        ++loaded;
        WiiUNativeLog("card: loaded %s (%u blocks)", name.c_str(), blocks);
    }
    closedir(dir);
    return loaded;
}

void Load()
{
    PickFolder();
    int loaded = LoadFrom(g_folder);
    // The first time as an installed title: take along the save from the time as a WUHB, when the card has one.
    // It is only read there.
    if (loaded == 0 && WiiUInstalled() && g_saveArea) {
        loaded = LoadFrom("/vol/external01/wiiu/apps/save/5DBB6F4C (Scooby Refrightened)/common/Card A");
        for (File& f : g_files) {
            if (!f.used) continue;
            f.path.clear();
            WiiUNativeLog("card: the save from the SD card is %s", Store(f) ? "copied to the save area" : "NOT copied");
        }
    }
    WiiUNativeLog("card: slot A is %s, %d file(s), %u of %u blocks free", g_folder.c_str(), loaded, kUserBlocks - UsedBlocks(), kUserBlocks);
}

bool ValidChan(s32 chan) { return chan == 0 && g_ready; }

int FindFile(const char* name)
{
    for (int i = 0; i < CARD_MAX_FILE; ++i)
        if (g_files[i].used && OurGame(g_files[i].entry) && EntryName(g_files[i].entry) == name) return i;
    return -1;
}

File* OpenFile(const CARDFileInfo* fi)
{
    if (fi == nullptr || !ValidChan(fi->chan) || fi->fileNo < 0 || fi->fileNo >= CARD_MAX_FILE) return nullptr;
    File& f = g_files[fi->fileNo];
    return f.used ? &f : nullptr;
}

}  // namespace

bool SaveAreaReady() { PickFolder(); return g_saveArea; }
void SaveAreaCommit() { Commit(); }

void CARDInit(const char* game, const char* maker)
{
    if (g_ready) return;
    if (WiiUDebugFlag("card_off")) {  // test switch: both slots empty
        WiiUNativeLog("card: card_off.flag set, no memory card");
        return;
    }
    std::memcpy(g_game, game, 4);
    std::memcpy(g_maker, maker, 2);
    Load();
    g_ready = true;
}
void CARDSetBasePath(const char*, s32) {}

s32 CARDGetResultCode(s32 chan) { return ValidChan(chan) ? CARD_RESULT_READY : CARD_RESULT_NOCARD; }
int CARDProbe(s32 chan) { return ValidChan(chan) ? 1 : 0; }
s32 CARDProbeEx(s32 chan, s32* memSize, s32* sectorSize)
{
    if (!ValidChan(chan)) return CARD_RESULT_NOCARD;
    if (memSize) *memSize = kMemSizeMbits;
    if (sectorSize) *sectorSize = s32(kSectorSize);
    return CARD_RESULT_READY;
}
s32 CARDMount(s32 chan, void*, void*) { return ValidChan(chan) ? CARD_RESULT_READY : CARD_RESULT_NOCARD; }
s32 CARDCheck(s32 chan) { return ValidChan(chan) ? CARD_RESULT_READY : CARD_RESULT_NOCARD; }
s32 CARDCheckEx(s32 chan, s32* xferBytes)
{
    if (xferBytes) *xferBytes = 0;
    return CARDCheck(chan);
}

s32 CARDFreeBlocks(s32 chan, s32* byteNotUsed, s32* filesNotUsed)
{
    if (!ValidChan(chan)) return CARD_RESULT_NOCARD;
    int files = 0;
    for (const File& f : g_files) files += f.used ? 1 : 0;
    if (byteNotUsed) *byteNotUsed = s32((kUserBlocks - UsedBlocks()) * kSectorSize);
    if (filesNotUsed) *filesNotUsed = CARD_MAX_FILE - files;
    return CARD_RESULT_READY;
}

s32 CARDFormat(s32 chan)
{
    if (!ValidChan(chan)) return CARD_RESULT_NOCARD;
    for (File& f : g_files) {
        if (f.used && !f.path.empty()) std::remove(f.path.c_str());
        f = File();
    }
    Commit();
    WiiUNativeLog("card: slot A formatted");
    return CARD_RESULT_READY;
}

s32 CARDCreate(s32 chan, const char* fileName, u32 size, CARDFileInfo* fileInfo)
{
    if (!ValidChan(chan)) return CARD_RESULT_NOCARD;
    if (std::strlen(fileName) > size_t(CARD_FILENAME_MAX)) return CARD_RESULT_NAMETOOLONG;
    if (size == 0 || size % kSectorSize != 0) return CARD_RESULT_FATAL_ERROR;
    if (FindFile(fileName) >= 0) return CARD_RESULT_EXIST;
    int slot = 0;
    while (slot < CARD_MAX_FILE && g_files[slot].used) ++slot;
    if (slot >= CARD_MAX_FILE) return CARD_RESULT_NOENT;
    const u32 blocks = size / kSectorSize;
    if (UsedBlocks() + blocks > kUserBlocks) return CARD_RESULT_INSSPACE;

    File& f = g_files[slot];
    f = File();
    std::memset(f.entry, 0xFF, kHeaderSize);
    std::memcpy(f.entry + 0x00, g_game, 4);
    std::memcpy(f.entry + 0x04, g_maker, 2);
    std::memset(f.entry + 0x08, 0, CARD_FILENAME_MAX);
    std::memcpy(f.entry + 0x08, fileName, std::strlen(fileName));
    Put32(f.entry + 0x28, NowSeconds());
    f.entry[0x34] = 0x04;                           // CARD_ATTR_PUBLIC
    f.entry[0x35] = 0;                              // copy counter
    u16 first = 5;                                  // blocks 0-4 are the system area
    for (const File& o : g_files) if (o.used) first = u16(first + o.data.size() / kSectorSize);
    Put16(f.entry + 0x36, first);
    Put16(f.entry + 0x38, u16(blocks));
    f.data.assign(size, 0);
    f.used = true;
    if (!Store(f)) {
        f = File();
        return CARD_RESULT_IOERROR;
    }
    if (fileInfo) {
        fileInfo->chan = chan;
        fileInfo->fileNo = slot;
        fileInfo->offset = 0;
        fileInfo->length = 0;
        fileInfo->iBlock = first;
    }
    WiiUNativeLog("card: created %s (%u blocks)", fileName, blocks);
    return CARD_RESULT_READY;
}

s32 CARDOpen(s32 chan, const char* fileName, CARDFileInfo* fileInfo)
{
    if (!ValidChan(chan)) return CARD_RESULT_NOCARD;
    const int slot = FindFile(fileName);
    if (slot < 0) return CARD_RESULT_NOFILE;
    if (fileInfo) {
        fileInfo->chan = chan;
        fileInfo->fileNo = slot;
        fileInfo->offset = 0;
        fileInfo->length = 0;
        fileInfo->iBlock = Get16(g_files[slot].entry + 0x36);
    }
    return CARD_RESULT_READY;
}

s32 CARDClose(CARDFileInfo* fileInfo)
{
    if (fileInfo == nullptr || !ValidChan(fileInfo->chan)) return CARD_RESULT_NOCARD;
    fileInfo->chan = -1;
    return CARD_RESULT_READY;
}

s32 CARDRead(CARDFileInfo* fileInfo, void* buf, s32 length, s32 offset)
{
    File* f = OpenFile(fileInfo);
    if (f == nullptr) return fileInfo && ValidChan(fileInfo->chan) ? CARD_RESULT_NOFILE : CARD_RESULT_NOCARD;
    if (length < 0 || offset < 0 || size_t(offset) + size_t(length) > f->data.size()) return CARD_RESULT_LIMIT;
    std::memcpy(buf, f->data.data() + offset, size_t(length));
    fileInfo->offset = offset + length;
    fileInfo->length = length;
    return CARD_RESULT_READY;
}

s32 CARDWrite(CARDFileInfo* fileInfo, const void* buf, s32 length, s32 offset)
{
    File* f = OpenFile(fileInfo);
    if (f == nullptr) return fileInfo && ValidChan(fileInfo->chan) ? CARD_RESULT_NOFILE : CARD_RESULT_NOCARD;
    if (length < 0 || offset < 0 || size_t(offset) + size_t(length) > f->data.size()) return CARD_RESULT_LIMIT;
    std::memcpy(f->data.data() + offset, buf, size_t(length));
    Put32(f->entry + 0x28, NowSeconds());
    fileInfo->offset = offset + length;
    fileInfo->length = length;
    if (!Store(*f)) return CARD_RESULT_IOERROR;
    WiiUNativeLog("card: wrote %d bytes at %d to %s", length, offset, EntryName(f->entry).c_str());
    return CARD_RESULT_READY;
}

s32 CARDDelete(s32 chan, const char* fileName)
{
    if (!ValidChan(chan)) return CARD_RESULT_NOCARD;
    const int slot = FindFile(fileName);
    if (slot < 0) return CARD_RESULT_NOFILE;
    if (!g_files[slot].path.empty()) std::remove(g_files[slot].path.c_str());
    g_files[slot] = File();
    Commit();
    WiiUNativeLog("card: deleted %s", fileName);
    return CARD_RESULT_READY;
}

s32 CARDGetStatus(s32 chan, s32 fileNo, CARDStat* stat)
{
    if (!ValidChan(chan)) return CARD_RESULT_NOCARD;
    if (fileNo < 0 || fileNo >= CARD_MAX_FILE) return CARD_RESULT_FATAL_ERROR;
    const File& f = g_files[fileNo];
    if (!f.used) return CARD_RESULT_NOFILE;
    const u8* e = f.entry;
    std::memset(stat, 0, sizeof(*stat));
    std::memcpy(stat->fileName, e + 0x08, CARD_FILENAME_MAX);
    stat->length = u32(f.data.size());
    stat->time = Get32(e + 0x28);
    std::memcpy(stat->gameName, e, 4);
    std::memcpy(stat->company, e + 4, 2);
    stat->bannerFormat = e[0x07];
    stat->iconAddr = Get32(e + 0x2C);
    stat->iconFormat = Get16(e + 0x30);
    stat->iconSpeed = Get16(e + 0x32);
    stat->commentAddr = Get32(e + 0x3C);

    // The SDK's __CARDUpdateIconOffsets: where the banner, icons and data start in the file.
    u32 offset = stat->iconAddr;
    if (offset == 0xFFFFFFFFu) {
        stat->bannerFormat = 0;
        stat->iconFormat = 0;
        stat->iconSpeed = 0;
        offset = 0;
    }
    switch (stat->bannerFormat & 3) {
    case 1: stat->offsetBanner = offset; offset += 3072; stat->offsetBannerTlut = offset; offset += 512; break;
    case 2: stat->offsetBanner = offset; offset += 6144; stat->offsetBannerTlut = 0xFFFFFFFFu; break;
    default: stat->offsetBanner = 0xFFFFFFFFu; stat->offsetBannerTlut = 0xFFFFFFFFu; break;
    }
    bool iconTlut = false;
    for (int i = 0; i < CARD_ICON_MAX; ++i) {
        switch ((stat->iconFormat >> (2 * i)) & 3) {
        case 1: stat->offsetIcon[i] = offset; offset += 1024; iconTlut = true; break;
        case 2: stat->offsetIcon[i] = offset; offset += 2048; break;
        default: stat->offsetIcon[i] = 0xFFFFFFFFu; break;
        }
    }
    if (iconTlut) { stat->offsetIconTlut = offset; offset += 512; }
    else stat->offsetIconTlut = 0xFFFFFFFFu;
    stat->offsetData = offset;
    return CARD_RESULT_READY;
}

s32 CARDSetStatus(s32 chan, s32 fileNo, const CARDStat* stat)
{
    if (!ValidChan(chan)) return CARD_RESULT_NOCARD;
    if (fileNo < 0 || fileNo >= CARD_MAX_FILE) return CARD_RESULT_FATAL_ERROR;
    File& f = g_files[fileNo];
    if (!f.used) return CARD_RESULT_NOFILE;
    u8* e = f.entry;
    e[0x07] = stat->bannerFormat;
    Put32(e + 0x2C, stat->iconAddr);
    Put16(e + 0x30, stat->iconFormat);
    Put16(e + 0x32, stat->iconSpeed);
    Put32(e + 0x3C, stat->commentAddr);
    Put32(e + 0x28, NowSeconds());
    return Store(f) ? CARD_RESULT_READY : CARD_RESULT_IOERROR;
}

}  // namespace WiiUCard

bool WiiUSaveAreaReady() { return WiiUCard::SaveAreaReady(); }
void WiiUSaveAreaCommit() { WiiUCard::SaveAreaCommit(); }
