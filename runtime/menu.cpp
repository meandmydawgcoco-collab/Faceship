// menu.cpp - the PC menu on top of the game (see menu.h).
//
// The menu is drawn into a picture of our own (an RGBA canvas, premultiplied
// alpha) which the window code lays over the game. Text uses Windows' own fonts
// (Segoe UI) through GDI. Cheats and "unstick" actions call the game's own
// functions (MR::getPlayerPos, MR::incPlayerLife, ...) once per game frame, from
// game code (wpad.cpp), where calling into the game is safe.
#include "menu.h"
#include "ppc.h"
#include "input.h"
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <map>
#include <string>
#include <vector>
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
std::string nand_import_dolphin_save(bool& ok);   // nand.cpp
#endif

namespace {
using Clock = std::chrono::steady_clock;
MenuSettings S;

// ------------------------------------------------------------------ files
std::string exe_dir() {
#ifdef _WIN32
    wchar_t w[MAX_PATH]; DWORD n = GetModuleFileNameW(nullptr, w, MAX_PATH);
    if (n && n < MAX_PATH) {
        std::wstring ws(w, n); size_t s = ws.find_last_of(L"\\/");
        ws = s == std::wstring::npos ? L"" : ws.substr(0, s + 1);
        int len = WideCharToMultiByte(CP_UTF8, 0, ws.c_str(), (int)ws.size(), nullptr, 0, nullptr, nullptr);
        std::string out(len, '\0'); WideCharToMultiByte(CP_UTF8, 0, ws.c_str(), (int)ws.size(), &out[0], len, nullptr, nullptr);
        return out;
    }
#endif
    return "";
}
std::string settings_path() { return exe_dir() + "galaxy2_settings.ini"; }

// ------------------------------------------------------------------ cheat codes (Gecko format)
// Only codes that change game DATA can work: in this PC version the game's program has been
// translated to PC code, so codes that patch the program (C2 "insert assembly", or writes into
// the program at 0x80004000-0x80643D20) have nothing to patch. Those are listed but marked.
struct CodeLine { uint32_t a, b; };
struct Code { std::string name, note; std::vector<CodeLine> lines; bool enabled = false, usable = true; std::string why; };
std::vector<Code> g_codes;
std::vector<std::string> g_enabledNames;   // from the settings file
std::string g_codesFile;
const uint32_t kCodeLo = 0x80004000u, kCodeHi = 0x80643D20u;

bool ram_ok(uint32_t a, uint32_t n) {
    return (a >= 0x80000000u && a + n <= 0x81800000u) || (a >= 0x90000000u && a + n <= 0x94000000u);
}
bool in_program(uint32_t a) { return a >= kCodeLo && a < kCodeHi; }

void check_code(Code& c) {
    for (size_t i = 0; i < c.lines.size(); i++) {
        uint32_t t = c.lines[i].a >> 24, kind = t & 0xEE, a = c.lines[i].a;
        bool po = t & 0x10;
        if (kind == 0x06) { i += (c.lines[i].b + 7) / 8; continue; }   // string write: data lines follow
        switch (kind) {
        case 0x00: case 0x02: case 0x04: case 0x20: case 0x22: case 0x24: case 0x26:
        case 0x28: case 0x2A: case 0x2C: case 0x2E:
            if (!po && kind <= 0x04 && in_program(0x80000000u + (a & 0x01FFFFFFu) + ((t & 1) ? 0x01000000u : 0))) {
                c.usable = false; c.why = "changes the game's program, which this PC version has translated"; return;
            }
            break;
        case 0x40: case 0x42: case 0x48: case 0x4A:
            if ((a & 0x00FFFFFFu) != 0) { c.usable = false; c.why = "uses a pointer form that is not supported yet"; return; }
            break;
        case 0xE0: case 0xE2: break;
        default:
            c.usable = false;
            c.why = (t == 0xC2 || t == 0xC0 || t == 0xC3) ? "inserts program code (a C2 code), which cannot work in this PC version"
                                                          : "uses a code type that is not supported";
            return;
        }
    }
}

void load_codes() {
    g_codes.clear();
    std::vector<std::string> paths = { exe_dir() + "cheats\\SB4E01.txt", exe_dir() + "cheats/SB4E01.txt", exe_dir() + "SB4E01.ini" };
    for (const std::string& p : paths) {
        FILE* f = std::fopen(p.c_str(), "rb");
        if (!f) continue;
        g_codesFile = p;
        char line[512]; bool hasSections = false, inGecko = true;
        std::vector<std::string> iniEnabled; bool inEnabled = false;
        while (std::fgets(line, sizeof line, f)) {
            std::string s = line;
            while (!s.empty() && (s.back() == '\n' || s.back() == '\r' || s.back() == ' ' || s.back() == '\t')) s.pop_back();
            size_t st = s.find_first_not_of(" \t"); if (st == std::string::npos) continue; s = s.substr(st);
            if (s[0] == '[') {
                if (!hasSections) { hasSections = true; }
                inGecko = s == "[Gecko]"; inEnabled = s == "[Gecko_Enabled]";
                continue;
            }
            if (inEnabled) { if (s[0] == '$') iniEnabled.push_back(s.substr(1)); continue; }
            if (!inGecko) continue;
            if (s[0] == '$') { Code c; c.name = s.substr(1); g_codes.push_back(c); continue; }
            if (s[0] == '*') { if (!g_codes.empty()) g_codes.back().note += (g_codes.back().note.empty() ? "" : " ") + s.substr(1); continue; }
            unsigned a, b;
            if (!g_codes.empty() && std::sscanf(s.c_str(), "%8x %8x", &a, &b) == 2) g_codes.back().lines.push_back({a, b});
        }
        std::fclose(f);
        for (Code& c : g_codes) {
            check_code(c);
            for (const std::string& n : g_enabledNames) if (n == c.name) c.enabled = c.usable;
            for (const std::string& n : iniEnabled) if (n == c.name) c.enabled = c.usable;
        }
        std::fprintf(stderr, "[menu] %zu cheat codes in %s\n", g_codes.size(), p.c_str());
        return;
    }
}

void run_code(const Code& c) {
    uint32_t ba = 0x80000000u, po = 0x80000000u;
    std::vector<bool> stack; bool exec = true;
    for (size_t i = 0; i < c.lines.size(); i++) {
        uint32_t a = c.lines[i].a, b = c.lines[i].b, t = a >> 24, kind = t & 0xEE;
        uint32_t base = (t & 0x10) ? po : ba;
        uint32_t addr = base + (a & 0x01FFFFFFu) + ((t & 1) ? 0x01000000u : 0);
        if (kind == 0x06) {   // string write: b bytes in the following lines
            uint32_t n = b, lines = (n + 7) / 8;
            if (exec && !in_program(addr) && ram_ok(addr, n))
                for (uint32_t k = 0; k < n; k++) {
                    const CodeLine& d = c.lines[i + 1 + k / 8];
                    uint32_t w = (k % 8) < 4 ? d.a : d.b;
                    st8(addr + k, (uint8_t)(w >> (24 - 8 * (k % 4))));
                }
            i += lines; continue;
        }
        if (kind >= 0x20 && kind <= 0x2E) {   // conditions
            uint32_t ca = base + (a & 0x01FFFFFEu) + ((t & 1) ? 0x01000000u : 0);
            if (a & 1) { if (!stack.empty()) { exec = stack.back(); stack.pop_back(); } }   // endif first
            bool cond = false;
            if (ram_ok(ca, 4)) {
                if (kind <= 0x26) {
                    uint32_t v = ld32(ca);
                    cond = kind == 0x20 ? v == b : kind == 0x22 ? v != b : kind == 0x24 ? v > b : v < b;
                } else {
                    uint32_t v = ld16(ca) & ~(b >> 16) & 0xFFFF, w = b & 0xFFFF;
                    cond = kind == 0x28 ? v == w : kind == 0x2A ? v != w : kind == 0x2C ? v > w : v < w;
                }
            }
            stack.push_back(exec); exec = exec && cond;
            continue;
        }
        if (kind == 0xE0) {   // full terminator
            stack.clear(); exec = true;
            if (b >> 16) ba = b & 0xFFFF0000u;
            if (b & 0xFFFF) po = b << 16;
            continue;
        }
        if (kind == 0xE2) {   // endif (N times)
            for (uint32_t k = 0; k < (a & 0xFF) && !stack.empty(); k++) { exec = stack.back(); stack.pop_back(); }
            continue;
        }
        if (!exec) continue;
        switch (kind) {
        case 0x00: { uint32_t n = (b >> 16) + 1; if (!in_program(addr) && ram_ok(addr, n)) for (uint32_t k = 0; k < n; k++) st8(addr + k, (uint8_t)b); break; }
        case 0x02: { uint32_t n = (b >> 16) + 1; if (!in_program(addr) && ram_ok(addr, 2 * n)) for (uint32_t k = 0; k < n; k++) st16(addr + 2 * k, (uint16_t)b); break; }
        case 0x04: if (!in_program(addr) && ram_ok(addr, 4)) st32(addr, b); break;
        case 0x40: if (ram_ok(b, 4)) ba = ld32(b); break;
        case 0x42: ba = b; break;
        case 0x48: if (ram_ok(b, 4)) po = ld32(b); break;
        case 0x4A: po = b; break;
        default: break;
        }
    }
}

// ------------------------------------------------------------------ settings file
void save_settings() {
    FILE* f = std::fopen(settings_path().c_str(), "wb");
    if (!f) return;
    std::fprintf(f, "# Super Mario Galaxy 2 PC recomp settings (written by the in-game menu: L3+R3 or F1)\n");
    auto B = [&](const char* k, bool v) { std::fprintf(f, "%s=%d\n", k, v ? 1 : 0); };
    auto I = [&](const char* k, int v) { std::fprintf(f, "%s=%d\n", k, v); };
    B("fullscreen", S.fullscreen); B("vsync", S.vsync); I("scale", S.scale); B("widescreen", S.widescreen);
    B("stretch", S.stretch); B("show_fps", S.showFps); B("texture_pack", S.texturePack); B("software_renderer", S.software);
    I("volume", S.volume); B("mute", S.mute); B("mute_in_background", S.muteInBackground); B("force_audio", S.forceAudio);
    I("pointer_speed", S.pointerSpeed); I("deadzone", S.deadzone); B("invert_pointer_y", S.invertPointerY);
    I("game_speed", S.gameSpeed); B("pause_in_background", S.pauseInBackground); B("messages", S.messages);
    B("show_position", S.showPos); B("show_stats", S.showStats); B("frame_pacing", S.pacing); B("dump_textures", S.dumpTextures);
    B("cheat_infinite_health", S.infHealth); B("cheat_infinite_lives", S.infLives); B("cheat_moon_jump", S.moonJump);
    for (const Code& c : g_codes) if (c.enabled) std::fprintf(f, "code=%s\n", c.name.c_str());
    std::fclose(f);
}

void load_settings() {
    FILE* f = std::fopen(settings_path().c_str(), "rb");
    if (!f) return;
    char line[512];
    std::map<std::string, bool*> bools = {
        {"fullscreen", &S.fullscreen}, {"vsync", &S.vsync}, {"widescreen", &S.widescreen}, {"stretch", &S.stretch},
        {"show_fps", &S.showFps}, {"texture_pack", &S.texturePack}, {"software_renderer", &S.software}, {"mute", &S.mute},
        {"mute_in_background", &S.muteInBackground}, {"force_audio", &S.forceAudio}, {"invert_pointer_y", &S.invertPointerY},
        {"pause_in_background", &S.pauseInBackground}, {"messages", &S.messages}, {"show_position", &S.showPos},
        {"show_stats", &S.showStats}, {"frame_pacing", &S.pacing}, {"dump_textures", &S.dumpTextures},
        {"cheat_infinite_health", &S.infHealth}, {"cheat_infinite_lives", &S.infLives}, {"cheat_moon_jump", &S.moonJump}};
    std::map<std::string, std::pair<int*, std::pair<int, int>>> ints = {
        {"scale", {&S.scale, {0, 8}}}, {"volume", {&S.volume, {0, 100}}}, {"pointer_speed", {&S.pointerSpeed, {25, 300}}},
        {"deadzone", {&S.deadzone, {0, 50}}}, {"game_speed", {&S.gameSpeed, {25, 300}}}};
    while (std::fgets(line, sizeof line, f)) {
        std::string s = line;
        while (!s.empty() && (s.back() == '\n' || s.back() == '\r')) s.pop_back();
        if (s.empty() || s[0] == '#') continue;
        size_t eq = s.find('='); if (eq == std::string::npos) continue;
        std::string k = s.substr(0, eq), v = s.substr(eq + 1);
        if (k == "code") { g_enabledNames.push_back(v); continue; }
        if (bools.count(k)) *bools[k] = std::atoi(v.c_str()) != 0;
        else if (ints.count(k)) *ints[k].first = std::clamp(std::atoi(v.c_str()), ints[k].second.first, ints[k].second.second);
    }
    std::fclose(f);
}

std::vector<std::string> g_envSet;   // switches we set (cleared again before a restart)
void set_env_default(const char* k, const char* v) {
    if (std::getenv(k)) return;
    g_envSet.push_back(k);
#ifdef _WIN32
    _putenv_s(k, v);
#else
    setenv(k, v, 0);
#endif
}

// ------------------------------------------------------------------ canvas
struct Col { uint8_t r, g, b, a; };
constexpr Col rgba(int r, int g, int b, int a = 255) { return Col{(uint8_t)r, (uint8_t)g, (uint8_t)b, (uint8_t)a}; }
const Col kWhite = rgba(255, 255, 255), kGold = rgba(255, 200, 70), kInk = rgba(22, 20, 48), kMuted = rgba(178, 186, 220),
          kPanel = rgba(14, 18, 50, 215), kOrange = rgba(255, 150, 60), kGreen = rgba(110, 230, 140), kRed = rgba(255, 100, 100);

struct Canvas {
    int w = 0, h = 0; float u = 1;   // u = one layout unit (1/1080 of the height)
    std::vector<uint32_t> px;        // RGBA bytes in memory order, premultiplied
    float fade = 1;                  // overall opacity while the menu fades in
} C;

inline void over(uint32_t* d, Col c, float cov) {
    int a = (int)(c.a * cov * C.fade + 0.5f);
    if (a <= 0) return;
    uint32_t v = *d; int ia = 255 - a;
    int r = (c.r * a + 127) / 255 + (int)((v & 255) * ia + 127) / 255;
    int g = (c.g * a + 127) / 255 + (int)(((v >> 8) & 255) * ia + 127) / 255;
    int b = (c.b * a + 127) / 255 + (int)(((v >> 16) & 255) * ia + 127) / 255;
    int al = a + (int)((v >> 24) * ia + 127) / 255;
    *d = (uint32_t)std::min(r, 255) | (uint32_t)std::min(g, 255) << 8 | (uint32_t)std::min(b, 255) << 16 | (uint32_t)std::min(al, 255) << 24;
}

void fill(float x, float y, float w, float h, Col c) {
    int x0 = std::max(0, (int)std::lround(x)), y0 = std::max(0, (int)std::lround(y));
    int x1 = std::min(C.w, (int)std::lround(x + w)), y1 = std::min(C.h, (int)std::lround(y + h));
    for (int j = y0; j < y1; j++) for (int i = x0; i < x1; i++) over(&C.px[(size_t)j * C.w + i], c, 1);
}

void vgrad(float x, float y, float w, float h, Col top, Col bot) {
    int y0 = std::max(0, (int)y), y1 = std::min(C.h, (int)(y + h));
    for (int j = y0; j < y1; j++) {
        float t = h > 1 ? (j - y) / h : 0;
        Col c = rgba((int)(top.r + (bot.r - top.r) * t), (int)(top.g + (bot.g - top.g) * t), (int)(top.b + (bot.b - top.b) * t), (int)(top.a + (bot.a - top.a) * t));
        fill(x, (float)j, w, 1, c);
    }
}

void hgrad_round(float x, float y, float w, float h, float r, Col left, Col right);

void round_rect(float x, float y, float w, float h, float r, Col c) { hgrad_round(x, y, w, h, r, c, c); }

void hgrad_round(float x, float y, float w, float h, float r, Col left, Col right) {
    r = std::min(r, std::min(w, h) / 2);
    int x0 = std::max(0, (int)std::floor(x)), y0 = std::max(0, (int)std::floor(y));
    int x1 = std::min(C.w, (int)std::ceil(x + w)), y1 = std::min(C.h, (int)std::ceil(y + h));
    float cx0 = x + r, cx1 = x + w - r, cy0 = y + r, cy1 = y + h - r;
    for (int j = y0; j < y1; j++) {
        float py = j + 0.5f;
        float dy = py < cy0 ? cy0 - py : py > cy1 ? py - cy1 : 0;
        float ey = std::min(1.f, std::max(0.f, std::min(py - y, y + h - py) + 0.5f));
        for (int i = x0; i < x1; i++) {
            float pxx = i + 0.5f;
            float dx = pxx < cx0 ? cx0 - pxx : pxx > cx1 ? pxx - cx1 : 0;
            float cov;
            if (dx > 0 && dy > 0) cov = std::min(1.f, std::max(0.f, r - std::sqrt(dx * dx + dy * dy) + 0.5f));
            else cov = std::min(ey, std::min(1.f, std::max(0.f, std::min(pxx - x, x + w - pxx) + 0.5f)));
            if (cov <= 0) continue;
            Col c = left;
            if (left.r != right.r || left.g != right.g || left.b != right.b || left.a != right.a) {
                float t = std::min(1.f, std::max(0.f, (pxx - x) / w));
                c = rgba((int)(left.r + (right.r - left.r) * t), (int)(left.g + (right.g - left.g) * t), (int)(left.b + (right.b - left.b) * t), (int)(left.a + (right.a - left.a) * t));
            }
            over(&C.px[(size_t)j * C.w + i], c, cov);
        }
    }
}

void circle(float cx, float cy, float r, Col c) { round_rect(cx - r, cy - r, 2 * r, 2 * r, r, c); }

// ------------------------------------------------------------------ text
enum { W_REG = 400, W_SEMI = 600, W_BOLD = 700 };
#ifdef _WIN32
struct Text {
    HDC dc = nullptr; HBITMAP bmp = nullptr; uint32_t* bits = nullptr; int bw = 0, bh = 0;
    std::map<int, HFONT> fonts;
    HFONT font(int px, int weight) {
        int key = px * 4 + (weight >= W_BOLD ? 2 : weight >= W_SEMI ? 1 : 0);
        auto it = fonts.find(key); if (it != fonts.end()) return it->second;
        HFONT f = CreateFontW(-px, 0, 0, 0, weight, 0, 0, 0, DEFAULT_CHARSET, OUT_TT_PRECIS, CLIP_DEFAULT_PRECIS,
                              ANTIALIASED_QUALITY, DEFAULT_PITCH, L"Segoe UI");
        fonts[key] = f; return f;
    }
    void ensure(int w, int h) {
        if (!dc) dc = CreateCompatibleDC(nullptr);
        if (w <= bw && h <= bh) return;
        if (bmp) DeleteObject(bmp);
        bw = std::max(w, bw); bh = std::max(h, bh);
        BITMAPINFO bi{}; bi.bmiHeader.biSize = sizeof bi.bmiHeader; bi.bmiHeader.biWidth = bw; bi.bmiHeader.biHeight = -bh;
        bi.bmiHeader.biPlanes = 1; bi.bmiHeader.biBitCount = 32; bi.bmiHeader.biCompression = BI_RGB;
        bmp = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, (void**)&bits, nullptr, 0);
        SelectObject(dc, bmp);
    }
    static std::wstring wide(const std::string& s) {
        int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), nullptr, 0);
        std::wstring w(n, L'\0'); MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), &w[0], n); return w;
    }
    float measure(const std::string& s, float px, int weight) {
        if (s.empty()) return 0;
        ensure(16, 16);
        SelectObject(dc, font((int)std::lround(px), weight));
        std::wstring w = wide(s); SIZE sz{};
        GetTextExtentPoint32W(dc, w.c_str(), (int)w.size(), &sz);
        return (float)sz.cx;
    }
    void draw(float x, float y, const std::string& s, float px, int weight, Col c) {   // y = top of the line
        if (s.empty()) return;
        int ipx = (int)std::lround(px);
        std::wstring w = wide(s);
        ensure(16, 16);
        SelectObject(dc, font(ipx, weight));
        SIZE sz{}; GetTextExtentPoint32W(dc, w.c_str(), (int)w.size(), &sz);
        int tw = sz.cx + 4, th = sz.cy + 4;
        ensure(tw, th);
        SelectObject(dc, font(ipx, weight));
        for (int j = 0; j < th; j++) std::memset(bits + (size_t)j * bw, 0, tw * 4);
        SetBkMode(dc, TRANSPARENT); SetTextColor(dc, RGB(255, 255, 255));
        TextOutW(dc, 2, 2, w.c_str(), (int)w.size());
        GdiFlush();
        int ox = (int)std::lround(x) - 2, oy = (int)std::lround(y) - 2;
        for (int j = 0; j < th; j++) {
            int yy = oy + j; if (yy < 0 || yy >= C.h) continue;
            for (int i = 0; i < tw; i++) {
                int xx = ox + i; if (xx < 0 || xx >= C.w) continue;
                uint32_t v = bits[(size_t)j * bw + i];
                int cov = std::max({(int)(v & 255), (int)((v >> 8) & 255), (int)((v >> 16) & 255)});
                if (cov) over(&C.px[(size_t)yy * C.w + xx], c, cov / 255.f);
            }
        }
    }
} T;
#else
struct Text {
    float measure(const std::string& s, float px, int) { return s.size() * px * 0.55f; }
    void draw(float, float, const std::string&, float, int, Col) {}
} T;
#endif

enum Align { LEFT, RIGHT, CENTER };
float text(float x, float y, const std::string& s, float px, int weight, Col c, Align al = LEFT) {
    float w = T.measure(s, px * C.u, weight);
    float dx = al == RIGHT ? -w : al == CENTER ? -w / 2 : 0;
    T.draw(x + dx, y, s, px * C.u, weight, c);
    return w;
}
float tw(const std::string& s, float px, int weight) { return T.measure(s, px * C.u, weight); }

std::vector<std::string> wrap(const std::string& s, float px, int weight, float maxw) {
    std::vector<std::string> out;
    size_t p = 0;
    while (p <= s.size()) {
        size_t nl = s.find('\n', p); if (nl == std::string::npos) nl = s.size();
        std::string para = s.substr(p, nl - p), cur;
        size_t q = 0;
        if (para.empty()) out.push_back("");
        while (q < para.size()) {
            size_t sp = para.find(' ', q); if (sp == std::string::npos) sp = para.size();
            std::string word = para.substr(q, sp - q);
            std::string trial = cur.empty() ? word : cur + " " + word;
            if (!cur.empty() && tw(trial, px, weight) > maxw) { out.push_back(cur); cur = word; }
            else cur = trial;
            q = sp + 1;
        }
        if (!cur.empty()) out.push_back(cur);
        p = nl + 1;
    }
    return out;
}

// a controller button drawn as a small badge ("A", "B", "LB" ...)
float badge(float x, float y, const std::string& label, float h) {
    float px = h * 0.55f;
    float w = std::max(h, tw(label, px, W_BOLD) / C.u + h * 0.6f);
    round_rect(x, y, w * C.u, h * C.u, h * C.u / 2, rgba(255, 255, 255, 230));
    text(x + w * C.u / 2, y + (h - px * 1.33f) * C.u / 2, label, px, W_BOLD, kInk, CENTER);
    return w * C.u;
}

// ------------------------------------------------------------------ messages / HUD state
struct Toast { std::string text; Clock::time_point t; };
std::vector<Toast> g_toasts;
float g_fps = 0; uint64_t g_lastGameFrames = 0; Clock::time_point g_fpsT;
float g_pos[3] = {0, 0, 0}; bool g_havePos = false;
float g_savedPos[3]; bool g_haveSaved = false;
enum Pending { P_NONE, P_SAVE, P_LOAD, P_LIFT, P_BITS, P_LIVES };
std::vector<Pending> g_pending;
bool g_screenshot = false, g_quit = false, g_restart = false, g_restartNeeded = false;

// ------------------------------------------------------------------ the menu model
enum Kind { K_TOGGLE, K_CHOICE, K_SLIDER, K_ACTION, K_LINK, K_HEADER, K_INFO };
struct Item {
    Kind kind; std::string label, help;
    bool* b = nullptr; int* v = nullptr;
    std::vector<std::pair<int, std::string>> choices;
    int lo = 0, hi = 100, step = 5; std::string unit;
    std::function<void()> act;
    bool restart = false, warn = false, disabled = false;
    std::string info;
};
Item toggle(const std::string& l, bool* b, const std::string& h, bool restart = false) { Item i{K_TOGGLE, l, h}; i.b = b; i.restart = restart; return i; }
Item slider(const std::string& l, int* v, int lo, int hi, int step, const std::string& unit, const std::string& h) { Item i{K_SLIDER, l, h}; i.v = v; i.lo = lo; i.hi = hi; i.step = step; i.unit = unit; return i; }
Item choice(const std::string& l, int* v, std::vector<std::pair<int, std::string>> c, const std::string& h, bool restart = false) { Item i{K_CHOICE, l, h}; i.v = v; i.choices = std::move(c); i.restart = restart; return i; }
Item action(const std::string& l, std::function<void()> a, const std::string& h, bool warn = false) { Item i{K_ACTION, l, h}; i.act = std::move(a); i.warn = warn; return i; }
Item header(const std::string& l) { return Item{K_HEADER, l, ""}; }
Item info(const std::string& l, const std::string& v, const std::string& h = "") { Item i{K_INFO, l, h}; i.info = v; return i; }

const char* kTabs[] = {"Game", "Display", "Sound", "Controls", "Cheats", "Help", "Debug"};
const int kTabCount = 7;
bool g_open = false;
int g_tab = 0, g_sel[kTabCount] = {0}, g_scroll[kTabCount] = {0};
int g_topic = -1, g_topicScroll = 0;
Clock::time_point g_openT;
struct Confirm { bool on = false; std::string title, body; std::function<void()> yes; } g_confirm;

struct HelpTopic { const char* title; const char* body; };
const HelpTopic kHelp[] = {
    {"Controls",
     "Controller (ROG Xbox Ally X or any Xbox-style pad)\n"
     "Left stick: move\n"
     "A: jump\n"
     "B or Right trigger: spin (the Wii Remote shake)\n"
     "X or Left bumper: the Wii Remote's B button (shoot Star Bits, Yoshi's tongue, grab)\n"
     "Left trigger: crouch (Z)\n"
     "Right bumper: C (camera, recenter)\n"
     "Right stick: move the Star Pointer. It stays where you leave it.\n"
     "Y: 1    Right stick press: 2\n"
     "Menu button: + (the game's own pause menu)    View button: -\n"
     "D-pad: D-pad\n"
     "Touch screen or mouse: point; tap or click = A\n"
     "Both sticks pressed in together (L3 + R3): this PC menu\n\n"
     "Keyboard\n"
     "Arrows: move    Space: jump    Shift: spin    X: B button    Z: crouch    C: camera\n"
     "Enter: +    Backspace: -    1 / 2: buttons 1 and 2    I J K L: D-pad    Mouse: pointer\n"
     "F1 or Esc: this PC menu    F11: full screen"},
    {"Basic moves",
     "Spin: press spin to whirl. It hits enemies, breaks some crates and gives a little extra height at the top of a jump.\n\n"
     "Long jump: run, crouch and press jump straight away.\n\n"
     "Backflip: crouch while standing still, then jump.\n\n"
     "Side somersault: run one way, quickly push the stick the other way and jump.\n\n"
     "Triple jump: jump three times in a row while running, pressing jump just as you land.\n\n"
     "Ground pound: crouch in the air. It flattens enemies and presses switches and stakes.\n\n"
     "Wall jump: jump towards a wall, then press jump again as you touch it."},
    {"Star Pointer and Star Bits",
     "Move the pointer with the right stick (or the mouse / touch screen). Point at Star Bits to collect them.\n\n"
     "Press X (or the left bumper) to shoot a Star Bit at whatever you point at: it stuns many enemies and feeds the hungry star creatures.\n\n"
     "Some blue objects can be grabbed with the pointer: point at them and hold X to be pulled along."},
    {"Riding Yoshi",
     "Walk into Yoshi's egg to free him, then touch him to climb on.\n\n"
     "Point at something and press X (or the left bumper) to shoot out Yoshi's tongue: he eats enemies and fruit, and can spit some things back out.\n\n"
     "Flowers with a blue glow can be grabbed: point, hold X, and Yoshi swings from them. Let go to fly off.\n\n"
     "Big fruit on stems: point at the fruit, hold X so the tongue grabs it, then pull the left stick away to tug it free.\n\n"
     "Hold jump for Yoshi's flutter jump. Crouch (left trigger) to jump off Yoshi. If Mario is hit, Yoshi runs off: catch him again before he hides in his egg."},
    {"Launch Stars and flying",
     "Stand in a Launch Star and spin to be launched to the next planet.\n\n"
     "Small pull stars: point at them and hold X to be pulled from one to the next.\n\n"
     "Sling Stars work like small Launch Stars: spin inside them."},
    {"Health, lives and checkpoints",
     "Mario has three health segments (six with a Life Mushroom). Coins refill one segment each.\n\n"
     "Losing all health, falling into a pit or running out of air costs a life. 50 coins or a 1-Up Mushroom give a life.\n\n"
     "Touching a checkpoint flag means you restart there after losing a life."},
    {"I am stuck - what can I do?",
     "1. Open the game's own pause menu with the Menu button (+). It can take you out of the galaxy.\n\n"
     "2. Camera: press the right bumper (C) to put the camera behind Mario. The D-pad may switch views in some places.\n\n"
     "3. In this PC menu, Game tab:\n"
     "   - 'Lift Mario up' moves Mario a little up, out of the floor or a wall he is caught in.\n"
     "   - 'Save Mario's position' before a hard jump, then 'Return to saved position' if you fall.\n\n"
     "4. Cheats tab: Moon jump (hold jump to float up), Infinite health and Infinite lives make hard parts easier.\n\n"
     "5. Can't reach something you have to point at? Move the pointer with the right stick until a small sparkle shows on it, then press X.\n\n"
     "6. If the game itself is not responding (the picture is frozen and sound stops), close it and start it again: your game is saved on the PC the same way it is on a Wii (the game's own save points)."},
    {"About this PC version",
     "This is a recompilation: the game's own program, translated to run natively on a PC, with PC graphics, sound and controls.\n\n"
     "You need your own copy of the game: this program contains none of it.\n\n"
     "Known differences in this build:\n"
     "- Drawing at about 4K is slower than 60 frames per second on handheld graphics chips; lower 'Resolution' in the Display tab if it stutters.\n"
     "- The save file's date shows 01/01/2000.\n"
     "- Some galaxies have not been played through yet, so you may still meet bugs."},
};
const int kHelpCount = (int)(sizeof kHelp / sizeof kHelp[0]);

void mark_restart() { g_restartNeeded = true; menu_message("Restart to apply this change (Game tab)"); }

void changed(const Item& it) {
    if (it.b == &S.forceAudio) {   // takes effect at once
#ifdef _WIN32
        _putenv_s("G2_FORCE_AUDIO", S.forceAudio ? "1" : "0");
#else
        setenv("G2_FORCE_AUDIO", S.forceAudio ? "1" : "0", 1);
#endif
    }
    save_settings();
    window_apply_settings();
    if (it.restart) mark_restart();
}

std::vector<Item> build_tab(int tab) {
    std::vector<Item> v;
    switch (tab) {
    case 0: {
        v.push_back(action("Resume", [] { menu_set_open(false); }, "Close this menu and carry on playing."));
        if (g_restartNeeded)
            v.push_back(action("Restart now to apply changes", [] {
                g_confirm = {true, "Restart the game?", "The game closes and opens again with your new settings. Progress since your last save is lost.", [] { g_restart = true; }};
            }, "Some settings you changed only take effect when the game starts.", true));
        v.push_back(header("Getting unstuck"));
        v.push_back(action("Lift Mario up", [] { g_pending.push_back(P_LIFT); menu_set_open(false); },
                           "Moves Mario a short way up (away from the planet he stands on). Use it if he is caught in a wall or the floor."));
        v.push_back(action("Save Mario's position", [] { g_pending.push_back(P_SAVE); menu_set_open(false); },
                           "Remembers where Mario is now. Only while playing a galaxy."));
        Item load = action("Return to saved position", [] { g_pending.push_back(P_LOAD); menu_set_open(false); },
                           "Moves Mario back to the position you saved. Only use it in the same galaxy you saved it in.");
        load.disabled = !g_haveSaved; v.push_back(load);
        v.push_back(header("Game"));
        v.push_back(choice("Game speed", &S.gameSpeed, {{50, "50%"}, {75, "75%"}, {100, "100% (normal)"}, {150, "150%"}, {200, "200%"}},
                           "Runs the whole game slower or faster. Faster speeds need a fast PC."));
        v.push_back(action("Take a screenshot", [] { g_screenshot = true; menu_set_open(false); },
                           "Saves the game picture (without this menu) to the 'screenshots' folder next to galaxy2.exe."));
        v.push_back(action("Copy save from Dolphin", [] {
            g_confirm = {true, "Copy the save from Dolphin?", "Your current save is backed up first, then replaced by Galaxy 2's save from Dolphin. The game restarts to load it.", [] {
                bool ok = false; std::string msg = nand_import_dolphin_save(ok);
                std::fprintf(stderr, "[menu] %s\n", msg.c_str());
                if (ok) g_restart = true;
                else g_confirm = {true, "Save not copied", msg, [] {}};
            }};
        }, "Uses a save from Dolphin, for example one downloaded and added with Dolphin's Tools > Import Wii Save. Your current save is backed up first.", true));
        v.push_back(action("Restart the game", [] {
            g_confirm = {true, "Restart the game?", "The game closes and opens again. Progress since your last save is lost.", [] { g_restart = true; }};
        }, "Closes the game and starts it again.", true));
        v.push_back(action("Quit to desktop", [] {
            g_confirm = {true, "Quit the game?", "Progress since your last save is lost.", [] { g_quit = true; }};
        }, "Closes the game.", true));
        break;
    }
    case 1:
        v.push_back(header("Screen"));
        v.push_back(toggle("Full screen", &S.fullscreen, "Fill the whole screen (F11 also switches)."));
        v.push_back(toggle("Stretch to fill the window", &S.stretch, "Off keeps the picture's shape with black bars; on stretches it to the window."));
        v.push_back(toggle("Widescreen (16:9)", &S.widescreen, "Off shows the original 4:3 picture.", true));
        v.push_back(toggle("Wait for the screen (V-Sync)", &S.vsync, "Removes tearing; can add a little delay."));
        v.push_back(header("Quality"));
        v.push_back(choice("Resolution", &S.scale, {{0, "Automatic"}, {1, "Original (1x)"}, {2, "2x (720p)"}, {3, "3x (1080p)"}, {4, "4x (1440p)"}, {5, "5x (about 4K)"}, {6, "6x"}, {8, "8x"}},
                           "How sharply the game is drawn. Automatic picks from your screen. Higher needs a stronger graphics chip.", true));
        v.push_back(toggle("Texture pack", &S.texturePack, "Use replacement textures from the 'textures' folder next to galaxy2.exe, if you have installed a pack.", true));
        v.push_back(header("On-screen"));
        v.push_back(toggle("Frame-rate counter", &S.showFps, "Shows how many pictures per second the game draws, in the top left corner."));
        v.push_back(toggle("Pop-up messages", &S.messages, "Short messages at the bottom of the screen, e.g. 'Position saved'."));
        break;
    case 2:
        v.push_back(slider("Volume", &S.volume, 0, 100, 5, "%", "Loudness of music and sound effects."));
        v.push_back(toggle("Mute", &S.mute, "Silence all sound."));
        v.push_back(toggle("Mute when in the background", &S.muteInBackground, "Silence the game while another window is in front."));
        {   Item f = toggle("Always play sound (override)", &S.forceAudio, "Sound always on at full volume: ignores Mute, the volume slider and G2_MUTE. Same as starting with galaxy2.exe --audio.");
            f.act = nullptr; v.push_back(f); }
        break;
    case 3:
        v.push_back(slider("Pointer speed (right stick)", &S.pointerSpeed, 25, 300, 25, "%", "How fast the right stick moves the Star Pointer."));
        v.push_back(toggle("Invert pointer up/down", &S.invertPointerY, "Pushing the right stick up moves the pointer down."));
        v.push_back(slider("Stick dead zone", &S.deadzone, 0, 50, 2, "%", "How far a stick must move before it counts. Raise it if Mario creeps on his own."));
        v.push_back(toggle("Pause when in the background", &S.pauseInBackground, "Opens this menu (and pauses) when you switch to another window."));
        v.push_back(info("Open this menu", "L3 + R3 / F1 / Esc", "Press both sticks in together on a controller, or F1 or Esc on a keyboard."));
        v.push_back(info("Button layout", "Help tab", "The full list of controls is in Help > Controls."));
        break;
    case 4: {
        v.push_back(header("Built-in cheats"));
        v.push_back(toggle("Infinite health", &S.infHealth, "Mario's health is topped up whenever he is hurt. Falling into a pit still costs a life."));
        v.push_back(toggle("Infinite lives", &S.infLives, "Keeps Mario's lives at 99."));
        v.push_back(toggle("Moon jump", &S.moonJump, "Hold jump (A) in the air to float upwards."));
        v.push_back(action("Give 100 Star Bits", [] { g_pending.push_back(P_BITS); }, "Adds 100 Star Bits. Only while playing a galaxy."));
        v.push_back(action("Give 10 lives", [] { g_pending.push_back(P_LIVES); }, "Adds 10 extra lives (up to 99). Only while playing a galaxy."));
        v.push_back(header("Cheat codes file"));
        if (g_codes.empty())
            v.push_back(info("No codes loaded", "", "Put Gecko codes for SB4E01 in cheats\\SB4E01.txt next to galaxy2.exe ($Name lines followed by code lines), then choose 'Reload codes'."));
        for (Code& c : g_codes) {
            Item it = toggle(c.name, &c.enabled, c.usable ? (c.note.empty() ? std::string("A cheat code from your codes file.") : c.note)
                                                          : "Cannot work here: this code " + c.why + ".");
            it.disabled = !c.usable;
            v.push_back(it);
        }
        v.push_back(action("Reload codes", [] { load_codes(); menu_message(std::to_string(g_codes.size()) + " codes loaded"); },
                           g_codesFile.empty() ? std::string("Reads cheats\\SB4E01.txt next to galaxy2.exe again.") : "Reads " + g_codesFile + " again."));
        break;
    }
    case 5:
        for (int i = 0; i < kHelpCount; i++) {
            Item it{K_LINK, kHelp[i].title, "Read about this."};
            it.act = [i] { g_topic = i; g_topicScroll = 0; };
            v.push_back(it);
        }
        break;
    case 6: {
        v.push_back(header("On-screen information"));
        v.push_back(toggle("Show Mario's position", &S.showPos, "Mario's position in the galaxy, top left. Useful for reporting bugs."));
        v.push_back(toggle("Show performance details", &S.showStats, "Frame rate and game speed in more detail."));
        v.push_back(header("Engine"));
        v.push_back(toggle("Frame pacing", &S.pacing, "Lets the game's loading work run between frames, like on a Wii. Leave it on unless testing."));
        v.push_back(toggle("CPU renderer (slow)", &S.software, "Draw with the processor instead of the graphics chip. Only for comparing pictures.", true));
        v.push_back(toggle("Save the game's textures", &S.dumpTextures, "Writes every texture the game uses to textures_dump\\SB4E01, for making texture packs.", true));
        v.push_back(header("About"));
        v.push_back(info("Renderer", gpu_describe()));
        v.push_back(info("Built", __DATE__));
        v.push_back(info("Settings file", "galaxy2_settings.ini", "Next to galaxy2.exe. Delete it to go back to the default settings."));
        break;
    }
    }
    return v;
}

bool selectable(const Item& it) { return it.kind != K_HEADER && !(it.kind == K_INFO && it.help.empty()); }

void fix_sel(const std::vector<Item>& v, int dir) {
    int& s = g_sel[g_tab];
    if (v.empty()) { s = 0; return; }
    s = std::clamp(s, 0, (int)v.size() - 1);
    for (int n = 0; n < (int)v.size() && !selectable(v[s]); n++) s = (s + (dir < 0 ? -1 + (int)v.size() : 1)) % (int)v.size();
}

void adjust(Item& it, int dir) {
    if (it.disabled) return;
    if (it.kind == K_TOGGLE) { bool nv = dir == 0 ? !*it.b : dir > 0; if (nv != *it.b) { *it.b = nv; changed(it); } }
    else if (it.kind == K_SLIDER) { int nv = std::clamp(*it.v + dir * it.step, it.lo, it.hi); if (nv != *it.v) { *it.v = nv; changed(it); } }
    else if (it.kind == K_CHOICE) {
        int n = (int)it.choices.size(), k = 0;
        for (int i = 0; i < n; i++) if (it.choices[i].first == *it.v) k = i;
        k = dir == 0 ? (k + 1) % n : std::clamp(k + dir, 0, n - 1);
        if (it.choices[k].first != *it.v) { *it.v = it.choices[k].first; changed(it); }
    }
}

// ------------------------------------------------------------------ drawing the menu
void draw_background(float t) {
    vgrad(0, 0, (float)C.w, (float)C.h, rgba(8, 10, 34, 205), rgba(2, 3, 14, 238));
    // a scattering of small twinkling points (our own decoration)
    uint32_t seed = 12345;
    for (int i = 0; i < 90; i++) {
        seed = seed * 1103515245u + 12345u; float x = (seed >> 8) % 10000 / 10000.f * C.w;
        seed = seed * 1103515245u + 12345u; float y = (seed >> 8) % 10000 / 10000.f * C.h;
        seed = seed * 1103515245u + 12345u; float ph = (seed >> 8) % 1000 / 1000.f * 6.283f;
        float a = 0.35f + 0.35f * std::sin(t * 1.7f + ph);
        circle(x, y, (1.2f + (i % 3) * 0.7f) * C.u, rgba(255, 240, 200, (int)(255 * a)));
    }
}

void draw_switch(float x, float y, bool on, bool disabled) {   // x = right edge
    float w = 64 * C.u, h = 32 * C.u;
    round_rect(x - w, y, w, h, h / 2, disabled ? rgba(90, 95, 120, 160) : on ? kGold : rgba(90, 98, 140, 220));
    circle(on ? x - h / 2 : x - w + h / 2, y + h / 2, h / 2 - 4 * C.u, on ? kInk : rgba(230, 232, 245));
}

void draw_item(const Item& it, float x, float y, float w, float h, bool sel) {
    float u = C.u;
    if (it.kind == K_HEADER) {
        text(x + 24 * u, y + h - 34 * u, it.label, 21, W_BOLD, kGold);
        fill(x + 24 * u, y + h - 6 * u, w - 48 * u, std::max(1.f, 1.5f * u), rgba(255, 200, 70, 70));
        return;
    }
    if (sel) {
        hgrad_round(x + 8 * u, y + 2 * u, w - 16 * u, h - 4 * u, 14 * u, rgba(255, 190, 60, 120), rgba(255, 140, 60, 30));
        round_rect(x + 8 * u, y + 10 * u, 6 * u, h - 20 * u, 3 * u, kGold);
    }
    Col lc = it.disabled ? rgba(130, 136, 165) : sel ? kWhite : rgba(220, 224, 240);
    float ty = y + (h - 38 * u) / 2;
    float lw = text(x + 32 * u, ty, it.label, 28, sel ? W_SEMI : W_REG, lc);
    if (it.restart) {
        float bx = x + 32 * u + lw + 12 * u;
        round_rect(bx, y + h / 2 - 12 * u, tw("RESTART", 15, W_BOLD) + 16 * u, 24 * u, 6 * u, rgba(255, 150, 60, 60));
        text(bx + 8 * u, y + h / 2 - 11 * u, "RESTART", 15, W_BOLD, kOrange);
    }
    float rx = x + w - 30 * u;
    switch (it.kind) {
    case K_TOGGLE: draw_switch(rx, y + h / 2 - 16 * u, *it.b, it.disabled); break;
    case K_SLIDER: {
        float bw = 240 * u, bx = rx - bw;
        std::string val = std::to_string(*it.v) + it.unit;
        text(bx - 18 * u, ty, val, 26, W_SEMI, sel ? kWhite : kMuted, RIGHT);
        round_rect(bx, y + h / 2 - 4 * u, bw, 8 * u, 4 * u, rgba(90, 98, 140, 220));
        float f = (float)(*it.v - it.lo) / (it.hi - it.lo);
        round_rect(bx, y + h / 2 - 4 * u, bw * f, 8 * u, 4 * u, kGold);
        circle(bx + bw * f, y + h / 2, 11 * u, kWhite);
        break;
    }
    case K_CHOICE: {
        std::string val; for (auto& c : it.choices) if (c.first == *it.v) val = c.second;
        float vw = text(rx - 28 * u, ty, val, 26, W_SEMI, sel ? kWhite : kMuted, RIGHT);
        if (sel) { text(rx - 28 * u - vw - 30 * u, ty, "<", 26, W_BOLD, kGold); text(rx - 14 * u, ty, ">", 26, W_BOLD, kGold); }
        break;
    }
    case K_ACTION: case K_LINK:
        text(rx, ty, ">", 28, W_BOLD, it.disabled ? rgba(110, 115, 140) : it.warn ? kOrange : sel ? kGold : kMuted, RIGHT);
        break;
    case K_INFO: text(rx, ty, it.info, 24, W_REG, kMuted, RIGHT); break;
    default: break;
    }
}

void draw_footer(float y, const std::vector<std::pair<std::string, std::string>>& hints) {
    float x = 110 * C.u;
    for (auto& h : hints) {
        x += badge(x, y, h.first, 34) + 10 * C.u;
        x += text(x, y + 1 * C.u, h.second, 24, W_REG, kMuted) + 34 * C.u;
    }
}

void draw_menu() {
    float u = C.u, W = (float)C.w, H = (float)C.h;
    float t = std::chrono::duration<float>(Clock::now() - g_openT).count();
    C.fade = std::min(1.f, t / 0.15f);
    draw_background(t);
    float mx = std::max(40 * u, std::min(110 * u, W * 0.06f));
    // header
    text(mx, 46 * u, "PAUSED", 54, W_BOLD, kWhite);
    text(W - mx, 64 * u, "Super Mario Galaxy 2  -  PC version", 24, W_REG, kMuted, RIGHT);
    // tabs
    float tx = mx, ty = 132 * u, th = 50 * u;
    tx += badge(tx, ty + 8 * u, "LB", 34) + 14 * u;
    for (int i = 0; i < kTabCount; i++) {
        float w = tw(kTabs[i], 25, W_SEMI) + 40 * u;
        if (i == g_tab) round_rect(tx, ty, w, th, th / 2, kGold);
        else round_rect(tx, ty, w, th, th / 2, rgba(255, 255, 255, 22));
        text(tx + w / 2, ty + 9 * u, kTabs[i], 25, W_SEMI, i == g_tab ? kInk : rgba(220, 224, 240), CENTER);
        tx += w + 10 * u;
    }
    badge(tx + 4 * u, ty + 8 * u, "RB", 34);
    // content panel and description panel
    float py = 214 * u, ph = H - py - 104 * u;
    float pw = std::min(1060 * u, W - 2 * mx);
    bool side = W - (mx + pw) - mx >= 460 * u;
    float descH = side ? 0 : 150 * u;
    round_rect(mx, py, pw, ph - descH, 20 * u, kPanel);
    std::vector<Item> items = build_tab(g_tab);
    fix_sel(items, 1);
    std::string helpTitle, helpText; bool helpRestart = false;
    if (g_tab == 5 && g_topic >= 0) {   // reading a help page
        const HelpTopic& ht = kHelp[g_topic];
        text(mx + 36 * u, py + 26 * u, ht.title, 36, W_BOLD, kWhite);
        auto lines = wrap(ht.body, 25, W_REG, pw - 72 * u);
        float ly = py + 90 * u, lh = 36 * u, bottom = py + ph - descH - 24 * u;
        int maxScroll = std::max(0, (int)lines.size() - (int)((bottom - ly) / lh));
        g_topicScroll = std::clamp(g_topicScroll, 0, maxScroll);
        for (int i = g_topicScroll; i < (int)lines.size() && ly + lh <= bottom; i++, ly += lh)
            text(mx + 36 * u, ly, lines[i], 25, W_REG, rgba(225, 228, 242));
        if (maxScroll > 0) {   // scroll bar
            float sh = ph - descH - 120 * u;
            round_rect(mx + pw - 16 * u, py + 90 * u, 6 * u, sh, 3 * u, rgba(255, 255, 255, 30));
            float k = sh * (bottom - py - 90 * u) / (lines.size() * lh);
            round_rect(mx + pw - 16 * u, py + 90 * u + (sh - k) * g_topicScroll / maxScroll, 6 * u, k, 3 * u, kGold);
        }
        helpTitle = ht.title; helpText = "Up / down to scroll. B to go back to the topics.";
    } else {
        float rowH = 62 * u, hdrH = 52 * u, ly = py + 14 * u, bottom = py + ph - descH - 14 * u;
        // keep the selected row in view
        int& sc = g_scroll[g_tab];
        if (g_sel[g_tab] < sc) sc = g_sel[g_tab];
        for (;;) {
            float y = ly; int last = sc;
            for (int i = sc; i < (int)items.size(); i++) { float h = items[i].kind == K_HEADER ? hdrH : rowH; if (y + h > bottom) break; y += h; last = i; }
            if (g_sel[g_tab] <= last || sc >= g_sel[g_tab]) break;
            sc++;
        }
        float y = ly;
        if (sc > 0) text(mx + pw / 2, py - 4 * u, "...", 22, W_BOLD, kMuted, CENTER);
        for (int i = sc; i < (int)items.size(); i++) {
            float h = items[i].kind == K_HEADER ? hdrH : rowH;
            if (y + h > bottom) { text(mx + pw / 2, bottom - 8 * u, "...", 22, W_BOLD, kMuted, CENTER); break; }
            draw_item(items[i], mx, y, pw, h, i == g_sel[g_tab]);
            y += h;
        }
        if (!items.empty()) {
            const Item& s = items[g_sel[g_tab]];
            helpTitle = s.label; helpText = s.help; helpRestart = s.restart;
            if (s.disabled && s.kind != K_TOGGLE) helpText += (helpText.empty() ? "" : " ") + std::string("(Not available right now.)");
        }
    }
    // description
    {
        float dx = side ? mx + pw + 36 * u : mx, dy = side ? py : py + ph - descH + 16 * u;
        float dw = side ? W - dx - mx : pw;
        auto lines = wrap(helpText, 24, W_REG, dw - 56 * u);
        float dh = side ? (96 + 34 * lines.size() + (helpRestart ? 60 : 0)) * u : descH - 16 * u;
        round_rect(dx, dy, dw, dh, 20 * u, rgba(14, 18, 50, 170));
        float yy = dy + 22 * u;
        if (side) { text(dx + 28 * u, yy, helpTitle, 30, W_BOLD, kWhite); yy += 54 * u; }
        for (auto& l : lines) { if (!side && yy > dy + dh - 30 * u) break; text(dx + 28 * u, yy, l, 24, W_REG, rgba(205, 210, 232)); yy += 34 * u; }
        if (helpRestart) text(dx + 28 * u, yy + 12 * u, "Takes effect after a restart.", 22, W_SEMI, kOrange);
    }
    // footer
    if (g_tab == 5 && g_topic >= 0) draw_footer(H - 72 * u, {{"B", "Back"}, {"L3+R3", "Close"}});
    else draw_footer(H - 72 * u, {{"A", "Select"}, {"B", "Close"}, {"LB/RB", "Change tab"}});
    // confirmation box
    if (g_confirm.on) {
        fill(0, 0, W, H, rgba(0, 0, 0, 120));
        float bw = std::min(760 * u, W - 80 * u), bh = 300 * u, bx = (W - bw) / 2, by = (H - bh) / 2;
        round_rect(bx, by, bw, bh, 24 * u, rgba(24, 28, 70, 250));
        round_rect(bx, by, bw, 8 * u, 4 * u, kGold);
        text(bx + 40 * u, by + 36 * u, g_confirm.title, 36, W_BOLD, kWhite);
        float yy = by + 100 * u;
        for (auto& l : wrap(g_confirm.body, 25, W_REG, bw - 80 * u)) { text(bx + 40 * u, yy, l, 25, W_REG, rgba(215, 220, 240)); yy += 36 * u; }
        float fx = bx + 40 * u, fy = by + bh - 66 * u;
        fx += badge(fx, fy, "A", 36) + 10 * u; fx += text(fx, fy + 2 * u, "Yes", 26, W_SEMI, kWhite) + 40 * u;
        fx += badge(fx, fy, "B", 36) + 10 * u; text(fx, fy + 2 * u, "No", 26, W_SEMI, kWhite);
    }
    C.fade = 1;
}

void draw_hud() {
    float u = C.u, y = 16 * u;
    auto pill = [&](const std::string& t, float px, int wt, Col col) {   // centred at the top
        float w = tw(t, px, wt) + 28 * u, h = (px + 16) * u;
        round_rect((C.w - w) / 2, y, w, h, 12 * u, rgba(0, 0, 0, 150));
        text(C.w / 2.f, y + 6 * u, t, px, wt, col, CENTER);
        y += h + 8 * u;
    };
    if (S.showFps || S.showStats) {
        char b[96]; std::snprintf(b, sizeof b, "%.0f FPS", g_fps);
        pill(b, 24, W_BOLD, g_fps >= 57 ? kGreen : g_fps >= 40 ? kGold : kRed);
    }
    if (S.showStats) {
        char b[128];
        std::snprintf(b, sizeof b, "game frames %.1f/s  (%.0f%% of a Wii)  -  target speed %d%%", g_fps, g_fps / 59.94f * 100, S.gameSpeed);
        pill(b, 20, W_REG, kWhite);
    }
    if (S.showPos && g_havePos) {
        char b[96]; std::snprintf(b, sizeof b, "Mario  %.0f   %.0f   %.0f", g_pos[0], g_pos[1], g_pos[2]);
        pill(b, 20, W_REG, kWhite);
    }
    // pop-up messages, bottom centre, newest at the bottom
    auto now = Clock::now();
    g_toasts.erase(std::remove_if(g_toasts.begin(), g_toasts.end(), [&](const Toast& t) { return now - t.t > std::chrono::milliseconds(3000); }), g_toasts.end());
    float by = C.h - 110 * u;
    for (int i = (int)g_toasts.size() - 1; i >= 0; i--) {
        float age = std::chrono::duration<float>(now - g_toasts[i].t).count();
        C.fade = std::min(1.f, std::min(age / 0.15f, (3.0f - age) / 0.5f));
        float w = tw(g_toasts[i].text, 26, W_SEMI) + 56 * u;
        round_rect((C.w - w) / 2, by, w, 52 * u, 26 * u, rgba(14, 18, 50, 225));
        round_rect((C.w - w) / 2 + 14 * u, by + 20 * u, 12 * u, 12 * u, 6 * u, kGold);
        text(C.w / 2.f + 10 * u, by + 9 * u, g_toasts[i].text, 26, W_SEMI, kWhite, CENTER);
        by -= 62 * u;
    }
    C.fade = 1;
}

std::string g_lastHudKey;
bool g_hadOverlay = false;

// ------------------------------------------------------------------ calling the game
uint32_t game_call(Ctx* c, uint32_t fn, uint32_t a0 = 0) {
    Ctx p = *c; p.r[3] = a0; p.lr = 0; call_indirect(&p, fn); return p.r[3];
}
float ldf(uint32_t a) { uint32_t u = ld32(a); float f; std::memcpy(&f, &u, 4); return f; }
void stf(uint32_t a, float f) { uint32_t u; std::memcpy(&u, &f, 4); st32(a, u); }
bool obj_ok(uint32_t p) { return (p >= 0x80000000u && p < 0x81800000u) || (p >= 0x90000000u && p < 0x94000000u); }

void set_player_pos(Ctx* c, const float p[3]) {
    Ctx call = *c;
    call.r[1] -= 0x200;                          // room on the game's stack for the position
    uint32_t v = call.r[1] + 0x100;
    stf(v, p[0]); stf(v + 4, p[1]); stf(v + 8, p[2]);
    call.r[3] = v; call.lr = 0;
    call_indirect(&call, 0x8004F180);            // MR::setPlayerPos(const TVec3f&)
}
bool player_up(Ctx* c, float up[3]) {
    Ctx call = *c;
    call.r[1] -= 0x200;
    uint32_t v = call.r[1] + 0x100;
    stf(v, 0); stf(v + 4, 1); stf(v + 8, 0);
    call.r[3] = v; call.lr = 0;
    call_indirect(&call, 0x8004F3D0);            // MR::getPlayerUpVec(TVec3f*)
    for (int i = 0; i < 3; i++) up[i] = ldf(v + 4 * i);
    float l = std::sqrt(up[0] * up[0] + up[1] * up[1] + up[2] * up[2]);
    if (!(l > 0.5f && l < 2.f)) { up[0] = 0; up[1] = 1; up[2] = 0; return false; }
    for (int i = 0; i < 3; i++) up[i] /= l;
    return true;
}
} // namespace

// ================================================================== public
void settings_load_and_apply_env() {
    load_settings();
    load_codes();
    if (S.scale > 0) { char b[8]; std::snprintf(b, sizeof b, "%d", S.scale); set_env_default("G2_SCALE", b); }
    if (!S.widescreen) set_env_default("G2_ASPECT", "4:3");
    if (S.software) set_env_default("G2_RENDERER", "software");
    if (S.vsync) set_env_default("G2_VSYNC", "1");
    if (!S.texturePack) set_env_default("G2_NO_TEXTURE_PACK", "1");
    if (S.dumpTextures) set_env_default("G2_DUMP_TEXTURES", "1");
    if (S.forceAudio) set_env_default("G2_FORCE_AUDIO", "1");
    if (const char* f = std::getenv("G2_FORCE_AUDIO")) if (*f && *f != '0') S.forceAudio = true;
}

const MenuSettings& settings() { return S; }
std::string menu_exe_dir() { return exe_dir(); }
std::string menu_screenshot_dir() { return exe_dir() + "screenshots/"; }
void settings_clear_env() {
    for (const std::string& k : g_envSet) {
#ifdef _WIN32
        _putenv_s(k.c_str(), "");
#else
        unsetenv(k.c_str());
#endif
    }
    g_envSet.clear();
}
bool menu_is_open() { return g_open; }
void menu_set_open(bool open) {
    if (open == g_open) return;
    g_open = open;
    if (open) { g_openT = Clock::now(); g_confirm.on = false; }
}
void menu_message(const std::string& text) {
    if (!S.messages) return;
    g_toasts.push_back({text, Clock::now()});
    if (g_toasts.size() > 3) g_toasts.erase(g_toasts.begin());
}
bool menu_take_screenshot_request() { bool r = g_screenshot; g_screenshot = false; return r; }
bool menu_quit_requested() { return g_quit; }
bool menu_restart_requested() { return g_restart; }

void menu_key(MenuKey k) {
    if (k == MK_TOGGLE) { menu_set_open(!g_open); return; }
    if (!g_open) return;
    if (g_confirm.on) {
        if (k == MK_ACCEPT) { g_confirm.on = false; if (g_confirm.yes) g_confirm.yes(); }
        else if (k == MK_BACK) g_confirm.on = false;
        return;
    }
    if (k == MK_TAB_PREV || k == MK_TAB_NEXT) {
        g_tab = (g_tab + (k == MK_TAB_NEXT ? 1 : kTabCount - 1)) % kTabCount; g_topic = -1;
        return;
    }
    if (g_tab == 5 && g_topic >= 0) {
        if (k == MK_UP) g_topicScroll--;
        else if (k == MK_DOWN) g_topicScroll++;
        else if (k == MK_BACK || k == MK_LEFT) g_topic = -1;
        return;
    }
    std::vector<Item> items = build_tab(g_tab);
    if (items.empty()) return;
    int& s = g_sel[g_tab];
    fix_sel(items, 1);
    switch (k) {
    case MK_UP: case MK_DOWN: {
        int dir = k == MK_UP ? -1 : 1, n = (int)items.size();
        for (int i = 0; i < n; i++) { s = (s + dir + n) % n; if (selectable(items[s])) break; }
        break;
    }
    case MK_LEFT: case MK_RIGHT: adjust(items[s], k == MK_LEFT ? -1 : 1); break;
    case MK_ACCEPT: {
        Item& it = items[s];
        if (it.disabled) break;
        if ((it.kind == K_ACTION || it.kind == K_LINK) && it.act) it.act();
        else adjust(it, 0);
        if (g_tab == 4) save_settings();   // cheat codes are kept by name
        break;
    }
    case MK_BACK: menu_set_open(false); break;
    default: break;
    }
}

const uint32_t* menu_overlay(int w, int h, bool* changed) {
    *changed = false;
    if (w <= 0 || h <= 0) return nullptr;
    while (w > 2560) { w /= 2; h /= 2; }
    bool hud = S.showFps || S.showStats || (S.showPos && g_havePos) || !g_toasts.empty();
    if (!g_open && !hud) {
        if (g_hadOverlay) { g_hadOverlay = false; *changed = true; }
        return nullptr;
    }
    if (!g_open) {   // only draw again when something on screen changed
        char key[160];
        std::snprintf(key, sizeof key, "%dx%d %d%d%d %.0f %.0f %.0f %.0f %zu %lld", w, h, S.showFps, S.showStats, S.showPos, g_fps,
                      g_pos[0], g_pos[1], g_pos[2], g_toasts.size(),
                      g_toasts.empty() ? 0LL : (long long)(std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - g_toasts.back().t).count() / 50));
        if (g_hadOverlay && key == g_lastHudKey && g_toasts.empty()) return C.px.data();
        g_lastHudKey = key;
    }
    if (C.w != w || C.h != h) { C.w = w; C.h = h; C.px.assign((size_t)w * h, 0); }
    else std::fill(C.px.begin(), C.px.end(), 0u);
    C.u = std::min(h / 1080.f, w / 1500.f);
    if (g_open) draw_menu();
    else draw_hud();
    g_hadOverlay = true; *changed = true;
    return C.px.data();
}

void menu_video_frame(uint64_t gameFrames) {
    auto now = Clock::now();
    if (g_fpsT.time_since_epoch().count() == 0) { g_fpsT = now; g_lastGameFrames = gameFrames; return; }
    float dt = std::chrono::duration<float>(now - g_fpsT).count();
    if (dt >= 0.5f) { g_fps = (gameFrames - g_lastGameFrames) / dt; g_lastGameFrames = gameFrames; g_fpsT = now; }
}

void menu_game_tick(Ctx* c) {
    // Is Mario in a galaxy right now? (MR::getMarioHolder and its player actor exist)
    uint32_t holder = game_call(c, 0x803EDFE0);                       // MR::getMarioHolder()
    bool inLevel = obj_ok(holder) && obj_ok(game_call(c, 0x803EDFD0, holder));   // ... and its player actor
    uint32_t posp = 0;
    if (inLevel) { posp = game_call(c, 0x8004F0F0); inLevel = obj_ok(posp); }   // MR::getPlayerPos()
    if (!inLevel) {
        g_havePos = false;
        if (!g_pending.empty()) { menu_message("Only works while playing a galaxy"); g_pending.clear(); }
    } else {
        for (int i = 0; i < 3; i++) g_pos[i] = ldf(posp + 4 * i);
        g_havePos = std::isfinite(g_pos[0]) && std::isfinite(g_pos[1]) && std::isfinite(g_pos[2]);
        bool dead = (game_call(c, 0x8004F040) & 0xFF) != 0;            // MR::isPlayerDead()
        {   static uint32_t lastActor = 0;
            uint32_t actor = game_call(c, 0x803EDFD0, holder);
            if (actor != lastActor) { lastActor = actor; std::fprintf(stderr, "[menu] Mario's actor at %08X (health at +6B0)\n", actor); }
        }
        if (S.infHealth && !dead) {
            int life = (int)game_call(c, 0x8004FE10);                   // MR::getPlayerLife()
            if (life > 0 && life < 3) {
                game_call(c, 0x8004FE60, (uint32_t)(3 - life));          // MR::incPlayerLife(n)
                std::fprintf(stderr, "[menu] infinite health: topped up from %d\n", life);
            }
        }
        if (S.infLives) {
            int left = (int)game_call(c, 0x80023880);                   // MR::getPlayerLeft()
            if (left >= 0 && left < 99) game_call(c, 0x80023890, (uint32_t)(99 - left));   // MR::addPlayerLeft(n)
        }
        if (S.moonJump && !dead && (input_state().buttons & WB_A)) {
            bool ground = (game_call(c, 0x8004EFA0) & 0xFF) != 0;      // MR::isOnGroundPlayer()
            if (!ground) {   // keep a steady speed away from the planet (MarioAccess::getVelocity / addVelocity)
                float up[3]; player_up(c, up);
                uint32_t vp = game_call(c, 0x803B5E90);
                if (obj_ok(vp)) {
                    float vd = ldf(vp) * up[0] + ldf(vp + 4) * up[1] + ldf(vp + 8) * up[2];
                    const float want = 14.0f;
                    if (vd < want) {
                        Ctx call = *c;
                        call.r[1] -= 0x200;
                        uint32_t v = call.r[1] + 0x100;
                        for (int i = 0; i < 3; i++) stf(v + 4 * i, up[i] * (want - vd));
                        call.r[3] = v; call.lr = 0;
                        call_indirect(&call, 0x803B6B10);
                    }
                }
            }
        }
        for (Pending p : g_pending) {
            switch (p) {
            case P_SAVE: std::memcpy(g_savedPos, g_pos, sizeof g_savedPos); g_haveSaved = true; menu_message("Position saved"); break;
            case P_LOAD: if (g_haveSaved) { set_player_pos(c, g_savedPos); menu_message("Back at the saved position"); } break;
            case P_LIFT: {
                float up[3]; player_up(c, up);
                float q[3] = { g_pos[0] + up[0] * 500, g_pos[1] + up[1] * 500, g_pos[2] + up[2] * 500 };
                set_player_pos(c, q); menu_message("Mario lifted up"); break;
            }
            case P_BITS: game_call(c, 0x800239C0, 100); menu_message("+100 Star Bits"); break;    // MR::addStarPiece(n)
            case P_LIVES: {
                int left = (int)game_call(c, 0x80023880);
                int add = std::clamp(99 - left, 0, 10);
                if (add) game_call(c, 0x80023890, (uint32_t)add);
                menu_message("+" + std::to_string(add) + " lives"); break;
            }
            default: break;
            }
        }
        g_pending.clear();
    }
    for (const Code& cd : g_codes) if (cd.enabled && cd.usable) run_code(cd);
}
