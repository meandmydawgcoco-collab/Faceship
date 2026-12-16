// ios.cpp - PC replacement for IOS, the Wii's second processor.
//
// On a real Wii the game sends requests ("open /dev/di", "read 32 KB from this
// file") to IOS through a mailbox and waits for an interrupt. Here, the game's
// IOS_Open / IOS_Read / IOS_Ioctl ... functions are replaced (see hle.txt) and
// each request is answered immediately by a device handler below.
#include <cstring>
#include "ppc.h"
#include "ios.h"
#include "events.h"
#include <cstdio>
#include <cstdlib>
#include <string>
#include <map>
#include <memory>

static bool g_logIos = std::getenv("G2_LOG_IOS") != nullptr || true;  // on while we bring things up

std::string guest_string(uint32_t a, size_t max) {
    std::string s;
    for (size_t i = 0; a && i < max; i++) { char ch = (char)ld8(a + (uint32_t)i); if (!ch) break; s += ch; }
    return s;
}

// ---------------------------------------------------------------- device registry
static std::map<std::string, DeviceFactory>& factories() { static std::map<std::string, DeviceFactory> f; return f; }
void ios_register_device(const char* path, DeviceFactory f) { factories()[path] = f; }

static std::map<int32_t, std::unique_ptr<IosDevice>> g_open;
static int32_t g_nextFd = 3;

// Default device: says "OK" to everything and logs it, so unknown requests are visible.
struct NullDevice : IosDevice {
    std::string path;
    explicit NullDevice(std::string p) : path(std::move(p)) {}
    int32_t ioctl(uint32_t cmd, uint32_t in, uint32_t inLen, uint32_t out, uint32_t outLen) override {
        std::fprintf(stderr, "[ios] %s: unhandled ioctl 0x%X (in %u bytes, out %u bytes) -> 0\n", path.c_str(), cmd, inLen, outLen);
        (void)in; (void)out; return 0;
    }
    int32_t ioctlv(uint32_t cmd, uint32_t nIn, uint32_t nIo, uint32_t vec) override {
        std::fprintf(stderr, "[ios] %s: unhandled ioctlv 0x%X (%u in, %u out) -> 0\n", path.c_str(), cmd, nIn, nIo);
        (void)vec; return 0;
    }
};

static IosDevice* dev(int32_t fd) { auto it = g_open.find(fd); return it == g_open.end() ? nullptr : it->second.get(); }

int32_t ios_open(const std::string& path, uint32_t mode) {
    std::unique_ptr<IosDevice> d;
    auto it = factories().find(path);
    if (it != factories().end()) d = it->second(path, mode);
    else {
        // longest registered prefix wins (e.g. "/title/..." files handled by the NAND device)
        size_t best = 0;
        for (auto& [k, f] : factories())
            if (k.back() == '/' && path.compare(0, k.size(), k) == 0 && k.size() > best) { best = k.size(); d = f(path, mode); }
    }
    int32_t fd;
    if (!d) {
        if (path.rfind("/dev/", 0) == 0) {
            std::fprintf(stderr, "[ios] open %s (mode %u): no handler yet, pretending it worked\n", path.c_str(), mode);
            d = std::make_unique<NullDevice>(path);
        } else {
            if (g_logIos) std::fprintf(stderr, "[ios] open %s (mode %u) -> not found\n", path.c_str(), mode);
            return -106;   // FS_ENOENT
        }
    }
    int32_t err = d->openResult();
    if (err < 0) { if (g_logIos) std::fprintf(stderr, "[ios] open %s -> %d\n", path.c_str(), err); return err; }
    fd = g_nextFd++;
    g_open[fd] = std::move(d);
    if (g_logIos) std::fprintf(stderr, "[ios] open %s (mode %u) -> fd %d\n", path.c_str(), mode, fd);
    return fd;
}

// ---------------------------------------------------------------- async completion
// Async requests finish immediately: call the game's callback(result, userdata).
static void complete(Ctx* c, uint32_t cb, int32_t result, uint32_t arg) {
    (void)c;
    if (!cb) return;
    // Like the Wii, the answer arrives a little later, as an interrupt.
    events_post([cb, result, arg](Ctx* ic) { call_guest(ic, cb, (uint32_t)result, arg); });
}

// A request that stays pending (like the power-button event hook) is parked here.
struct Pending { uint32_t cb, arg; };
static std::map<int32_t, Pending> g_parked;

#define HLE(name) void HLE_##name(Ctx* c)
#define R(n) c->r[n]
#define RET(v) do { c->r[3] = (uint32_t)(int32_t)(v); return; } while (0)

HLE(IOS_Open)      { RET(ios_open(guest_string(R(3)), R(4))); }
HLE(IOS_OpenAsync) { uint32_t cb = R(5), arg = R(6); int32_t r = ios_open(guest_string(R(3)), R(4)); complete(c, cb, r, arg); RET(0); }

static int32_t do_close(int32_t fd) {
    auto it = g_open.find(fd);
    if (it == g_open.end()) return -4;
    if (g_logIos) std::fprintf(stderr, "[ios] close fd %d\n", fd);
    g_open.erase(it); return 0;
}
HLE(IOS_Close)      { RET(do_close((int32_t)R(3))); }
HLE(IOS_CloseAsync) { uint32_t cb = R(4), arg = R(5); int32_t r = do_close((int32_t)R(3)); complete(c, cb, r, arg); RET(0); }

static int32_t do_read(int32_t fd, uint32_t buf, uint32_t len)  { IosDevice* d = dev(fd); return d ? d->read(buf, len) : -4; }
static int32_t do_write(int32_t fd, uint32_t buf, uint32_t len) { IosDevice* d = dev(fd); return d ? d->write(buf, len) : -4; }
static int32_t do_seek(int32_t fd, int32_t off, int32_t whence) { IosDevice* d = dev(fd); return d ? d->seek(off, whence) : -4; }
HLE(IOS_Read)       { RET(do_read((int32_t)R(3), R(4), R(5))); }
HLE(IOS_ReadAsync)  { uint32_t cb = R(6), arg = R(7); int32_t r = do_read((int32_t)R(3), R(4), R(5)); complete(c, cb, r, arg); RET(0); }
HLE(IOS_Write)      { RET(do_write((int32_t)R(3), R(4), R(5))); }
HLE(IOS_WriteAsync) { uint32_t cb = R(6), arg = R(7); int32_t r = do_write((int32_t)R(3), R(4), R(5)); complete(c, cb, r, arg); RET(0); }
HLE(IOS_Seek)       { RET(do_seek((int32_t)R(3), (int32_t)R(4), (int32_t)R(5))); }
HLE(IOS_SeekAsync)  { uint32_t cb = R(6), arg = R(7); int32_t r = do_seek((int32_t)R(3), (int32_t)R(4), (int32_t)R(5)); complete(c, cb, r, arg); RET(0); }

HLE(IOS_Ioctl) {
    IosDevice* d = dev((int32_t)R(3));
    int32_t r = d ? d->ioctl(R(4), R(5), R(6), R(7), R(8)) : -4;
    RET(r == IOS_PENDING ? 0 : r);
}
HLE(IOS_IoctlAsync) {
    int32_t fd = (int32_t)R(3); uint32_t cb = R(9), arg = R(10);
    IosDevice* d = dev(fd);
    if (!d) { complete(c, cb, -4, arg); RET(0); }
    int32_t r = d->ioctl(R(4), R(5), R(6), R(7), R(8));
    if (r == IOS_PENDING) { g_parked[fd] = {cb, arg}; RET(0); }
    complete(c, cb, r, arg); RET(0);
}
HLE(IOS_Ioctlv) {
    IosDevice* d = dev((int32_t)R(3));
    int32_t r = d ? d->ioctlv(R(4), R(5), R(6), R(7)) : -4;
    RET(r == IOS_PENDING ? 0 : r);
}
HLE(IOS_IoctlvAsync) {
    int32_t fd = (int32_t)R(3); uint32_t cb = R(8), arg = R(9);
    IosDevice* d = dev(fd);
    if (!d) { complete(c, cb, -4, arg); RET(0); }
    int32_t r = d->ioctlv(R(4), R(5), R(6), R(7));
    if (r == IOS_PENDING) { g_parked[fd] = {cb, arg}; RET(0); }
    complete(c, cb, r, arg); RET(0);
}
HLE(IOS_IoctlvReboot) {
    std::fprintf(stderr, "[ios] IOS_IoctlvReboot (system reboot request) ignored\n");
    RET(0);
}

// ---------------------------------------------------------------- simple system devices
// /dev/stm: power / reset button events and screen dimming.
struct StmEventHook : IosDevice {
    int32_t ioctl(uint32_t cmd, uint32_t, uint32_t, uint32_t, uint32_t) override {
        if (cmd == 0x1000) return IOS_PENDING;  // "tell me when the power button is pressed": never, for now
        return 0;
    }
};
struct StmImmediate : IosDevice {
    int32_t ioctl(uint32_t cmd, uint32_t, uint32_t, uint32_t out, uint32_t outLen) override {
        if (out && outLen >= 4) st32(out, 0);
        (void)cmd; return 0;   // shutdown/reset/VI-dim requests all just succeed
    }
};

// The Wii's built-in Bluetooth adapter (Wii Remotes). Until controller input is
// replaced at a higher level, it behaves like an adapter with nothing paired:
// requests are accepted and never answered, so the Bluetooth stack just waits.
struct BluetoothAdapter : IosDevice {
    int32_t ioctl(uint32_t, uint32_t, uint32_t, uint32_t, uint32_t) override { return IOS_PENDING; }
    int32_t ioctlv(uint32_t, uint32_t, uint32_t, uint32_t) override { return IOS_PENDING; }
};

// /dev/es: the Wii's title manager. Games ask it "which game am I?" and
// "where is my save folder?"; the NAND library builds every save path from
// the answer (without it, saves go to "/GameData.bin" and fail).
static const uint64_t kTitleId = 0x0001000053423445ull;   // 00010000-SB4E
struct TitleManager : IosDevice {
    int32_t ioctlv(uint32_t cmd, uint32_t nIn, uint32_t nOut, uint32_t vec) override {
        auto out = [&](uint32_t i) { return iovec(vec, nIn + i); };
        switch (cmd) {
            case 0x07:   // device ID
                if (nOut >= 1) st32(out(0).addr, 0x0403AC68);
                return 0;
            case 0x20:   // title ID of the running game
                if (nOut >= 1) { st32(out(0).addr, (uint32_t)(kTitleId >> 32)); st32(out(0).addr + 4, (uint32_t)kTitleId); }
                return 0;
            case 0x1D: { // data folder of a title
                uint64_t id = kTitleId;
                if (nIn >= 1) id = (uint64_t)ld32(iovec(vec, 0).addr) << 32 | ld32(iovec(vec, 0).addr + 4);
                char path[64];
                std::snprintf(path, sizeof path, "/title/%08x/%08x/data", (unsigned)(id >> 32), (unsigned)id);
                if (nOut >= 1) { IoVec o = out(0); for (uint32_t i = 0; i < o.len; i++) st8(o.addr + i, i < std::strlen(path) + 1 ? (uint8_t)path[i] : 0); }
                return 0;
            }
            case 0x16:   // "consumption" (time limits on rented titles): none
                if (nOut >= 2) st32(out(1).addr, 0);
                else if (nOut >= 1) st32(out(0).addr, 0);
                return 0;
            case 0x1B:   // ticket of the inserted disc: an empty one is fine
                if (nOut >= 1) { IoVec o = out(0); for (uint32_t i = 0; i < o.len; i++) st8(o.addr + i, 0); }
                return 0;
            default:
                std::fprintf(stderr, "[ios] /dev/es: unhandled ioctlv 0x%X (%u in, %u out) -> 0\n", cmd, nIn, nOut);
                return 0;
        }
    }
};

static struct RegisterSystemDevices {
    RegisterSystemDevices() {
        ios_register_device("/dev/usb/oh1/57e/305", [](const std::string&, uint32_t) -> std::unique_ptr<IosDevice> { return std::make_unique<BluetoothAdapter>(); });
        ios_register_device("/dev/es", [](const std::string&, uint32_t) -> std::unique_ptr<IosDevice> { return std::make_unique<TitleManager>(); });
        ios_register_device("/dev/stm/eventhook", [](const std::string&, uint32_t) -> std::unique_ptr<IosDevice> { return std::make_unique<StmEventHook>(); });
        ios_register_device("/dev/stm/immediate", [](const std::string&, uint32_t) -> std::unique_ptr<IosDevice> { return std::make_unique<StmImmediate>(); });
    }
} s_registerSystemDevices;
