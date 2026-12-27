#pragma once
// Wii U stand-in for Aurora's <dolphin/card.h> host card API, used by hle/storage/card_gc.cpp.
// Implemented in card_wiiu.cpp: slot A is a GCI folder on the SD card (same layout and file names
// as the PC build and Dolphin, so saves can be copied between them); slot B is empty.
#include <cstdint>

namespace WiiUCard {
using s32 = int32_t;
using u32 = uint32_t;
using u16 = uint16_t;
using u8 = uint8_t;

constexpr int CARD_FILENAME_MAX = 32;
constexpr int CARD_MAX_FILE = 127;
constexpr int CARD_ICON_MAX = 8;

constexpr s32 CARD_RESULT_READY = 0;
constexpr s32 CARD_RESULT_BUSY = -1;
constexpr s32 CARD_RESULT_NOCARD = -3;
constexpr s32 CARD_RESULT_NOFILE = -4;
constexpr s32 CARD_RESULT_IOERROR = -5;
constexpr s32 CARD_RESULT_BROKEN = -6;
constexpr s32 CARD_RESULT_EXIST = -7;
constexpr s32 CARD_RESULT_NOENT = -8;
constexpr s32 CARD_RESULT_INSSPACE = -9;
constexpr s32 CARD_RESULT_LIMIT = -11;
constexpr s32 CARD_RESULT_NAMETOOLONG = -12;
constexpr s32 CARD_RESULT_ENCODING = -13;
constexpr s32 CARD_RESULT_FATAL_ERROR = -128;

struct CARDFileInfo {
    s32 chan;
    s32 fileNo;
    s32 offset;
    s32 length;
    u16 iBlock;
};

struct CARDStat {
    char fileName[CARD_FILENAME_MAX];
    u32 length;
    u32 time;
    u8 gameName[4];
    u8 company[2];
    u8 bannerFormat;
    u32 iconAddr;
    u16 iconFormat;
    u16 iconSpeed;
    u32 commentAddr;
    u32 offsetBanner;
    u32 offsetBannerTlut;
    u32 offsetIcon[CARD_ICON_MAX];
    u32 offsetIconTlut;
    u32 offsetData;
};

void CARDInit(const char* game, const char* maker);
void CARDSetBasePath(const char* path, s32 chan);
s32 CARDGetResultCode(s32 chan);
s32 CARDFreeBlocks(s32 chan, s32* byteNotUsed, s32* filesNotUsed);
s32 CARDCheckEx(s32 chan, s32* xferBytes);
s32 CARDCheck(s32 chan);
int CARDProbe(s32 chan);
s32 CARDProbeEx(s32 chan, s32* memSize, s32* sectorSize);
s32 CARDMount(s32 chan, void* workArea, void* detachCallback);
s32 CARDFormat(s32 chan);
s32 CARDCreate(s32 chan, const char* fileName, u32 size, CARDFileInfo* fileInfo);
s32 CARDOpen(s32 chan, const char* fileName, CARDFileInfo* fileInfo);
s32 CARDClose(CARDFileInfo* fileInfo);
s32 CARDRead(CARDFileInfo* fileInfo, void* buf, s32 length, s32 offset);
s32 CARDWrite(CARDFileInfo* fileInfo, const void* buf, s32 length, s32 offset);
s32 CARDDelete(s32 chan, const char* fileName);
s32 CARDGetStatus(s32 chan, s32 fileNo, CARDStat* stat);
s32 CARDSetStatus(s32 chan, s32 fileNo, const CARDStat* stat);
}  // namespace WiiUCard
