// nand.cpp - the Wii's internal storage (NAND), kept in a folder on the PC.
//
// Save files and system settings live on the Wii's NAND chip, which games use
// through IOS: "/dev/fs" for folders and file info, and opening a path such as
// /title/00010000/53423445/data/GameData.bin for reading and writing.
// Here every NAND path maps to a file under:
//   Windows: %LOCALAPPDATA%\Galaxy2Recomp\nand\...      (override: G2_NAND_DIR)
//   Linux:   ~/.local/share/galaxy2recomp/nand/...
#include <ctime>
#include "ppc.h"
#include "ios.h"
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <vector>
#include <string>
#include <algorithm>
#include <cstring>

namespace fs = std::filesystem;

namespace {
constexpr int32_t FS_OK = 0, FS_EINVAL = -101, FS_EACCESS = -102, FS_EEXIST = -105, FS_ENOENT = -106;

fs::path nand_root() {
    static fs::path root = [] {
        fs::path p;
        if (const char* o = std::getenv("G2_NAND_DIR")) p = o;
#ifdef _WIN32
        else if (const char* l = std::getenv("LOCALAPPDATA")) p = fs::path(l) / "Galaxy2Recomp" / "nand";
#endif
        else if (const char* h = std::getenv("HOME")) p = fs::path(h) / ".local" / "share" / "galaxy2recomp" / "nand";
        else p = "nand";
        std::error_code ec; fs::create_directories(p, ec);
        std::fprintf(stderr, "[nand] save folder: %s\n", p.string().c_str());
        return p;
    }();
    return root;
}

// ---------------------------------------------------------------- system settings (SYSCONF)
// A real Wii keeps its settings in /shared2/sys/SYSCONF. We write a fresh one
// on every start: widescreen (the game's own 16:9 mode), English, 60 Hz,
// progressive scan, stereo. G2_ASPECT=4:3 switches widescreen off.
}  // namespace
bool widescreen_enabled() {
    const char* a = std::getenv("G2_ASPECT");
    return !(a && std::string(a) == "4:3");
}

namespace {
void write_sysconf() {
    std::vector<uint8_t> f(0x4000, 0);
    struct Item { const char* name; int type; uint32_t value; };
    const Item items[] = {
        {"IPL.AR",  3, widescreen_enabled() ? 1u : 0u},   // aspect ratio: 1 = 16:9
        {"IPL.LNG", 3, 1},                                   // language: English
        {"IPL.E60", 3, 1},                                   // 60 Hz
        {"IPL.PGS", 3, 1},                                   // progressive scan
        {"IPL.SND", 3, 1},                                   // stereo
        {"IPL.SSV", 3, 0},                                   // no screen saver
        {"BT.BAR",  3, 0},                                   // sensor bar below the TV
        {"BT.SENS", 5, 3},                                   // pointer sensitivity
        {"IPL.CB",  5, 0},                                   // clock bias
    };
    const int n = (int)(sizeof items / sizeof items[0]);
    std::memcpy(f.data(), "SCv0", 4);
    f[4] = 0; f[5] = (uint8_t)n;
    uint32_t pos = 6 + 2 * (n + 1);                          // entries start after the offset table
    for (int i = 0; i < n; i++) {
        f[6 + 2 * i] = (uint8_t)(pos >> 8); f[7 + 2 * i] = (uint8_t)pos;
        size_t len = std::strlen(items[i].name);
        f[pos++] = (uint8_t)(items[i].type << 5 | (len - 1));
        std::memcpy(&f[pos], items[i].name, len); pos += (uint32_t)len;
        int bytes = items[i].type == 5 ? 4 : 1;
        for (int b = bytes - 1; b >= 0; b--) f[pos++] = (uint8_t)(items[i].value >> (8 * b));
    }
    f[6 + 2 * n] = (uint8_t)(pos >> 8); f[7 + 2 * n] = (uint8_t)pos;   // end of the last entry
    std::memcpy(&f[0x3FFC], "SCed", 4);
    fs::path p = nand_root() / "shared2" / "sys";
    std::error_code ec; fs::create_directories(p, ec);
    std::ofstream(p / "SYSCONF", std::ios::binary).write((const char*)f.data(), (std::streamsize)f.size());
    std::fprintf(stderr, "[nand] system settings written: %s, English, 60 Hz\n", widescreen_enabled() ? "16:9 widescreen" : "4:3");
}

// NAND path -> PC path. Paths with ".." are refused so nothing outside the save folder is touched.
bool host_path(const std::string& nandPath, fs::path& out) {
    if (nandPath.empty() || nandPath[0] != '/' || nandPath.find("..") != std::string::npos) return false;
    out = nand_root() / fs::path(nandPath.substr(1));
    return true;
}

std::string path_at(uint32_t a) { return guest_string(a, 64); }

// ---------------------------------------------------------------- an open NAND file
struct NandFile : IosDevice {
    fs::path path;
    std::vector<uint8_t> data;
    uint32_t pos = 0, mode;
    bool exists = false, dirty = false;
    NandFile(const std::string& nandPath, uint32_t m) : mode(m) {
        if (!host_path(nandPath, path)) return;
        std::error_code ec;
        if (!fs::is_regular_file(path, ec)) return;
        std::ifstream f(path, std::ios::binary);
        data.assign(std::istreambuf_iterator<char>(f), {});
        exists = true;
    }
    ~NandFile() override { flush(); }
    void flush() {
        if (!dirty) return;
        std::ofstream f(path, std::ios::binary | std::ios::trunc);
        f.write((const char*)data.data(), (std::streamsize)data.size());
        dirty = false;
    }
    int32_t openResult() override { return exists ? FS_OK : FS_ENOENT; }
    int32_t read(uint32_t buf, uint32_t len) override {
        if (!(mode & 1)) return FS_EACCESS;
        uint32_t n = pos < data.size() ? std::min<uint32_t>(len, (uint32_t)data.size() - pos) : 0;
        for (uint32_t i = 0; i < n; i++) st8(buf + i, data[pos + i]);
        pos += n; return (int32_t)n;
    }
    int32_t write(uint32_t buf, uint32_t len) override {
        if (!(mode & 2)) return FS_EACCESS;
        if (pos + len > data.size()) data.resize(pos + len);
        for (uint32_t i = 0; i < len; i++) data[pos + i] = ld8(buf + i);
        pos += len; dirty = true; return (int32_t)len;
    }
    int32_t seek(int32_t off, int32_t whence) override {
        int64_t base = whence == 0 ? 0 : whence == 1 ? pos : (int64_t)data.size();
        int64_t np = base + off;
        if (np < 0 || np > (int64_t)data.size()) return FS_EINVAL;
        pos = (uint32_t)np; return (int32_t)pos;
    }
    int32_t ioctl(uint32_t cmd, uint32_t, uint32_t, uint32_t out, uint32_t outLen) override {
        if (cmd == 11 && out && outLen >= 8) {   // file stats: size, position
            st32(out, (uint32_t)data.size()); st32(out + 4, pos); return FS_OK;
        }
        return FS_EINVAL;
    }
};

// ---------------------------------------------------------------- /dev/fs: folders and file info
struct FileSystem : IosDevice {
    int32_t ioctl(uint32_t cmd, uint32_t in, uint32_t, uint32_t out, uint32_t outLen) override {
        fs::path p, q; std::error_code ec;
        switch (cmd) {
            case 2:   // stats of the whole NAND (free space): report plenty
                if (out && outLen >= 28) { std::memset(M(out), 0, outLen); st32(out, 0x4000); st32(out + 4, 0x10000); st32(out + 8, 0x1000); }
                return FS_OK;
            case 3: case 9: {   // create folder / create file: owner u32, group u16, path[64], permissions
                std::string np = path_at(in + 6);
                if (!host_path(np, p)) { std::fprintf(stderr, "[nand] create %s refused (bad path)\n", np.c_str()); return FS_EINVAL; }
                if (fs::exists(p, ec)) return FS_EEXIST;
                if (!fs::exists(p.parent_path(), ec)) { std::fprintf(stderr, "[nand] create %s: folder missing\n", np.c_str()); return FS_ENOENT; }
                if (cmd == 3) fs::create_directory(p, ec); else std::ofstream(p, std::ios::binary);
                std::fprintf(stderr, "[nand] created %s %s\n", cmd == 3 ? "folder" : "file", np.c_str());
                return FS_OK;
            }
            case 5: return FS_OK;   // set attributes: accepted
            case 6: {               // get attributes of a path
                std::string np = path_at(in);
                if (!host_path(np, p) || !fs::exists(p, ec)) return FS_ENOENT;
                if (out && outLen >= 76) {
                    std::memset(M(out), 0, outLen);
                    st32(out, 0x1000); st16(out + 4, 0x3031);          // owner, group ("01")
                    for (size_t i = 0; i < np.size() && i < 63; i++) st8(out + 6 + (uint32_t)i, (uint8_t)np[i]);
                    st8(out + 70, 3); st8(out + 71, 3); st8(out + 72, 3); // read+write for everyone
                }
                return FS_OK;
            }
            case 7: {               // delete
                std::string np = path_at(in);
                if (!host_path(np, p) || !fs::exists(p, ec)) return FS_ENOENT;
                fs::remove_all(p, ec);
                std::fprintf(stderr, "[nand] deleted %s\n", np.c_str());
                return FS_OK;
            }
            case 8: {               // rename: from[64], to[64]
                if (!host_path(path_at(in), p) || !host_path(path_at(in + 64), q)) return FS_EINVAL;
                if (!fs::exists(p, ec)) return FS_ENOENT;
                fs::rename(p, q, ec);
                return ec ? FS_EINVAL : FS_OK;
            }
            case 10: return FS_OK;
            default:
                std::fprintf(stderr, "[nand] /dev/fs ioctl %u not handled\n", cmd);
                return FS_EINVAL;
        }
    }
    int32_t ioctlv(uint32_t cmd, uint32_t nIn, uint32_t, uint32_t vec) override {
        fs::path p; std::error_code ec;
        if (cmd == 4) {             // read folder: in = path (+ max count); out = (names) + count
            IoVec vp = iovec(vec, 0);
            if (!host_path(guest_string(vp.addr, 64), p) || !fs::is_directory(p, ec)) return FS_ENOENT;
            std::vector<std::string> names;
            for (auto& e : fs::directory_iterator(p, ec)) names.push_back(e.path().filename().string());
            if (nIn == 1) { st32(iovec(vec, 1).addr, (uint32_t)names.size()); return FS_OK; }   // just count
            IoVec outNames = iovec(vec, 2), outCount = iovec(vec, 3);
            uint32_t maxN = ld32(iovec(vec, 1).addr), a = outNames.addr, n = 0;
            for (auto& nm : names) {
                if (n >= maxN || a + nm.size() + 1 > outNames.addr + outNames.len) break;
                for (char ch : nm) st8(a++, (uint8_t)ch);
                st8(a++, 0); n++;
            }
            st32(outCount.addr, n);
            return FS_OK;
        }
        if (cmd == 12) {            // usage of a folder: clusters, files
            IoVec vp = iovec(vec, 0);
            uint64_t bytes = 0; uint32_t files = 0;
            if (host_path(guest_string(vp.addr, 64), p) && fs::is_directory(p, ec))
                for (auto& e : fs::recursive_directory_iterator(p, ec)) { files++; if (e.is_regular_file(ec)) bytes += e.file_size(ec); }
            st32(iovec(vec, 1).addr, (uint32_t)((bytes + 0x3FFF) / 0x4000));
            st32(iovec(vec, 2).addr, files);
            return FS_OK;
        }
        std::fprintf(stderr, "[nand] /dev/fs ioctlv %u not handled\n", cmd);
        return FS_EINVAL;
    }
};

// "Copy save from Dolphin" (PC menu): takes Galaxy 2's save from Dolphin's Wii storage (where Dolphin's
// Tools > Import Wii Save puts a downloaded data.bin), keeping a dated backup of ours. Galaxy 2's
// save file has the same layout in every region, so a USA, European or Korean/Japanese save works.
// Returns a message for the menu; ok tells whether anything was copied.
std::string import_dolphin_save(bool& ok) {
    ok = false;
    std::vector<fs::path> roots;
    if (const char* a = std::getenv("APPDATA")) roots.push_back(fs::path(a) / "Dolphin Emulator");
    if (const char* u = std::getenv("USERPROFILE")) {
        roots.push_back(fs::path(u) / "Documents" / "Dolphin Emulator");
        roots.push_back(fs::path(u) / "OneDrive" / "Documents" / "Dolphin Emulator");
    }
    const char* ids[] = {"53423445", "53423450", "5342344a", "5342344b"};   // SB4E (USA), SB4P (Europe), SB4J, SB4K
    const char* names[] = {"USA", "European", "Japanese", "Korean"};
    std::error_code ec;
    for (auto& r : roots)
        for (int i = 0; i < 4; i++) {
            fs::path src = r / "Wii" / "title" / "00010000" / ids[i] / "data" / "GameData.bin";
            if (!fs::exists(src, ec)) continue;
            fs::path dir = nand_root() / "title" / "00010000" / "53423445" / "data";
            fs::create_directories(dir, ec);
            fs::path dst = dir / "GameData.bin";
            if (fs::exists(dst, ec)) {
                std::time_t t = std::time(nullptr); char stamp[32];
                std::strftime(stamp, sizeof stamp, "%Y%m%d-%H%M%S", std::localtime(&t));
                fs::copy_file(dst, dir / ("GameData.backup-" + std::string(stamp) + ".bin"), fs::copy_options::overwrite_existing, ec);
                if (ec) return "Could not back up your current save, so nothing was changed.";
            }
            fs::copy_file(src, dst, fs::copy_options::overwrite_existing, ec);
            if (ec) return "Could not copy the save: " + ec.message();
            ok = true;
            std::fprintf(stderr, "[nand] copied the %s save from %s\n", names[i], src.string().c_str());
            return std::string("Copied the ") + names[i] + " save from Dolphin. Your old save was backed up next to it. Restart the game to load it.";
        }
    return "No Galaxy 2 save found in Dolphin. In Dolphin: Tools > Import Wii Save..., pick the save file, then try again.";
}

struct RegisterNand {
    RegisterNand() {
        write_sysconf();
        // The game's own save folder, made when a game is installed on a real Wii.
        std::error_code ec; fs::create_directories(nand_root() / "title" / "00010000" / "53423445" / "data", ec);
        // A scratch folder every Wii has; IOS empties it at power-on. Games
        // write saves there first and then move them into place.
        fs::remove_all(nand_root() / "tmp", ec);
        fs::create_directories(nand_root() / "tmp", ec);
        fs::create_directories(nand_root() / "meta", ec);
        ios_register_device("/dev/fs", [](const std::string&, uint32_t) -> std::unique_ptr<IosDevice> { return std::make_unique<FileSystem>(); });
        for (const char* prefix : {"/title/", "/shared2/", "/tmp/", "/meta/", "/sys/"})
            ios_register_device(prefix, [](const std::string& path, uint32_t mode) -> std::unique_ptr<IosDevice> { return std::make_unique<NandFile>(path, mode); });
    }
} s_registerNand;
}  // namespace
std::string nand_import_dolphin_save(bool& ok) { return import_dolphin_save(ok); }
