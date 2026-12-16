// gx_fifo.cpp - reads the graphics command stream the game sends to the GPU.
//
// The game writes GPU commands, one byte at a time or in bigger pieces, to a
// special address (the "write-gather pipe", 0xCC008000). Commands are:
//   0x08 CP register load   0x10 XF (transform unit) load   0x61 BP (pixel unit) load
//   0x20-0x38 indexed XF loads   0x40 call display list   0x80-0xBF draw primitives
// This file splits the stream into commands and tracks just enough state to
// know how long each draw command is. It also handles the "tell me when you
// get here" tokens and the "draw done" marker, which raise GPU interrupts the
// game waits for. The renderer (next milestone) plugs in at gx_on_*().
#include "ppc.h"
#include "gx.h"
#include "events.h"
#include "game_symbols.h"
#include <cstdio>
#include <cstdlib>
#include <vector>
#include <atomic>
#include <thread>
#include <functional>
#include <cstring>
#include <deque>
#include <mutex>
#if defined(_M_X64) || defined(__x86_64__)
#include <immintrin.h>
#define CPU_RELAX() _mm_pause()
#else
#define CPU_RELAX() ((void)0)
#endif

GxStats g_gxStats;
static uint32_t g_vcdLo = 0, g_vcdHi = 0;
static uint32_t g_vatA[8], g_vatB[8], g_vatC[8];
static std::vector<uint8_t> g_pending;      // bytes received but not yet a whole command
static bool g_logGx = std::getenv("G2_LOG_GX") != nullptr;

// ---------------------------------------------------------------- vertex size
static int comp_size(uint32_t type) { return type <= 1 ? 1 : type <= 3 ? 2 : 4; }
static int color_size(uint32_t type) { static const int s[8] = {2, 3, 4, 2, 3, 4, 4, 4}; return s[type & 7]; }

int gx_vertex_size(int fmt) {
    uint32_t lo = g_vcdLo, hi = g_vcdHi, a = g_vatA[fmt], b = g_vatB[fmt], cc = g_vatC[fmt];
    int size = 0;
    size += (lo & 1);                                   // position/normal matrix index
    for (int i = 0; i < 8; i++) size += (lo >> (1 + i)) & 1;   // texture matrix indices
    auto attr = [&](uint32_t mode, int direct) { return mode == 0 ? 0 : mode == 1 ? direct : mode == 2 ? 1 : 2; };
    // position
    size += attr((lo >> 9) & 3, ((a & 1) ? 3 : 2) * comp_size((a >> 1) & 7));
    // normal (NBT = 9 values; "index3" = three separate indices)
    {
        uint32_t mode = (lo >> 11) & 3;
        bool nbt = (a >> 9) & 1, idx3 = (a >> 31) & 1;
        if (mode == 1) size += (nbt ? 9 : 3) * comp_size((a >> 10) & 7);
        else if (mode >= 2) size += (nbt && idx3 ? 3 : 1) * (mode == 2 ? 1 : 2);
    }
    size += attr((lo >> 13) & 3, color_size((a >> 14) & 7));    // color 0
    size += attr((lo >> 15) & 3, color_size((a >> 18) & 7));    // color 1
    // texture coordinates 0-7
    uint32_t texCnt[8]  = { (a >> 21) & 1, b & 1, (b >> 9) & 1, (b >> 18) & 1, (b >> 27) & 1, (cc >> 5) & 1, (cc >> 14) & 1, (cc >> 23) & 1 };
    uint32_t texType[8] = { (a >> 22) & 7, (b >> 1) & 7, (b >> 10) & 7, (b >> 19) & 7, (b >> 28) & 7, (cc >> 6) & 7, (cc >> 15) & 7, (cc >> 24) & 7 };
    for (int i = 0; i < 8; i++)
        size += attr((hi >> (2 * i)) & 3, (texCnt[i] ? 2 : 1) * comp_size(texType[i]));
    return size;
}

// ---------------------------------------------------------------- GPU interrupts (PE)
// PE registers: 0xCC00100A interrupt control/status, 0xCC00100E last token.
static std::atomic<uint16_t> g_peCtrl{0}, g_peToken{0};   // the drawing thread sets bits too

static void raise_pe(uint32_t handler) {
    events_post([handler](Ctx* c) {
        uint32_t table = ld32(SYM_InterruptHandlerTable);
        int slot = -1;
        for (int i = 0; table && i < 32; i++) if (ld32(table + 4 * i) == handler) { slot = i; break; }
        if (slot >= 0) call_guest(c, handler, (uint32_t)slot, ld32(0x800000D4));
    });
}
static void bp_write(uint32_t v) {
    uint32_t reg = v >> 24, val = v & 0xFFFFFF;
    g_gxStats.bpWrites++;
    if (reg == 0x45) {                         // "draw done": everything before this has been drawn
        g_gxStats.drawDones++;
        uint16_t c = g_peCtrl.fetch_or(0x8);
        if (c & 0x2) raise_pe(SYM_GXFinishInterruptHandler);
    } else if (reg == 0x47 || reg == 0x48) {   // token (0x48 = token + interrupt)
        g_peToken = (uint16_t)val;
        g_gxStats.tokens++;
        if (reg == 0x48) { uint16_t c = g_peCtrl.fetch_or(0x4); if (c & 0x1) raise_pe(SYM_GXTokenInterruptHandler); }
    }
    gx_on_bp(reg, val);
}
bool gx_pe_read(uint32_t off, uint32_t& v) {
    if (off == 0x0A) { v = g_peCtrl; return true; }
    if (off == 0x0E) { v = g_peToken; return true; }
    return false;
}
bool gx_pe_write(uint32_t off, uint32_t v) {
    if (off == 0x0A) {                         // bits 0-1 enables; bits 2-3 write 1 to clear
        uint16_t old = g_peCtrl.load();
        while (!g_peCtrl.compare_exchange_weak(old, (uint16_t)((old & 0xC & ~v) | (v & 0x3)))) {}
        return true;
    }
    if (off == 0x0E) { g_peToken = (uint16_t)v; return true; }
    return false;
}

// ---------------------------------------------------------------- command parser
static uint32_t rd32(const uint8_t* p) { return (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3]; }
static uint16_t rd16(const uint8_t* p) { return (uint16_t)(p[0] << 8 | p[1]); }

static void parse(const uint8_t* data, size_t len, size_t& used, int depth);

static void cp_write(uint32_t reg, uint32_t v) {
    if (reg == 0x50) g_vcdLo = v;
    else if (reg == 0x60) g_vcdHi = v;
    else if ((reg & 0xF8) == 0x70) g_vatA[reg & 7] = v;
    else if ((reg & 0xF8) == 0x80) g_vatB[reg & 7] = v;
    else if ((reg & 0xF8) == 0x90) g_vatC[reg & 7] = v;
    gx_on_cp(reg, v);
}

// Returns the size of the command at p, or 0 if more bytes are needed.
static size_t command_inner(const uint8_t* p, size_t avail, int depth);
// G2_LOG_GX: remember the last few commands, to show what came before a bad byte
struct RecentCmd { uint8_t bytes[12]; size_t size; int depth; };
static RecentCmd g_recent[8]; static unsigned g_recentPos = 0;
static size_t command(const uint8_t* p, size_t avail, int depth) {
    size_t n = command_inner(p, avail, depth);
    if (g_logGx && n) {
        RecentCmd& r = g_recent[g_recentPos++ & 7];
        r.size = n; r.depth = depth;
        for (int i = 0; i < 12; i++) r.bytes[i] = i < (int)n ? p[i] : 0;
    }
    return n;
}
static void dump_recent() {
    for (unsigned i = 0; i < 8; i++) {
        const RecentCmd& r = g_recent[(g_recentPos + i) & 7];
        if (!r.size) continue;
        std::fprintf(stderr, "[gx]    before: %zu bytes (list depth %d):", r.size, r.depth);
        for (int k = 0; k < 12 && k < (int)r.size; k++) std::fprintf(stderr, " %02X", r.bytes[k]);
        std::fprintf(stderr, "\n");
    }
}
static size_t command_inner(const uint8_t* p, size_t avail, int depth) {
    uint8_t op = p[0];
    switch (op) {
        case 0x00: return 1;                                 // NOP
        case 0x48: return 1;                                 // invalidate vertex cache
        case 0x08: if (avail < 6) return 0; cp_write(p[1], rd32(p + 2)); return 6;
        case 0x10: {
            if (avail < 5) return 0;
            uint32_t h = rd32(p + 1), n = (h >> 16) + 1;
            size_t sz = 5 + 4 * n; if (avail < sz) return 0;
            gx_on_xf(h & 0xFFFF, n, p + 5);
            g_gxStats.xfLoads++;
            return sz;
        }
        case 0x20: case 0x28: case 0x30: case 0x38:          // indexed XF load
            if (avail < 5) return 0; gx_on_xf_indexed(op, rd32(p + 1)); return 5;
        case 0x61: if (avail < 5) return 0; bp_write(rd32(p + 1)); return 5;
        case 0x40: {                                         // call display list in memory
            if (avail < 9) return 0;
            uint32_t addr = rd32(p + 1), size = rd32(p + 5);
            g_gxStats.displayLists++;
            if (depth < 4 && size && size < 0x1000000) {
                std::vector<uint8_t> dl(size);
                for (uint32_t i = 0; i < size; i++) dl[i] = ld8(addr + i);
                size_t used = 0;
                parse(dl.data(), dl.size(), used, depth + 1);
            }
            return 9;
        }
        default:
            if (op >= 0x80 && op < 0xC0) {                   // draw primitive
                if (avail < 3) return 0;
                int fmt = op & 7;
                uint32_t count = rd16(p + 1);
                size_t sz = 3 + (size_t)count * gx_vertex_size(fmt);
                if (avail < sz) return 0;
                g_gxStats.draws++; g_gxStats.vertices += count;
                gx_on_draw(op & 0xF8, fmt, count, p + 3);
                return sz;
            }
            g_gxStats.unknownOps++;
            if (g_logGx && g_gxStats.unknownOps < 20) {
                std::fprintf(stderr, "[gx] unknown command byte 0x%02X skipped (list depth %d, vcd %08X %08X)\n", op, depth, g_vcdLo, g_vcdHi);
                if (g_gxStats.unknownOps == 1) dump_recent();
            }
            return 1;
    }
}

static void parse(const uint8_t* data, size_t len, size_t& used, int depth) {
    while (used < len) {
        size_t n = command(data + used, len - used, depth);
        if (n == 0) return;            // incomplete: wait for more bytes
        used += n;
    }
}

static void consume(const uint8_t* bytes, size_t n) {
    g_pending.insert(g_pending.end(), bytes, bytes + n);
    size_t used = 0;
    parse(g_pending.data(), g_pending.size(), used, 0);
    if (used) g_pending.erase(g_pending.begin(), g_pending.begin() + (ptrdiff_t)used);
}

// ---------------------------------------------------------------- drawing thread
// With the graphics chip renderer, commands go into a ring and a thread of
// their own reads and draws them, so the game and the drawing each get a CPU
// core (like Dolphin's "dual core" mode). The game still waits for "draw done"
// each frame, so the drawing is never more than about a frame behind.
static constexpr size_t kRing = 1u << 24;            // 16 MB
static uint8_t* g_ring = nullptr;
static std::atomic<size_t> g_ringHead{0}, g_ringTail{0};   // head: written by the game; tail: read by drawing
static size_t g_headLocal = 0, g_tailSeen = 0;             // the game's own copies
static bool g_threaded = false;
// Jobs to run on the drawing thread once it has read up to a given ring position.
struct GxMarker { size_t pos; std::function<void()> fn; };
static std::mutex g_markMx;
static std::deque<GxMarker> g_marks;
static std::atomic<bool> g_haveMarks{false};

// Runs the jobs the drawing thread has reached; returns the next job's position (or SIZE_MAX).
static size_t run_markers(size_t t) {
    for (;;) {
        std::function<void()> fn;
        {
            std::lock_guard<std::mutex> lk(g_markMx);
            if (g_marks.empty()) { g_haveMarks = false; return SIZE_MAX; }
            if (g_marks.front().pos > t) return g_marks.front().pos;
            fn = std::move(g_marks.front().fn); g_marks.pop_front();
        }
        fn();
    }
}

static void gx_thread_main(std::function<void()> onStart) {
    if (onStart) onStart();
    static uint8_t chunk[1 << 16];
    int idle = 0;
    for (;;) {
        size_t t = g_ringTail.load(std::memory_order_relaxed), h = g_ringHead.load(std::memory_order_acquire);
        size_t nextMark = g_haveMarks.load(std::memory_order_acquire) ? run_markers(t) : SIZE_MAX;
        if (nextMark != SIZE_MAX && nextMark < h) h = nextMark;   // stop at the next job
        if (h == t) {
            if (++idle < 4000) CPU_RELAX();
            else if (idle < 8000) std::this_thread::yield();
            else std::this_thread::sleep_for(std::chrono::microseconds(100));
            continue;
        }
        idle = 0;
        size_t n = std::min(h - t, sizeof chunk);
        for (size_t i = 0; i < n;) {                      // the ring may wrap
            size_t at = (t + i) & (kRing - 1), run = std::min(n - i, kRing - at);
            std::memcpy(chunk + i, g_ring + at, run); i += run;
        }
        g_ringTail.store(t + n, std::memory_order_release);
        GxTimer timer(g_gxStats.nsFifo);
        consume(chunk, n);
    }
}

bool gx_thread_start(std::function<void()> onStart) {
    if (const char* e = std::getenv("G2_GX_THREAD")) if (e[0] == '0') return false;
    g_ring = new uint8_t[kRing];
    g_threaded = true;
    std::thread(gx_thread_main, std::move(onStart)).detach();
    std::fprintf(stderr, "[gx] drawing on its own thread\n");
    return true;
}
bool gx_threaded() { return g_threaded; }

void gx_after_commands(std::function<void()> fn) {
    if (!g_threaded) { fn(); return; }
    std::lock_guard<std::mutex> lk(g_markMx);
    g_marks.push_back({g_headLocal, std::move(fn)});
    g_haveMarks.store(true, std::memory_order_release);
}

static inline void ring_put(uint8_t b) {
    if (g_headLocal - g_tailSeen >= kRing - 64) {        // full: wait for the drawing thread
        while ((g_tailSeen = g_ringTail.load(std::memory_order_acquire)), g_headLocal - g_tailSeen >= kRing - 64) CPU_RELAX();
    }
    g_ring[g_headLocal & (kRing - 1)] = b;
    g_headLocal++;
}

void gx_fifo_write(uint32_t v, int size) {
    g_gxStats.bytes += size;
    if (g_threaded) {
        for (int i = size - 1; i >= 0; i--) ring_put((uint8_t)(v >> (8 * i)));
        g_ringHead.store(g_headLocal, std::memory_order_release);
        return;
    }
    GxTimer timer(g_gxStats.nsFifo);
    uint8_t b[4]; for (int i = 0; i < size; i++) b[i] = (uint8_t)(v >> (8 * (size - 1 - i)));
    consume(b, (size_t)size);
}


// For the "every thread is waiting" report: what is stuck in the command reader.
void gx_fifo_debug() {
    std::fprintf(stderr, "[gx] %zu command bytes waiting to be completed", g_pending.size());
    for (size_t i = 0; i < g_pending.size() && i < 24; i++) std::fprintf(stderr, " %02X", g_pending[i]);
    if (!g_pending.empty() && g_pending[0] >= 0x80 && g_pending[0] < 0xC0 && g_pending.size() >= 3)
        std::fprintf(stderr, " (draw: %u vertices of %d bytes)", (unsigned)rd16(&g_pending[1]), gx_vertex_size(g_pending[0] & 7));
    std::fprintf(stderr, "; PE control %04X\n", (unsigned)g_peCtrl.load());
}
