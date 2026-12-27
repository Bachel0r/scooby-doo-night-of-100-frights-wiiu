// Night of 100 Frights: the game's code and data sections come from the player's own disc, never from this exe.
//
// The translation was built from the disc's sys/main.dol. This checks the player's copy against the SHA-256 the build
// pinned (scooby_logic_dol_sha256.inc, written by tools/build-no100f.ps1) and copies its sections into guest memory.
// It replaces the translator's embedded data_sections_init.cpp.
#include "memory.h"
#include "runtime_config.h"
#include "runtime_log.h"
#include "system_bridge.h"
#if defined(__WIIU__)
#include "native_log.h"
bool WiiUInstalled();  // wiiu/runtime/fsa_direct.cpp
#include <coreinit/filesystem_fsa.h>
#include <coreinit/memdefaultheap.h>
#endif

#if !defined(__WIIU__)
#include <SDL3/SDL_messagebox.h>
#endif
#include <array>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

namespace {

#include "scooby_logic_dol_sha256.inc"  // kLogicDolSha256: hex SHA-256 of the main.dol the build translated

namespace fs = std::filesystem;

#if defined(__WIIU__)
constexpr const char* kCemuProbeFlag =
    "/vol/external01/wiiu/apps/scooby_refrightened_wiiu/cemu_skip_early_dol_probe.flag";
const char* CemuDolPath() {
    return WiiUInstalled() ? "/vol/content/Disc/DATA/sys/main.dol"
                           : "/vol/external01/wiiu/apps/scooby_refrightened_wiiu/Disc/DATA/sys/main.dol";
}

bool CemuFsaDolProbeRequested() {
    if (WiiUInstalled()) return true;  // the short way fits the package too
    if (std::FILE* file = std::fopen(kCemuProbeFlag, "rb")) {
        std::fclose(file);
        return true;
    }
    return false;
}

bool ReadCemuDolWithFsa(std::vector<uint8_t>& dol) {
    WiiUNativeLog("dol-loader: CEMU FSA BEGIN client");
    FSAInit();
    const FSAClientHandle client = FSAAddClient(nullptr);
    if (client < 0) {
        WiiUNativeLog("dol-loader: CEMU FSA client FAILED %d", static_cast<int>(client));
        return false;
    }

    FSAFileHandle file = 0;
    const FSError opened = FSAOpenFileEx(client, CemuDolPath(), "r", static_cast<FSMode>(0),
                                         FS_OPEN_FLAG_NONE, 0, &file);
    if (opened < 0) {
        WiiUNativeLog("dol-loader: CEMU FSA open FAILED %d", static_cast<int>(opened));
        FSADelClient(client);
        return false;
    }

    FSAStat stat{};
    const FSError stated = FSAGetStatFile(client, file, &stat);
    if (stated < 0 || stat.size < 0x100) {
        WiiUNativeLog("dol-loader: CEMU FSA stat FAILED result=%d size=%u",
                      static_cast<int>(stated), static_cast<unsigned>(stat.size));
        FSACloseFile(client, file);
        FSADelClient(client);
        return false;
    }

    void* aligned = MEMAllocFromDefaultHeapEx(stat.size, 0x40);
    if (aligned == nullptr) {
        WiiUNativeLog("dol-loader: CEMU FSA allocation FAILED size=%u",
                      static_cast<unsigned>(stat.size));
        FSACloseFile(client, file);
        FSADelClient(client);
        return false;
    }

    WiiUNativeLog("dol-loader: CEMU FSA reading size=%u", static_cast<unsigned>(stat.size));
    const FSError read = FSAReadFile(client, aligned, 1, stat.size, file, FSA_READ_FLAG_NONE);
    const bool readAll = read == static_cast<FSError>(stat.size);
    if (readAll) {
        const auto* bytes = static_cast<const uint8_t*>(aligned);
        dol.assign(bytes, bytes + stat.size);
    } else {
        WiiUNativeLog("dol-loader: CEMU FSA read FAILED result=%d expected=%u",
                      static_cast<int>(read), static_cast<unsigned>(stat.size));
    }

    MEMFreeToDefaultHeap(aligned);
    FSACloseFile(client, file);
    FSADelClient(client);
    if (readAll) {
        WiiUNativeLog("dol-loader: CEMU FSA PASS size=%u", static_cast<unsigned>(dol.size()));
    }
    return readAll;
}
#endif

uint32_t Be32(const uint8_t* p) { return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3]; }

constexpr uint32_t RotateRight(uint32_t value, unsigned count) {
    return (value >> count) | (value << (32u - count));
}

void Sha256Block(std::array<uint32_t, 8>& state, const uint8_t* block) {
    static constexpr uint32_t k[64] = {
        0x428a2f98,0x71374491,0xb5c0fbcf,0xe9b5dba5,0x3956c25b,0x59f111f1,0x923f82a4,0xab1c5ed5,
        0xd807aa98,0x12835b01,0x243185be,0x550c7dc3,0x72be5d74,0x80deb1fe,0x9bdc06a7,0xc19bf174,
        0xe49b69c1,0xefbe4786,0x0fc19dc6,0x240ca1cc,0x2de92c6f,0x4a7484aa,0x5cb0a9dc,0x76f988da,
        0x983e5152,0xa831c66d,0xb00327c8,0xbf597fc7,0xc6e00bf3,0xd5a79147,0x06ca6351,0x14292967,
        0x27b70a85,0x2e1b2138,0x4d2c6dfc,0x53380d13,0x650a7354,0x766a0abb,0x81c2c92e,0x92722c85,
        0xa2bfe8a1,0xa81a664b,0xc24b8b70,0xc76c51a3,0xd192e819,0xd6990624,0xf40e3585,0x106aa070,
        0x19a4c116,0x1e376c08,0x2748774c,0x34b0bcb5,0x391c0cb3,0x4ed8aa4a,0x5b9cca4f,0x682e6ff3,
        0x748f82ee,0x78a5636f,0x84c87814,0x8cc70208,0x90befffa,0xa4506ceb,0xbef9a3f7,0xc67178f2
    };
    uint32_t w[64]{};
    for (unsigned i = 0; i < 16; ++i) w[i] = Be32(block + i * 4);
    for (unsigned i = 16; i < 64; ++i) {
        const uint32_t s0 = RotateRight(w[i - 15], 7) ^ RotateRight(w[i - 15], 18) ^ (w[i - 15] >> 3);
        const uint32_t s1 = RotateRight(w[i - 2], 17) ^ RotateRight(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    uint32_t a=state[0], b=state[1], c=state[2], d=state[3];
    uint32_t e=state[4], f=state[5], g=state[6], h=state[7];
    for (unsigned i = 0; i < 64; ++i) {
        const uint32_t s1 = RotateRight(e, 6) ^ RotateRight(e, 11) ^ RotateRight(e, 25);
        const uint32_t choice = (e & f) ^ (~e & g);
        const uint32_t t1 = h + s1 + choice + k[i] + w[i];
        const uint32_t s0 = RotateRight(a, 2) ^ RotateRight(a, 13) ^ RotateRight(a, 22);
        const uint32_t majority = (a & b) ^ (a & c) ^ (b & c);
        const uint32_t t2 = s0 + majority;
        h=g; g=f; f=e; e=d+t1; d=c; c=b; b=a; a=t1+t2;
    }
    state[0]+=a; state[1]+=b; state[2]+=c; state[3]+=d;
    state[4]+=e; state[5]+=f; state[6]+=g; state[7]+=h;
}

std::string Sha256Hex(const std::vector<uint8_t>& data) {
    std::array<uint32_t, 8> state = {
        0x6a09e667,0xbb67ae85,0x3c6ef372,0xa54ff53a,
        0x510e527f,0x9b05688c,0x1f83d9ab,0x5be0cd19
    };
    size_t offset = 0;
    while (data.size() - offset >= 64) {
        Sha256Block(state, data.data() + offset);
        offset += 64;
    }
    uint8_t tail[128]{};
    const size_t remaining = data.size() - offset;
    std::memcpy(tail, data.data() + offset, remaining);
    tail[remaining] = 0x80;
    const size_t padded = remaining < 56 ? 64 : 128;
    const uint64_t bits = static_cast<uint64_t>(data.size()) * 8u;
    for (unsigned i = 0; i < 8; ++i) tail[padded - 1 - i] = static_cast<uint8_t>(bits >> (i * 8));
    Sha256Block(state, tail);
    if (padded == 128) Sha256Block(state, tail + 64);

    static const char* hex = "0123456789abcdef";
    std::string out;
    out.reserve(64);
    for (uint32_t word : state) {
        for (int shift = 28; shift >= 0; shift -= 4) out += hex[(word >> shift) & 15];
    }
    return out;
}

[[noreturn]] void Fail(const std::string& message) {
#if defined(__WIIU__)
    WiiUNativeLog("dol-loader: FAIL %s", message.c_str());
#else
    RT_LOG(RT_TAG_RUNTIME) << "[disc] " << message << std::endl;
#endif
#if defined(__WIIU__)
    ShowRuntimeFatalPopup("game data error", message);
#else
    SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "Scooby-Doo: Refrightened", message.c_str(), nullptr);
#endif
    std::exit(1);
}

}  // namespace

extern "C" void InitializeDataSections() {
    static bool done = false;
    if (done) return;
    done = true;

    std::vector<uint8_t> dol;
    std::string loadedPath;
#if defined(__WIIU__)
    if (CemuFsaDolProbeRequested()) {
        loadedPath = CemuDolPath();
        if (!ReadCemuDolWithFsa(dol)) {
            Fail("Cemu could not read the local game DOL through Cafe FSA.");
        }
    } else
#endif
    {
        const fs::path disc = RuntimeConfigFile::ResolvedDvdRoot();
        const fs::path path = disc / "sys" / "main.dol";
#if defined(__WIIU__)
        WiiUNativeLog("dol-loader: BEGIN open %s",
                      RuntimeConfigFile::PathToUtf8(path).c_str());
#endif
        std::ifstream f(path, std::ios::binary);
        if (disc.empty() || !f)
            Fail("No game disc is set up. Choose your Scooby-Doo! Night of 100 Frights (USA, GameCube) disc image in the launcher.");
        dol.assign(std::istreambuf_iterator<char>(f), {});
        loadedPath = RuntimeConfigFile::PathToUtf8(path);
    }
#if defined(__WIIU__)
    WiiUNativeLog("dol-loader: PASS read size=%u; BEGIN SHA-256",
                  static_cast<unsigned>(dol.size()));
#endif
    const std::string actualSha256 = Sha256Hex(dol);
#if defined(__WIIU__)
    WiiUNativeLog("dol-loader: PASS SHA-256 actual=%s", actualSha256.c_str());
#endif
    if (dol.size() < 0x100 || actualSha256 != kLogicDolSha256)
        Fail("This disc is not the copy this build expects (Scooby-Doo! Night of 100 Frights, USA, GameCube, GIHE78 "
             "revision 1). Set up a clean dump of that disc.");
    for (int k = 0; k < 18; ++k) {
        const uint32_t off = Be32(&dol[k * 4]), addr = Be32(&dol[0x48 + k * 4]), size = Be32(&dol[0x90 + k * 4]);
#if defined(__WIIU__)
        WiiUNativeLog("dol-loader: section %d off=%08X addr=%08X size=%08X",
                      k, off, addr, size);
#endif
        if (size == 0 || size_t(off) + size > dol.size() || !Memory::Contains(addr, size)) {
#if defined(__WIIU__)
            WiiUNativeLog("dol-loader: section %d SKIP", k);
#endif
            continue;
        }
        std::memcpy(Memory::GetPointer(addr, size), &dol[off], size);
#if defined(__WIIU__)
        WiiUNativeLog("dol-loader: section %d PASS", k);
#endif
    }
#if defined(__WIIU__)
    WiiUNativeLog("dol-loader: PASS all sections from %s", loadedPath.c_str());
#else
    RT_LOG(RT_TAG_RUNTIME) << "[disc] loaded game code and data from " << loadedPath << std::endl;
#endif
}

