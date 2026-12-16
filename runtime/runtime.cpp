// runtime.cpp - the parts of the Wii that the translated code calls into.
//
// Milestone 1 status: CPU-side helpers are real; hardware (graphics, audio,
// disc, controllers, threads) is still a stub that reports what was asked.
#include "ppc.h"
#include "func_table.h"
#include <cstdio>
#include <cstring>
#include <string>
#include <cstdlib>
#include <chrono>
#include <algorithm>

uint8_t* g_phys = nullptr;
uint8_t  g_lockedCache[0x4000];

static GuestFn find_fn(uint32_t addr) {
    const FuncEntry* end = g_funcTable + g_funcCount;
    const FuncEntry* it = std::lower_bound(g_funcTable, end, addr,
        [](const FuncEntry& e, uint32_t a) { return e.addr < a; });
    return (it != end && it->addr == addr) ? it->fn : nullptr;
}

GuestFn find_guest_fn(uint32_t addr) { return find_fn(addr); }
void interp_call(Ctx* c, uint32_t target);   // interp.cpp

// A jump through a register (function pointer, virtual call, return address).
// Code that was translated ahead of time runs directly; anything else (code the
// game loads while running, like the Home Button menu module) is interpreted.
void call_indirect(Ctx* c, uint32_t target) {
    if (GuestFn f = find_fn(target)) { f(c); return; }
    interp_call(c, target);
}

void unimpl(Ctx*, uint32_t pc, uint32_t ins) {
    std::fprintf(stderr, "[runtime] unknown instruction 0x%08X at 0x%08X\n", ins, pc);
    std::abort();
}

// "sc" is only used as a memory barrier after cache flushes (DCFlushRange, PPCSync): nothing to do.
void sys_call(Ctx*, uint32_t pc) {
    static int shown = 0;
    if (shown < 2) { shown++; std::fprintf(stderr, "[runtime] sc at 0x%08X (barrier, ignored)\n", pc); }
}
void rfi_(Ctx*) { std::fprintf(stderr, "[runtime] rfi (ignored)\n"); }

void trap_(Ctx*, uint32_t pc, uint32_t to, uint32_t a, uint32_t b) {
    int32_t sa = (int32_t)a, sb = (int32_t)b;
    bool hit = ((to & 16) && sa < sb) || ((to & 8) && sa > sb) || ((to & 4) && a == b) ||
               ((to & 2) && a < b) || ((to & 1) && a > b);
    if (hit) { std::fprintf(stderr, "[runtime] trap at 0x%08X\n", pc); std::abort(); }
}

int64_t g_pausedNs = 0;   // time spent paused under the PC menu (timers.cpp): the game's clock skips it
uint32_t mftb_(Ctx*, int upper) {
    // Wii time base ticks at 60.75 MHz (bus clock / 4).
    using namespace std::chrono;
    static const auto t0 = steady_clock::now();
    uint64_t ns = (uint64_t)(duration_cast<nanoseconds>(steady_clock::now() - t0).count() - g_pausedNs);
    uint64_t tb = ns * 6075 / 100000;
    return upper ? (uint32_t)(tb >> 32) : (uint32_t)tb;
}

void timers_set_decrementer(uint32_t ticks);   // timers.cpp
void mtspr_hook(Ctx* c, int spr, uint32_t v) {
    c->spr[spr & 1023] = v;
    if (spr == 22) timers_set_decrementer(v);       // DEC: the OS alarm timer
    // TODO (milestone 3): HID2 locked-cache enable, DMA_U/DMA_L transfers (922/923),
    // WPAR (921) write-gather pipe -> graphics command stream.
}

void dcbz_(uint32_t ea) { std::memset(M(ea & ~31u), 0, 32); }

uint32_t fctiw_(Ctx*, double v, bool truncate) {
    if (std::isnan(v)) return 0x80000000u;
    double r = truncate ? std::trunc(v) : std::nearbyint(v);
    if (r >  2147483647.0) return 0x7FFFFFFFu;
    if (r < -2147483648.0) return 0x80000000u;
    return (uint32_t)(int32_t)r;
}

// ---------------------------------------------------------------- paired-single quantization
static double dequant(uint32_t raw, int type, int scale) {
    double s = std::ldexp(1.0, -scale);
    switch (type) {
        case 4: return (uint8_t)raw * s;
        case 5: return (uint16_t)raw * s;
        case 6: return (int8_t)raw * s;
        case 7: return (int16_t)raw * s;
        default: return u2f(raw);
    }
}
static int qsize(int type) { return type == 4 || type == 6 ? 1 : type == 5 || type == 7 ? 2 : 4; }
static int sscale(uint32_t v) { return (int)((v & 0x20) ? (int)v - 64 : (int)v); }

void psq_load(Ctx* c, uint32_t ea, int w, int i, PS* out) {
    uint32_t g = c->gqr[i];
    int type = (g >> 16) & 7, scale = sscale((g >> 24) & 0x3F), n = qsize(type);
    auto rd = [&](uint32_t a) -> uint32_t { return n == 1 ? ld8(a) : n == 2 ? ld16(a) : ld32(a); };
    out->ps0 = dequant(rd(ea), type, scale);
    out->ps1 = w ? 1.0 : dequant(rd(ea + n), type, scale);
}

static uint32_t quant(double v, int type, int scale) {
    double x = v * std::ldexp(1.0, scale);
    auto clamp = [](double a, double lo, double hi) { return a < lo ? lo : a > hi ? hi : a; };
    switch (type) {
        case 4: return (uint32_t)(uint8_t)clamp(x, 0, 255);
        case 5: return (uint32_t)(uint16_t)clamp(x, 0, 65535);
        case 6: return (uint32_t)(uint8_t)(int8_t)clamp(x, -128, 127);
        case 7: return (uint32_t)(uint16_t)(int16_t)clamp(x, -32768, 32767);
        default: return f2u((float)v);
    }
}

void psq_store(Ctx* c, uint32_t ea, int w, int i, const PS* in) {
    uint32_t g = c->gqr[i];
    int type = g & 7, scale = sscale((g >> 8) & 0x3F), n = qsize(type);
    auto wr = [&](uint32_t a, uint32_t v) { if (n == 1) st8(a, (uint8_t)v); else if (n == 2) st16(a, (uint16_t)v); else st32(a, v); };
    wr(ea, quant(in->ps0, type, scale));
    if (!w) wr(ea + n, quant(in->ps1, type, scale));
}

// ---------------------------------------------------------------- tracing (config/SB4E01/trace.txt)
// G2_TRACE_FAILS=1: print a traced call only when it returns 0 (e.g. a failed allocation).
#include <vector>
static thread_local int g_traceDepth = 0;
static bool g_traceFailsOnly = std::getenv("G2_TRACE_FAILS") != nullptr;
struct TraceFrame { uint32_t a[4], lr; };
static std::vector<TraceFrame> g_traceStack;
// G2_TRACE_ONCE=1: print each traced function only the first time it runs
// (with the game frame), e.g. to see which screens/states the game goes through.
#include <unordered_set>
#include "input.h"
static bool g_traceOnce = std::getenv("G2_TRACE_ONCE") != nullptr;
static thread_local std::vector<uint32_t> g_traceR4;   // r4 at entry: often where a result is written
void trace_enter(uint32_t addr, const char* name, Ctx* c) {
    if (g_traceOnce) {
        static std::unordered_set<uint32_t> seen;
        if (seen.insert(addr).second)
            std::fprintf(stderr, "[trace] frame %llu: first call of %s\n", (unsigned long long)input_frame_count(), name);
        return;
    }
    if (g_traceFailsOnly) { g_traceStack.push_back({{c->r[3], c->r[4], c->r[5], c->r[6]}, c->lr}); return; }
    std::fprintf(stderr, "[trace]%*s> %s(%08X, %08X, %08X, %08X) from %08X", g_traceDepth * 2, "", name,
                 c->r[3], c->r[4], c->r[5], c->r[6], c->lr);
    static bool stack = std::getenv("G2_TRACE_STACK") != nullptr;   // also print who called the caller
    if (stack) {
        uint32_t sp = c->r[1];
        for (int i = 0; i < 8 && sp >= 0x80000000u && sp < 0x81800000u; i++) {
            sp = ld32(sp);
            if (sp < 0x80000000u || sp >= 0x81800000u) break;
            std::fprintf(stderr, " %08X", ld32(sp + 4));
        }
    }
    // frame number; f1/f2; and, when r4 points into memory, the three floats there (often a vector argument)
    std::fprintf(stderr, " | frame %llu f1 %g f2 %g", (unsigned long long)input_frame_count(), c->f[1].ps0, c->f[2].ps0);
    if (c->r[4] >= 0x80000000u && c->r[4] < 0x817FFFF0u) {
        uint32_t a = c->r[4];
        float v[3]; for (int i = 0; i < 3; i++) { uint32_t u = ld32(a + 4 * i); std::memcpy(&v[i], &u, 4); }
        std::fprintf(stderr, " [r4] %g %g %g", v[0], v[1], v[2]);
    }
    {   // G2_TRACE_PEEK=6B0,1AC: also print the 32-bit values at r3 + each offset (fields of the object)
        static std::vector<uint32_t> peek; static bool init = false;
        if (!init) { init = true; if (const char* p = std::getenv("G2_TRACE_PEEK")) { std::string s = p; size_t q = 0;
            while (q < s.size()) { size_t e = s.find(',', q); if (e == std::string::npos) e = s.size(); peek.push_back((uint32_t)std::strtoul(s.substr(q, e - q).c_str(), nullptr, 16)); q = e + 1; } } }
        if (c->r[3] >= 0x80000000u && c->r[3] < 0x817F0000u)
            for (uint32_t o : peek) std::fprintf(stderr, " [r3+%X]=%X", o, ld32(c->r[3] + o));
    }
    std::fprintf(stderr, "\n");
    g_traceR4.push_back(c->r[4]);
    g_traceDepth++;
}
void trace_exit(uint32_t addr, const char* name, Ctx* c) {
    (void)addr;
    if (g_traceOnce) return;
    if (g_traceFailsOnly) {
        if (g_traceStack.empty()) return;
        TraceFrame t = g_traceStack.back(); g_traceStack.pop_back();
        if (c->r[3] == 0)
            std::fprintf(stderr, "[trace] %s(%08X, %08X, %08X, %08X) from %08X returned 0\n", name, t.a[0], t.a[1], t.a[2], t.a[3], t.lr);
        return;
    }
    g_traceDepth--;
    // result: r3, f1, and the three floats at the r4 the call was given (an output vector, if it had one)
    uint32_t r4 = 0; if (!g_traceR4.empty()) { r4 = g_traceR4.back(); g_traceR4.pop_back(); }
    std::fprintf(stderr, "[trace]%*s< %s = %08X f1 %g", g_traceDepth * 2, "", name, c->r[3], c->f[1].ps0);
    if (r4 >= 0x80000000u && r4 < 0x817FFFF0u) {
        float v[3]; for (int i = 0; i < 3; i++) { uint32_t u = ld32(r4 + 4 * i); std::memcpy(&v[i], &u, 4); }
        std::fprintf(stderr, " [r4 after] %g %g %g", v[0], v[1], v[2]);
    }
    std::fprintf(stderr, "\n");
}
