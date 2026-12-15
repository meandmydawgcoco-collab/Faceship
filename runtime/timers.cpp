// timers.cpp - things that happen on a clock: the video "frame finished"
// interrupt (60 times a second on an NTSC Wii).
#include "ppc.h"
#include "events.h"
#include "mmio.h"
#include "game_symbols.h"
#include "gx.h"
#include "gx_render.h"
#include "window.h"
#include <chrono>
#include <cstdio>
#include <thread>
#include <algorithm>
#include <cstdlib>
#include <vector>

using Clock = std::chrono::steady_clock;
static Clock::time_point g_nextRetrace;
static uint64_t g_retraces = 0;
static bool g_decArmed;
static Clock::time_point g_decDeadline;
static void fire_decrementer(Ctx* c);
static const auto kFrame = std::chrono::nanoseconds(16683350);   // 59.94 Hz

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

static void fire_retrace(Ctx* c) {
    int slot = vi_slot();
    if (slot < 0) return;
    // Raise "display interrupt 0" in the VI registers so the handler sees why it was called.
    mmio_poke32(0xCC002030, mmio_peek32(0xCC002030) | 0x80000000u);
    g_retraces++;
    window_present();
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
        // G2_SAVE_FRAMES=1: save the picture last sent to the TV as frame_NNNNN.bmp
        static bool save = std::getenv("G2_SAVE_FRAMES") != nullptr;
        if (save && rs.lastXfb && rs.lastXfbWidth && rs.lastXfbHeight) {
            std::vector<uint32_t> px(rs.lastXfbWidth * rs.lastXfbHeight);
            render_xfb_to_rgba(rs.lastXfb, rs.lastXfbWidth, rs.lastXfbHeight, rs.lastXfbStride, px.data());
            char name[64]; std::snprintf(name, sizeof name, "frame_%05llu.bmp", (unsigned long long)g_retraces);
            save_bmp(name, px.data(), (int)rs.lastXfbWidth, (int)rs.lastXfbHeight);
            std::fprintf(stderr, "[status] saved %s\n", name);
        }
    }
    call_guest(c, SYM___VIRetraceHandler, (uint32_t)slot, ld32(0x800000D4));
}

static void timer_hook(Ctx*) {
    auto now = Clock::now();
    if (g_decArmed && now >= g_decDeadline) { g_decArmed = false; events_post(fire_decrementer); }
    if (g_nextRetrace.time_since_epoch().count() == 0) g_nextRetrace = now + kFrame;
    if (now >= g_nextRetrace) {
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
static void clock_thread() {
    for (;;) {
        auto now = Clock::now();
        auto next = g_nextRetrace.time_since_epoch().count() ? g_nextRetrace : now + kFrame;
        if (g_decArmed && g_decDeadline < next) next = g_decDeadline;
        if (next > now) std::this_thread::sleep_until(std::min(next, now + std::chrono::milliseconds(4)));
        if (Clock::now() >= next) events_kick();
    }
}

static struct InstallTimers {
    InstallTimers() {
        events_set_timer_hook(timer_hook);
        std::thread(clock_thread).detach();
    }
} s_installTimers;
