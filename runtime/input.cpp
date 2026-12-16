// input.cpp - the controller state the game reads every frame.
//
// The live state comes from the PC controls (window.cpp). For testing without
// anybody holding the controller, G2_INPUT_SCRIPT adds scripted presses:
//
//   G2_INPUT_SCRIPT="600-610:A;900-905:A;1200-1400:STICKUP"
//
// means "hold A during game frames 600-610 and 900-905, push the stick up
// during 1200-1400". Names: A B 1 2 PLUS MINUS HOME UP DOWN LEFT RIGHT Z C
// SHAKE STICKUP STICKDOWN STICKLEFT STICKRIGHT, and @x,y to point the remote
// at a screen position (-1..1 each, e.g. "@0.5,-0.2"). Several names: "A+Z".
//
// G2_INPUT_LIVE=file: steer a running game from another program. Each line
// added to the file is "frames:names" (hold names for that many game frames,
// after the previous line has finished), e.g. "90:STICKRIGHT" or "10:A".
// "frames:-" waits. Combine with G2_LIVE_SHOT to see the picture.
// G2_INPUT_LIVE_STEP=1: the game pauses whenever the commands run out (and
// saves the G2_LIVE_SHOT picture then), so whoever is steering has time to look.
#include "input.h"
#include "menu.h"
#include "ppc.h"
#include "gx_render.h"
void gx_request_log();
extern uint32_t g_skipBlend[8]; extern int g_skipBlendN;   // gx_gpu.cpp
#include <SDL3/SDL_timer.h>
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>
void gpu_request_hires_shot(const std::string& path);   // gx_gpu.cpp

namespace {
InputState g_live, g_out;
uint64_t g_frame = 0;

struct ScriptStep { uint64_t from, to; std::string names; };
std::vector<ScriptStep> g_script;
bool g_scriptLoaded = false;

void load_script() {
    g_scriptLoaded = true;
    const char* s = std::getenv("G2_INPUT_SCRIPT");
    if (!s) return;
    std::string all = s;
    size_t pos = 0;
    while (pos < all.size()) {
        size_t end = all.find(';', pos);
        if (end == std::string::npos) end = all.size();
        std::string item = all.substr(pos, end - pos);
        pos = end + 1;
        unsigned long long a = 0, b = 0; char names[128] = {};
        if (std::sscanf(item.c_str(), "%llu-%llu:%127s", &a, &b, names) == 3 ||
            (std::sscanf(item.c_str(), "%llu:%127s", &a, names) == 2 && (b = a, true)))
            g_script.push_back({a, b, names});
    }
    std::fprintf(stderr, "[input] %zu scripted presses loaded from G2_INPUT_SCRIPT\n", g_script.size());
}

void apply_names(InputState& st, const std::string& names) {
    size_t pos = 0;
    while (pos <= names.size()) {
        size_t end = names.find('+', pos);
        if (end == std::string::npos) end = names.size();
        std::string n = names.substr(pos, end - pos);
        pos = end + 1;
        struct { const char* name; uint32_t bit; } btn[] = {
            {"A", WB_A}, {"B", WB_B}, {"1", WB_1}, {"2", WB_2}, {"PLUS", WB_PLUS}, {"MINUS", WB_MINUS},
            {"HOME", WB_HOME}, {"UP", WB_UP}, {"DOWN", WB_DOWN}, {"LEFT", WB_LEFT}, {"RIGHT", WB_RIGHT},
            {"Z", WB_Z}, {"C", WB_C}};
        for (auto& b : btn) if (n == b.name) st.buttons |= b.bit;
        if (n == "SHAKE") st.shake = true;
        float px, py;   // "@x,y": point the Wii Remote at screen position x,y (-1..1, y down)
        if (n.size() > 1 && n[0] == '@' && std::sscanf(n.c_str() + 1, "%f,%f", &px, &py) == 2) {
            st.ptrX = px; st.ptrY = py; st.ptrValid = true;
        }
        if (n == "STICKUP") st.stickY = 1;
        if (n == "STICKDOWN") st.stickY = -1;
        if (n == "STICKLEFT") st.stickX = -1;
        if (n == "STICKRIGHT") st.stickX = 1;
    }
}
}

// ---- live control file
namespace {
struct LiveStep { uint64_t frames; std::string names; };
std::vector<LiveStep> g_liveQueue;
size_t g_liveRead = 0;          // bytes of the file already read
float g_move[3] = {0, 0, 0};    // "!mv" offset waiting to be applied
bool g_movePending = false;
float g_playerPos[3] = {0, 0, 0};
bool g_havePlayerPos = false;
uint64_t g_scriptEnd = 0;
uint64_t g_liveEnd = 0;         // game frame when the current live step ends
std::string g_liveNames;

void poll_live_file() {
    static const char* path = std::getenv("G2_INPUT_LIVE");
    if (!path) return;
    FILE* f = std::fopen(path, "rb");
    if (!f) return;
    std::fseek(f, 0, SEEK_END);
    long size = std::ftell(f);
    if (size > (long)g_liveRead) {
        std::string buf((size_t)(size - (long)g_liveRead), '\0');
        std::fseek(f, (long)g_liveRead, SEEK_SET);
        size_t got = std::fread(&buf[0], 1, buf.size(), f);
        buf.resize(got);
        size_t lastNl = buf.rfind('\n');
        if (lastNl != std::string::npos) {
            g_liveRead += lastNl + 1;
            size_t pos = 0;
            while (pos <= lastNl) {
                size_t e = buf.find('\n', pos);
                std::string line = buf.substr(pos, e - pos);
                pos = e + 1;
                unsigned long long n = 0; char names[128] = {};
                if (line.rfind("!log", 0) == 0) { ::gx_request_log(); continue; }
                if (line.rfind("!skipblend", 0) == 0) {   // "!skipblend XXXX" hides draws with that blend mode; "!skipblend" alone shows all again
                    unsigned v = 0;
                    if (std::sscanf(line.c_str(), "!skipblend %x", &v) == 1 && ::g_skipBlendN < 8) ::g_skipBlend[::g_skipBlendN++] = v;
                    else ::g_skipBlendN = 0;
                    std::fprintf(stderr, "[input] hiding %d blend modes\n", ::g_skipBlendN);
                    continue;
                }
                if (line.rfind("!mv", 0) == 0) { g_liveQueue.push_back({0, line}); continue; }   // applied in turn
                if (line.rfind("!shot ", 0) == 0) {   // "!shot path.png": full-resolution screenshot of the next picture
                    gpu_request_hires_shot(line.substr(6));
                    continue;
                }
                if (line.rfind("!menu ", 0) == 0) {   // "!menu open|up|down|left|right|a|b|lb|rb": drive the PC menu
                    std::string k = line.substr(6);
                    static const std::pair<const char*, MenuKey> keys[] = {{"open", MK_TOGGLE}, {"up", MK_UP}, {"down", MK_DOWN}, {"left", MK_LEFT},
                        {"right", MK_RIGHT}, {"a", MK_ACCEPT}, {"b", MK_BACK}, {"lb", MK_TAB_PREV}, {"rb", MK_TAB_NEXT}};
                    for (auto& kk : keys) if (k == kk.first) menu_key(kk.second);
                    continue;
                }
                {   // "!peek addr count": print guest memory words (hex and as floats)
                    unsigned a = 0, cnt = 0;
                    if (std::sscanf(line.c_str(), "!peek %x %u", &a, &cnt) == 2 && a >= 0x80000000u && a < 0x81800000u) {
                        for (unsigned i = 0; i < cnt && i < 64; i++) {
                            uint32_t w = ld32(a + 4 * i); float fv; std::memcpy(&fv, &w, 4);
                            std::fprintf(stderr, "[peek] %08X +%02X: %08X %g\n", a + 4 * i, 4 * i, w, fv);
                        }
                        continue;
                    }
                }
                {   // "!poke addr XXXXXXXX": write one word of guest memory (e.g. to give lives while testing)
                    unsigned a = 0, v = 0;
                    if (std::sscanf(line.c_str(), "!poke %x %x", &a, &v) == 2 && a >= 0x80000000u && a < 0x81800000u) {
                        st32(a, v);
                        std::fprintf(stderr, "[poke] %08X = %08X\n", a, v);
                        continue;
                    }
                }
                {   // "!find XXXXXXXX [from]": list (up to 16) word-aligned places in main memory holding
                    // this word, starting at address "from" (to see past the first 16)
                    unsigned v = 0, from = 0x80000000u;
                    if (std::sscanf(line.c_str(), "!find %x %x", &v, &from) >= 1) {
                        int hits = 0;
                        if (from < 0x80000000u || from >= 0x81800000u) from = 0x80000000u;
                        for (uint32_t a = from & ~3u; a < 0x81800000u && hits < 16; a += 4)
                            if (ld32(a) == v) { std::fprintf(stderr, "[find] %08X at %08X\n", v, a); hits++; }
                        std::fprintf(stderr, "[find] %d found\n", hits);
                        continue;
                    }
                }
                if (std::sscanf(line.c_str(), "%llu:%127s", &n, names) == 2) g_liveQueue.push_back({n, names});
            }
        }
    }
    std::fclose(f);
}
}  // namespace

void input_set_live(const InputState& s) { g_live = s; }

// Video frame: nothing to do here any more (the live state is already stored).
void input_frame() {}

// Game frame: the game reads its controllers once per frame of its own, which
// can be slower than 60 per second on a slow PC. Counting these keeps scripted
// presses at the same point of the game on every run.
void input_game_frame() {
    if (!g_scriptLoaded) load_script();
    g_frame++;
    InputState st = g_live;
    for (const ScriptStep& step : g_script)
        if (g_frame >= step.from && g_frame <= step.to) {
            apply_names(st, step.names);
            if (g_frame == step.from) std::fprintf(stderr, "[input] frame %llu: script presses %s\n", (unsigned long long)g_frame, step.names.c_str());
        }
    if (g_frame % 5 == 0) poll_live_file();
    {   // G2_WATCH=addr[:size],...: print guest memory values whenever they change (developer tool).
        // An address written as base+off*ptr means "follow the pointer at base, then add off".
        static std::vector<std::pair<uint32_t, uint32_t>> watch; static std::vector<uint32_t> last; static bool init = false;
        if (!init) {
            init = true;
            if (const char* w = std::getenv("G2_WATCH")) {
                std::string all = w; size_t pos = 0;
                while (pos < all.size()) {
                    size_t e = all.find(',', pos); if (e == std::string::npos) e = all.size();
                    std::string it = all.substr(pos, e - pos); pos = e + 1;
                    unsigned a = 0, n = 4; std::sscanf(it.c_str(), "%x:%u", &a, &n);
                    watch.push_back({a, n}); last.push_back(0xDEADBEEF);
                }
            }
        }
        for (size_t i = 0; i < watch.size(); i++) {
            uint32_t a = watch[i].first, n = watch[i].second;
            uint32_t v = n == 1 ? ld8(a) : n == 2 ? ld16(a) : ld32(a);
            if (v != last[i]) { std::fprintf(stderr, "[watch] frame %llu: %08X = %X\n", (unsigned long long)g_frame, a, v); last[i] = v; }
        }
    }
    static const bool step = std::getenv("G2_INPUT_LIVE_STEP") != nullptr;
    uint64_t& scriptEnd = g_scriptEnd;   // pausing starts once the G2_INPUT_SCRIPT presses are over
    if (step && !scriptEnd) { scriptEnd = 1; for (const ScriptStep& st2 : g_script) scriptEnd = std::max(scriptEnd, st2.to); }
    static uint64_t askedAt = 0;   // readback requested: wait one picture, then pause
    if (step && g_frame > scriptEnd && g_frame >= g_liveEnd && g_liveQueue.empty()) {
        void live_shot_now(bool idle); void gpu_request_readback();
        poll_live_file();
        if (g_liveQueue.empty()) {
            if (!askedAt) { askedAt = render_stats().readbackCount + 1; gpu_request_readback(); }
            else if (render_stats().readbackCount >= askedAt) {
                askedAt = 0;
                live_shot_now(true);
                while (g_liveQueue.empty()) { SDL_Delay(10); poll_live_file(); }
            }
        }
    }
    while (g_frame >= g_liveEnd && !g_liveQueue.empty() && g_liveQueue.front().names.rfind("!mv", 0) == 0) {
        float mx, my, mz;
        if (std::sscanf(g_liveQueue.front().names.c_str(), "!mv %f %f %f", &mx, &my, &mz) == 3) {
            g_move[0] += mx; g_move[1] += my; g_move[2] += mz; g_movePending = true;
        }
        g_liveQueue.erase(g_liveQueue.begin());
    }
    if (g_frame >= g_liveEnd && !g_liveQueue.empty()) {
        g_liveEnd = g_frame + g_liveQueue.front().frames;
        g_liveNames = g_liveQueue.front().names;
        g_liveQueue.erase(g_liveQueue.begin());
        std::fprintf(stderr, "[input] frame %llu: live %s for %llu frames\n", (unsigned long long)g_frame, g_liveNames.c_str(), (unsigned long long)(g_liveEnd - g_frame));
    }
    // While a step has ended and the picture for it is still being taken (a frame
    // or two), keep holding its buttons: letting go there broke held actions
    // such as Yoshi's tongue (B must stay down the whole time).
    bool betweenSteps = step && g_frame > scriptEnd && g_frame >= g_liveEnd && g_liveQueue.empty();
    if ((g_frame < g_liveEnd || betweenSteps) && g_liveNames != "-") apply_names(st, g_liveNames);
    g_out = st;
}

const InputState& input_state() { return g_out; }
uint64_t input_frame_count() { return g_frame; }

bool input_take_move(float d[3]) {
    if (!g_movePending) return false;
    for (int i = 0; i < 3; i++) { d[i] = g_move[i]; g_move[i] = 0; }
    g_movePending = false;
    return true;
}
void input_note_player_pos(float x, float y, float z) { g_playerPos[0] = x; g_playerPos[1] = y; g_playerPos[2] = z; g_havePlayerPos = true; }
bool input_player_pos(float p[3]) { for (int i = 0; i < 3; i++) p[i] = g_playerPos[i]; return g_havePlayerPos; }
bool input_live_stepping() {
    static const bool step = std::getenv("G2_INPUT_LIVE_STEP") != nullptr;
    return step && g_scriptEnd && g_frame > g_scriptEnd;
}

// The PC menu's pause loop keeps reading the G2_INPUT_LIVE file ("!menu ..." lines) for tests.
void input_poll_commands() { poll_live_file(); }
