// disc.cpp - a "virtual disc" built from the folder Dolphin extracted.
//
// The game reads the disc by position ("give me 0x8000 bytes at offset X").
// The disc's file table (sys/fst.bin) says which file lives at which offset,
// so each read is answered from the matching file in files/, without ever
// rebuilding a disc image.
#include "ppc.h"
#include "ios.h"
#include "disc.h"
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>
#include <map>
#include <algorithm>

namespace {
struct Range { uint64_t start, size; std::string path; };   // a host file mapped onto the disc

std::string g_root;                 // .../smg2/
std::vector<Range> g_ranges;        // sorted by start
std::vector<uint8_t> g_fst, g_bi2, g_boot;
bool g_logDisc = std::getenv("G2_LOG_DISC") != nullptr;
// Developer testing only: treat missing sound files as silence instead of a disc error.
bool g_devSilentAudio = std::getenv("G2_DEV_SILENT_MISSING_AUDIO") != nullptr;

std::vector<uint8_t> read_all(const std::string& p) {
    std::vector<uint8_t> d;
    if (FILE* f = std::fopen(p.c_str(), "rb")) {
        uint8_t buf[65536]; size_t n;
        while ((n = std::fread(buf, 1, sizeof buf, f)) > 0) d.insert(d.end(), buf, buf + n);
        std::fclose(f);
    }
    return d;
}
uint32_t be32(const std::vector<uint8_t>& d, size_t o) { return (uint32_t)d[o] << 24 | d[o + 1] << 16 | d[o + 2] << 8 | d[o + 3]; }
uint64_t file_size(const std::string& p) {
    FILE* f = std::fopen(p.c_str(), "rb"); if (!f) return 0;
    std::fseek(f, 0, SEEK_END); long long s = ftell(f); std::fclose(f); return (uint64_t)s;
}

// Walk the file table and record where every file sits on the disc.
void map_fst() {
    if (g_fst.size() < 12) return;
    uint32_t count = be32(g_fst, 8);
    size_t names = (size_t)count * 12;
    std::vector<std::pair<uint32_t, std::string>> dirs = {{count, ""}};   // (end index, path)
    for (uint32_t i = 1; i < count; i++) {
        while (dirs.size() > 1 && i >= dirs.back().first) dirs.pop_back();
        uint32_t w0 = be32(g_fst, i * 12), w1 = be32(g_fst, i * 12 + 4), w2 = be32(g_fst, i * 12 + 8);
        std::string name;
        for (size_t p = names + (w0 & 0xFFFFFF); p < g_fst.size() && g_fst[p]; p++) name += (char)g_fst[p];
        if (w0 >> 24) dirs.push_back({w2, dirs.back().second + name + "/"});
        else g_ranges.push_back({(uint64_t)w1 << 2, w2, g_root + "files/" + dirs.back().second + name});
    }
}
}  // namespace

bool disc_open(const std::string& sysFolder) {
    // sysFolder is the folder holding main.dol, i.e. .../smg2/sys/
    g_root = sysFolder.substr(0, sysFolder.size() - 4);   // strip "sys/"
    g_boot = read_all(sysFolder + "boot.bin");
    g_bi2  = read_all(sysFolder + "bi2.bin");
    g_fst  = read_all(sysFolder + "fst.bin");
    if (g_boot.size() < 0x440 || g_fst.empty()) {
        std::fprintf(stderr, "[disc] boot.bin or fst.bin missing in %s\n", sysFolder.c_str());
        return false;
    }
    uint64_t dolOff = (uint64_t)be32(g_boot, 0x420) << 2, fstOff = (uint64_t)be32(g_boot, 0x424) << 2;
    g_ranges.push_back({0, 0x440, sysFolder + "boot.bin"});
    g_ranges.push_back({0x440, 0x2000, sysFolder + "bi2.bin"});
    g_ranges.push_back({0x2440, file_size(sysFolder + "apploader.img"), sysFolder + "apploader.img"});
    g_ranges.push_back({dolOff, file_size(sysFolder + "main.dol"), sysFolder + "main.dol"});
    g_ranges.push_back({fstOff, g_fst.size(), sysFolder + "fst.bin"});
    map_fst();
    std::sort(g_ranges.begin(), g_ranges.end(), [](const Range& a, const Range& b) { return a.start < b.start; });
    std::fprintf(stderr, "[disc] virtual disc ready: %zu files from %s\n", g_ranges.size(), g_root.c_str());
    return true;
}

const std::vector<uint8_t>& disc_fst() { return g_fst; }
const std::vector<uint8_t>& disc_boot() { return g_boot; }

// Copy `len` bytes from disc position `off` into game memory at `dst`.
bool disc_read(uint64_t off, uint32_t len, uint32_t dst) {
    bool ok = true;
    auto it = std::upper_bound(g_ranges.begin(), g_ranges.end(), off, [](uint64_t o, const Range& r) { return o < r.start; });
    if (it != g_ranges.begin()) --it;
    uint64_t pos = off, end = off + len;
    std::vector<uint8_t> buf;
    while (pos < end) {
        while (it != g_ranges.end() && it->start + it->size <= pos) ++it;
        if (it == g_ranges.end() || it->start > pos) {          // gap between files: zeros
            uint64_t next = (it == g_ranges.end()) ? end : std::min<uint64_t>(end, it->start);
            std::memset(M(dst + (uint32_t)(pos - off)), 0, (size_t)(next - pos));
            pos = next; continue;
        }
        uint64_t n = std::min<uint64_t>(end, it->start + it->size) - pos;
        FILE* f = std::fopen(it->path.c_str(), "rb");
        if (!f) {
            bool audio = it->path.find("/AudioRes/Waves/") != std::string::npos || it->path.find("/AudioRes/Stream/") != std::string::npos;
            std::fprintf(stderr, "[disc] missing file: %s\n", it->path.c_str());
            std::memset(M(dst + (uint32_t)(pos - off)), 0, (size_t)n);
            if (!(audio && g_devSilentAudio)) ok = false;
        } else {
            buf.resize((size_t)n);
            std::fseek(f, (long)(pos - it->start), SEEK_SET);
            size_t got = std::fread(buf.data(), 1, (size_t)n, f);
            std::fclose(f);
            if (got < n) std::memset(buf.data() + got, 0, (size_t)(n - got));
            std::memcpy(M(dst + (uint32_t)(pos - off)), buf.data(), (size_t)n);
            if (g_logDisc) std::fprintf(stderr, "[disc] read %s +0x%llX (%llu bytes)\n", it->path.c_str(),
                                        (unsigned long long)(pos - it->start), (unsigned long long)n);
        }
        pos += n;
    }
    return ok;
}

// ---------------------------------------------------------------- /dev/di (the disc drive)
namespace {
constexpr int32_t DI_OK = 1;   // the drive's "transfer complete" answer

struct DiscDrive : IosDevice {
    int32_t ioctl(uint32_t cmd, uint32_t in, uint32_t, uint32_t out, uint32_t outLen) override {
        uint32_t op = cmd;
        switch (op) {
            case 0x12:   // Inquiry: drive model
                if (out && outLen >= 8) { std::memset(M(out), 0, outLen); st32(out, 0x00000002); st32(out + 4, 0x20060526); }
                return DI_OK;
            case 0x70:   // Read disc ID
                if (out) std::memcpy(M(out), g_boot.data(), std::min<uint32_t>(0x20, outLen));
                return DI_OK;
            case 0x71: { // Read: length and offset (in 4-byte units) come in the input buffer
                uint32_t len = ld32(in + 4); uint64_t off = (uint64_t)ld32(in + 8) << 2;
                return disc_read(off, len, out) ? DI_OK : 2;
            }
            case 0x7A:   // Cover status: disc inserted
                if (out && outLen >= 4) { std::memset(M(out), 0, outLen); st32(out, 2); }
                return DI_OK;
            case 0x88: case 0x95: case 0x96: case 0xE0:   // status registers / last error: all clear
                if (out && outLen >= 4) std::memset(M(out), 0, outLen);
                return DI_OK;
            case 0x8D: { // Unencrypted read (outside the game partition): same virtual disc
                uint32_t len = ld32(in + 4); uint64_t off = (uint64_t)ld32(in + 8) << 2;
                return disc_read(off, len, out) ? DI_OK : 2;
            }
            default:     // reset, motor, seek, cover interrupt, audio setup...: nothing to do
                if (g_logDisc) std::fprintf(stderr, "[disc] ioctl 0x%X ok\n", op);
                return DI_OK;
        }
    }
    int32_t ioctlv(uint32_t cmd, uint32_t, uint32_t, uint32_t) override {
        if (g_logDisc) std::fprintf(stderr, "[disc] ioctlv 0x%X ok\n", cmd);
        return DI_OK;   // 0x8B open game partition, etc.
    }
};

struct RegisterDisc {
    RegisterDisc() {
        ios_register_device("/dev/di", [](const std::string&, uint32_t) -> std::unique_ptr<IosDevice> { return std::make_unique<DiscDrive>(); });
    }
} s_registerDisc;
}  // namespace
