// timers.cpp - things that happen on a clock: the video "frame finished"
// interrupt (60 times a second on an NTSC Wii).
#include "ppc.h"
#include "input.h"
#include "events.h"
#include "mmio.h"
#include "game_symbols.h"
#include "gx.h"
#include "gx_render.h"
#include "window.h"
#include "menu.h"
#include <filesystem>
#include <ctime>
#include <chrono>
#include <cstdio>
#include <thread>
#include <algorithm>
#include <cstdlib>
#include <vector>
#include <string>
void gpu_request_hires_shot(const std::string& path);   // gx_gpu.cpp

using Clock = std::chrono::steady_clock;
static Clock::time_point g_nextRetrace;
static uint64_t g_retraces = 0;
static bool g_decArmed;
static Clock::time_point g_decDeadline;
static void fire_decrementer(Ctx* c);
static const auto kFrameWii = std::chrono::nanoseconds(16683350);   // 59.94 Hz
// One video frame; shorter or longer when the PC menu's "Game speed" is not 100%.
static Clock::duration frame_len() {
    int sp = settings().gameSpeed;
    return sp == 100 || sp <= 0 ? Clock::duration(kFrameWii) : Clock::duration(std::chrono::nanoseconds(16683350LL * 100 / sp));
}
#define kFrame frame_len()
static bool g_paused = false;

// Find which interrupt slot the game put its video handler in.
static int vi_slot() {
    static int slot = -2;
    if (slot != -2) return slot;
    uint32_t table = ld32(SYM_InterruptHandlerTable);
    if (!table) return -1;                       // interrupt system not set up yet
    for (int i = 0; i < 32; i++)
        if (ld32(table + 4 * i) == SYM___VIRetraceHandler) { slot = i; break; }
    if (slot < 0) return -1;
    std::fprintf(stderr, "[timers] video interrupt handler found in slot %d\n", slot);
    return slot;
}

// G2_LIVE_SHOT: write the last picture brought back from the graphics chip, and the game frame
// beside it ("idle" when the game is paused waiting for G2_INPUT_LIVE commands).
void live_shot_now(bool idle) {
    static const char* lp = std::getenv("G2_LIVE_SHOT");
    const RenderStats& rs = render_stats();
    if (!lp || !rs.readbackXfb || !rs.readbackW || !rs.readbackH) return;
    std::vector<uint32_t> px(rs.readbackW * rs.readbackH);
    render_xfb_to_rgba(rs.readbackXfb, rs.readbackW, rs.readbackH, rs.readbackStride, px.data());
    std::string tmp = std::string(lp) + ".tmp";
    save_bmp(tmp.c_str(), px.data(), (int)rs.readbackW, (int)rs.readbackH);
    std::remove(lp); std::rename(tmp.c_str(), lp);
    {   // with the PC menu or on-screen displays showing: also <shot>_menu.bmp, 1280x720 with them on top
        const int W = 1280, H = 720;
        bool changed;
        const uint32_t* ov = menu_overlay(W, H, &changed);
        std::string mp = std::string(lp) + "_menu.bmp";
        if (ov) {
            std::vector<uint32_t> big((size_t)W * H);
            for (int y = 0; y < H; y++) for (int x = 0; x < W; x++) {
                uint32_t s = px[(size_t)(y * rs.readbackH / H) * rs.readbackW + x * rs.readbackW / W];   // 0xRRGGBBAA
                uint32_t o = ov[(size_t)y * W + x];                                                     // bytes R,G,B,A premultiplied
                uint32_t ia = 255 - (o >> 24);
                uint32_t r = (o & 255) + ((s >> 24) & 255) * ia / 255, g = ((o >> 8) & 255) + ((s >> 16) & 255) * ia / 255,
                         b = ((o >> 16) & 255) + ((s >> 8) & 255) * ia / 255;
                big[(size_t)y * W + x] = (std::min(r, 255u) << 24) | (std::min(g, 255u) << 16) | (std::min(b, 255u) << 8) | 255u;
            }
            save_bmp(mp.c_str(), big.data(), W, H);
        } else std::remove(mp.c_str());
    }
    {   // G2_SHOT_RANGE=a-b[,c-d...]: also keep a numbered copy (rb_FRAME.bmp) of each picture in these game frames
        static const char* rg = std::getenv("G2_SHOT_RANGE");
        unsigned long long fr = (unsigned long long)input_frame_count();
        for (const char* q = rg; q && *q; ) {
            unsigned long long a = 0, b2 = 0; int used = 0;
            if (std::sscanf(q, "%llu-%llu%n", &a, &b2, &used) < 2) break;
            if (fr >= a && fr <= b2) {
                char name[64]; std::snprintf(name, sizeof name, "rb_%06llu.bmp", fr);
                save_bmp(name, px.data(), (int)rs.readbackW, (int)rs.readbackH);
                break;
            }
            q += used; if (*q == ',') q++;
        }
    }
    if (FILE* f = std::fopen((std::string(lp) + ".txt").c_str(), "w")) {
        float pp[3];
        if (input_player_pos(pp)) std::fprintf(f, "%llu%s pos %.0f %.0f %.0f\n", (unsigned long long)input_frame_count(), idle ? " idle" : "", pp[0], pp[1], pp[2]);
        else std::fprintf(f, "%llu%s\n", (unsigned long long)input_frame_count(), idle ? " idle" : "");
        std::fclose(f);
    }
}

static void fire_retrace(Ctx* c) {
    int slot = vi_slot();
    if (slot < 0) return;
    // Raise "display interrupt 0" in the VI registers so the handler sees why it was called.
    mmio_poke32(0xCC002030, mmio_peek32(0xCC002030) | 0x80000000u);
    g_retraces++;
    menu_video_frame(g_gxStats.drawDones);
    window_present();
    {   // the PC menu's "Take a screenshot": the next picture brought back from the graphics chip
        static bool want = false; static uint64_t count = 0;
        const RenderStats& rs = render_stats();
        void gpu_request_readback(); bool gpu_active();
        if (menu_take_screenshot_request()) {
            if (gpu_active()) {   // graphics chip: full resolution PNG, saved by gx_gpu.cpp
                std::time_t t = std::time(nullptr); char name[64];
                std::strftime(name, sizeof name, "galaxy2_%Y%m%d_%H%M%S.png", std::localtime(&t));
                gpu_request_hires_shot(menu_screenshot_dir() + name);
                menu_message("Screenshot saved");
            } else { want = true; count = rs.readbackCount; gpu_request_readback(); }
        }
        uint32_t xfb = gpu_active() ? rs.readbackXfb : rs.lastXfb, w = gpu_active() ? rs.readbackW : rs.lastXfbWidth,
                 h = gpu_active() ? rs.readbackH : rs.lastXfbHeight, st = gpu_active() ? rs.readbackStride : rs.lastXfbStride;
        if (want && (!gpu_active() || rs.readbackCount != count) && xfb && w && h) {
            want = false;
            std::vector<uint32_t> px((size_t)w * h);
            render_xfb_to_rgba(xfb, w, h, st, px.data());
            std::string dir = menu_screenshot_dir();
            std::error_code ec; std::filesystem::create_directories(dir, ec);
            std::time_t t = std::time(nullptr); char name[64];
            std::strftime(name, sizeof name, "galaxy2_%Y%m%d_%H%M%S.bmp", std::localtime(&t));
            save_bmp((dir + name).c_str(), px.data(), (int)w, (int)h);
            menu_message("Screenshot saved");
        }
    }
    {   // G2_LOG_AT=N: describe every draw of the picture made at game frame N (like "!log")
        static const char* la = std::getenv("G2_LOG_AT");
        static bool done = false;
        void gx_request_log();
        if (la && !done && input_frame_count() >= (uint64_t)std::atoll(la)) { done = true; gx_request_log(); }
    }
    {   // G2_SAVE_FRAMES=N: every N video frames (default 300) save the TV picture as frame_NNNNN.bmp
        static const char* sv = std::getenv("G2_SAVE_FRAMES");
        static const uint64_t every = sv ? (std::atoi(sv) > 1 ? (uint64_t)std::atoi(sv) : 300) : 0;
        const RenderStats& rs = render_stats();
        if (every && g_retraces % every == 0 && rs.lastXfb && rs.lastXfbWidth && rs.lastXfbHeight) {
            std::vector<uint32_t> px(rs.lastXfbWidth * rs.lastXfbHeight);
            render_xfb_to_rgba(rs.lastXfb, rs.lastXfbWidth, rs.lastXfbHeight, rs.lastXfbStride, px.data());
            char name[64]; std::snprintf(name, sizeof name, "frame_%05llu.bmp", (unsigned long long)g_retraces);
            save_bmp(name, px.data(), (int)rs.lastXfbWidth, (int)rs.lastXfbHeight);
        }
    }
    {   // G2_LIVE_SHOT=file.bmp: keep overwriting one picture (every 15 video frames) for live steering
        static const char* lp = std::getenv("G2_LIVE_SHOT");
        const RenderStats& rs = render_stats();
        void gpu_request_readback();
        if (lp && g_retraces % 15 == 14) gpu_request_readback();   // the next TV picture comes back from the graphics chip
        // Save the picture that was brought back (the game alternates between two TV buffers,
        // and only the one read back holds a current picture).
        static uint64_t savedCount = 0;
        if (lp && rs.readbackCount != savedCount) { savedCount = rs.readbackCount; live_shot_now(false); }
    }
    if (g_retraces % 300 == 0)   // every ~5 seconds: a status line for developers
        std::fprintf(stderr, "[status] %llu video frames | GPU: %llu bytes, %llu draws, %llu draw-done, %llu tokens, %llu unknown\n",
            (unsigned long long)g_retraces, (unsigned long long)g_gxStats.bytes, (unsigned long long)g_gxStats.draws,
            (unsigned long long)g_gxStats.drawDones, (unsigned long long)g_gxStats.tokens, (unsigned long long)g_gxStats.unknownOps);
    if (g_retraces % 300 == 0) {
        {   // where the time went in the last 300 video frames (about 5 seconds)
            static uint64_t lf = 0, ld = 0, lc = 0, ldd = 0;
            static auto lt = std::chrono::steady_clock::now();
            auto now = std::chrono::steady_clock::now();
            double secs = std::chrono::duration<double>(now - lt).count();
            uint64_t frames = g_gxStats.drawDones - ldd;
            std::fprintf(stderr, "[status] speed: %.1f game frames/s | GPU commands %.0f ms/s (drawing %.0f, TV copies %.0f)\n",
                frames / secs, (g_gxStats.nsFifo - lf) / 1e6 / secs, (g_gxStats.nsDraw - ld) / 1e6 / secs, (g_gxStats.nsCopy - lc) / 1e6 / secs);
            lf = g_gxStats.nsFifo; ld = g_gxStats.nsDraw; lc = g_gxStats.nsCopy; ldd = g_gxStats.drawDones; lt = now;
        }
        static bool dumpThreads = std::getenv("G2_DUMP_THREADS") != nullptr;
        if (dumpThreads) { void threads_dump(); void threads_dump_running(uint32_t, uint32_t); threads_dump(); threads_dump_running(c->r[1], c->lr); void gx_fifo_debug(); gx_fifo_debug(); }
        const RenderStats& rs = render_stats();
        std::fprintf(stderr, "[status] renderer: %llu triangles drawn, %llu skipped, %llu frames copied to the TV buffer\n",
            (unsigned long long)rs.triangles, (unsigned long long)rs.trianglesSkipped, (unsigned long long)rs.xfbCopies);
    }
    call_guest(c, SYM___VIRetraceHandler, (uint32_t)slot, ld32(0x800000D4));
}

// Frame pacing. On a Wii the game's main thread finishes a frame well inside
// 1/60 s and then sleeps until the next video frame; that sleep is when the
// lower-priority loading threads get the CPU. Our PC version can take longer
// than 1/60 s per frame, so a "frame done" would always be waiting and the
// main thread would never sleep - starving the loaders. So a frame signal is
// held back while the main thread is still busy, and once main sleeps, the
// other threads get a short guaranteed slice before it is woken again.
// (The game counts time in frames, so it simply runs slower, never wrong.)
// G2_NO_PACING=1 turns this off.
static uint32_t g_mainThread;            // the boot thread: it runs the frame loop
static uint32_t g_lastCur;
static Clock::time_point g_switchTime;
static bool g_holding;
static bool pacing_hold(Clock::time_point now) {
    static bool off = std::getenv("G2_NO_PACING") != nullptr;
    if (off || !settings().pacing) return false;
    uint32_t cur = ld32(0x800000E4);
    if (cur != g_lastCur) { g_lastCur = cur; g_switchTime = now; }
    if (!g_mainThread) {
        if (!cur || vi_slot() < 0) return false;
        g_mainThread = cur;
        std::fprintf(stderr, "[timers] frame pacing on: main thread %08X\n", cur);
    }
    if (cur == 0) return false;                                 // idle: nobody wants the CPU
    if (now > g_nextRetrace + 6 * kFrame) return false;         // never hold more than ~0.1 s
    if (cur == g_mainThread) return true;                       // main still working on its frame
    return now - g_switchTime < std::chrono::milliseconds(3);   // give the others a slice
}

void audio_tick();
static void timer_hook(Ctx*) {
    audio_tick();
    auto now = Clock::now();
    if (g_decArmed && now >= g_decDeadline) { g_decArmed = false; events_post(fire_decrementer); }
    if (g_nextRetrace.time_since_epoch().count() == 0) g_nextRetrace = now + kFrame;
    g_holding = now >= g_nextRetrace && pacing_hold(now);
    if (now >= g_nextRetrace && !g_holding) {
        g_nextRetrace += kFrame;
        if (now > g_nextRetrace + 4 * kFrame) g_nextRetrace = now + kFrame;   // fell far behind: skip
        events_post(fire_retrace);
    }
}

// ---------------------------------------------------------------- decrementer (OS alarms)
// The OS loads the CPU's countdown register with "ticks until the next alarm";
// when it reaches zero the CPU takes a decrementer interrupt and the OS runs
// the alarms that are due. Ticks run at 60.75 MHz.
void timers_set_decrementer(uint32_t ticks) {
    int64_t t = (int32_t)ticks;
    if (t < 0) t = 0;
    g_decArmed = true;
    g_decDeadline = Clock::now() + std::chrono::nanoseconds(t * 1000 / 61);   // ~16.46 ns per tick
}
static void fire_decrementer(Ctx* c) {
    call_guest(c, SYM_DecrementerExceptionCallback, 8 /* decrementer exception */, ld32(0x800000D4));
}

uint64_t timers_retrace_count() { return g_retraces; }

// A small PC thread that raises the "interrupt due" flag when the next video
// frame or OS alarm is due, so that game loops stop and let it run.
// Hang watchdog: if no video frame has happened for 5 seconds, print where
// the game is looping (the last game code that checked for interrupts).
extern Ctx* volatile g_lastPollCtx;
extern volatile uint32_t g_lastEnabledPollLr;
bool events_in_interrupt();
static void watchdog_check() {
    static uint64_t lastCount = 0; static auto lastChange = Clock::now(); static int reports = 0;
    if (g_retraces != lastCount || g_paused) { lastCount = g_retraces; lastChange = Clock::now(); return; }
    if (reports >= 3 || Clock::now() - lastChange < std::chrono::seconds(5)) return;
    lastChange = Clock::now(); reports++;
    Ctx* c = g_lastPollCtx;
    if (!c) return;
    std::fprintf(stderr, "[watchdog] no video frame for 5 s; game code last seen: lr %08X, interrupts %s, r3 %08X r4 %08X, stack",
                 c->lr, (c->msr & 0x8000) ? "on" : "OFF", c->r[3], c->r[4]);
    uint32_t sp = c->r[1];
    for (int i = 0; i < 10 && sp >= 0x80000000u && sp < 0x81800000u; i++) { sp = ld32(sp); if (sp < 0x80000000u || sp >= 0x81800000u) break; std::fprintf(stderr, " %08X", ld32(sp + 4)); }
    std::fprintf(stderr, "\n");
    std::fprintf(stderr, "[watchdog] last check with interrupts on: lr %08X; msr %08X; delivering %d\n", g_lastEnabledPollLr, c->msr, (int)events_in_interrupt());
    if (reports == 1) { void threads_dump(); threads_dump(); }
}
static void clock_thread() {
    for (;;) {
        watchdog_check();
        auto now = Clock::now();
        auto next = g_nextRetrace.time_since_epoch().count() ? g_nextRetrace : now + kFrame;
        if (g_decArmed && g_decDeadline < next) next = g_decDeadline;
        if (g_holding && next <= now) next = now + std::chrono::microseconds(500);   // re-check soon, don't spin
        if (next > now) std::this_thread::sleep_until(std::min(next, now + std::chrono::milliseconds(4)));
        if (Clock::now() >= next) events_kick();
    }
}

// The PC menu pauses the game: afterwards the video frames, OS alarms and the game's
// clock carry on from where they were, as if no time had passed.
void timers_pause(bool on) {
    static Clock::time_point t0;
    if (on) { g_paused = true; t0 = Clock::now(); return; }
    auto d = Clock::now() - t0;
    g_nextRetrace += d;
    if (g_decArmed) g_decDeadline += d;
    extern int64_t g_pausedNs;
    g_pausedNs += std::chrono::duration_cast<std::chrono::nanoseconds>(d).count();
    g_paused = false;
}

static struct InstallTimers {
    InstallTimers() {
        events_set_timer_hook(timer_hook);
        std::thread(clock_thread).detach();
    }
} s_installTimers;
