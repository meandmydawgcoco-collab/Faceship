// mmio.cpp - pretend Wii hardware registers.
//
// The game controls the Wii's chips by reading and writing addresses in
// 0xCC000000-0xCDFFFFFF. By default each register simply remembers the last
// value written. The blocks below give specific registers the behaviour the
// game waits for (transfers that finish, a video beam that moves, ...).
#include "ppc.h"
#include "mmio.h"
#include "gx.h"
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <unordered_set>
#include <chrono>

static uint8_t g_regs[0x10000];          // backing store for 0xCC00xxxx
static uint8_t g_regsWii[0x10000];       // backing store for 0xCD00xxxx (Hollywood)
static bool    g_logMmio = std::getenv("G2_LOG_MMIO") != nullptr;
GxFifoStats    g_gxFifo;

static uint8_t* reg_ptr(uint32_t a) {
    return ((a >> 24) == 0xCD ? g_regsWii : g_regs) + (a & 0xFFFF);
}
static uint32_t raw_read(uint32_t a, int size) {
    uint8_t* p = reg_ptr(a);
    if (size == 1) return p[0];
    if (size == 2) return (uint32_t)(p[0] << 8 | p[1]);
    return (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3];
}
static void raw_write(uint32_t a, uint32_t v, int size) {
    uint8_t* p = reg_ptr(a);
    if (size == 1) { p[0] = (uint8_t)v; return; }
    if (size == 2) { p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v; return; }
    p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v;
}
uint32_t mmio_peek32(uint32_t a) { return raw_read(a, 4); }
void     mmio_poke32(uint32_t a, uint32_t v) { raw_write(a, v, 4); }

static void log_once(const char* what, uint32_t a, uint32_t v, int size) {
    if (!g_logMmio) return;
    static std::unordered_set<uint64_t> seen;
    uint64_t key = ((uint64_t)a << 8) | (what[0] == 'W' ? 1 : 0);
    if (seen.insert(key).second)
        std::fprintf(stderr, "[mmio] %s%d 0x%08X = 0x%08X\n", what, size * 8, a, v);
}

// ---------------------------------------------------------------- EXI (memory cards, RTC/SRAM)
// Three channels at 0xCD006800, 0x14 bytes each: CSR, MAR, LENGTH, CR, DATA.
// Nothing is plugged in except the RTC/SRAM chip on channel 0 device 1; every
// transfer completes instantly.
static bool exi_write(uint32_t off, uint32_t v) {
    if (off >= 0x3C) return false;
    int ch = off / 0x14, reg = off % 0x14;
    uint32_t base = 0xCD006800 + ch * 0x14;
    if (reg == 0x00) {                                   // CSR: write 1 to clear interrupt bits
        const uint32_t STATUS = 0x80Au;                   // EXIINT, TCINT, EXTINT: write 1 to clear
        uint32_t old = raw_read(base, 4);
        uint32_t nv = (old & STATUS & ~v) | (v & ~STATUS & 0x27F5u);
        if (ch == 0) nv |= 0x1000u;                       // EXT: something is attached (RTC/SRAM)
        raw_write(base, nv, 4);
        return true;
    }
    if (reg == 0x0C) {                                   // CR: start a transfer
        if (v & 1) {
            // immediate mode read returns 0 (no device answers); DMA leaves memory as is
            if (!(v & 2) && ((v >> 2) & 3) == 0) raw_write(base + 0x10, 0, 4);
            raw_write(base + 0x0C, v & ~1u, 4);            // TSTART cleared: transfer done
            raw_write(base, raw_read(base, 4) | 0x8u, 4);  // TCINT set
        } else raw_write(base + 0x0C, v, 4);
        return true;
    }
    return false;
}

// ---------------------------------------------------------------- VI (video)
// The game waits for the beam to reach certain lines; make the line counter move.
static uint32_t vi_read(uint32_t off, int size, bool& handled) {
    handled = false;
    if (off == 0x2C || off == 0x2E) {                    // VCT / HCT current position
        static uint32_t line = 0;
        line = (line + 1) % 525;
        handled = true;
        return off == 0x2C ? line + 1 : 1;
    }
    return 0;
}

// ---------------------------------------------------------------- DSP
static uint32_t dsp_read(uint32_t off, int size, bool& handled) {
    handled = false;
    if (off == 0x0A) {                                   // DSP control: reset/init bits clear immediately
        handled = true;
        return raw_read(0xCC00500A, 2) & ~0x0801u;
    }
    if (off == 0x04 || off == 0x00) {                    // CPU->DSP mailbox high: never "full"
        handled = true;
        return raw_read(0xCC005000 + off, size) & 0x7FFFu;
    }
    return 0;
}

// ---------------------------------------------------------------- AI (audio interface)
// The sample counter (AISCNT) counts samples played at 48 kHz; the audio
// library times itself against it.
static uint32_t ai_read(uint32_t off, int size, bool& handled) {
    handled = false;
    if (off == 0x08) {
        using namespace std::chrono;
        static const auto t0 = steady_clock::now();
        uint64_t ns = (uint64_t)duration_cast<nanoseconds>(steady_clock::now() - t0).count();
        handled = true;
        return (uint32_t)(ns * 48 / 1000000);
    }
    (void)size; return 0;
}

// ---------------------------------------------------------------- CPU FIFO
// Normally the write-gather pipe feeds the GPU directly ("linked": bit 0x10 of
// the command processor control register 0xCC000002). While the game records a
// display list (GXBeginDisplayList) the pipe is pointed at a buffer in memory
// instead: every 32 bytes are written to the address in the processor
// interface's FIFO write pointer (0xCC003014), which then moves on, wrapping
// from the FIFO end (0xCC003010) back to its base (0xCC00300C) and setting the
// wrap bit (0x20000000). GXEndDisplayList reads the pointer to get the size.
static uint8_t g_gather[32];
static int g_gatherCount = 0;
uint64_t g_displayListBytes = 0;

static bool fifo_linked() { return (raw_read(0xCC000002, 2) & 0x10) != 0; }

static void gather_burst() {
    uint32_t wp = raw_read(0xCC003014, 4), wrap = wp & 0x20000000u, addr = wp & 0x1FFFFFE0u;
    std::memcpy(M(addr), g_gather, 32);
    addr += 32;
    uint32_t end = raw_read(0xCC003010, 4) & 0x1FFFFFE0u, base = raw_read(0xCC00300C, 4) & 0x1FFFFFE0u;
    if (end && addr > end) { addr = base; wrap = 0x20000000u; }
    raw_write(0xCC003014, addr | wrap, 4);
    g_gatherCount = 0;
    g_displayListBytes += 32;
}

static void wgp_write(uint32_t v, int size) {
    if (fifo_linked()) {
        if (g_gatherCount) {             // bytes left in the pipe from recording: they go to the GPU now
            for (int i = 0; i < g_gatherCount; i++) gx_fifo_write(g_gather[i], 1);
            g_gatherCount = 0;
        }
        gx_fifo_write(v, size);
        return;
    }
    for (int i = size - 1; i >= 0; i--) {
        g_gather[g_gatherCount++] = (uint8_t)(v >> (8 * i));
        if (g_gatherCount == 32) gather_burst();
    }
}

// ---------------------------------------------------------------- dispatch
bool g_mmioMuted = false;   // interpreter self-test: hardware registers switched off

uint32_t mmio_read(uint32_t a, int size) {
    if (g_mmioMuted) return 0;
    uint32_t off = a & 0xFFFF;
    bool handled = false; uint32_t v = 0;
    if ((a & 0xFFFFFF00u) == 0xCC001000u) { uint32_t pv; if (gx_pe_read(off & 0xFF, pv)) { log_once("R", a, pv, size); return pv; } }
    switch (off & 0xFC00) {
        case 0x2000: v = vi_read(off & 0x3FF, size, handled); break;
        case 0x5000: v = dsp_read(off & 0x3FF, size, handled); break;
        case 0x6C00: v = ai_read(off & 0x3FF, size, handled); break;
    }
    if (!handled) v = raw_read(a, size);
    log_once("R", a, v, size);
    return v;
}

void mmio_write(uint32_t a, uint32_t v, int size) {
    if (g_mmioMuted) return;
    uint32_t off = a & 0xFFFF;
    log_once("W", a, v, size);
    if ((a & 0xFFFFFFE0u) == 0xCC008000u) {              // write-gather pipe: graphics commands
        g_gxFifo.bytes += size;
        wgp_write(v, size);
        return;
    }
    if ((a & 0xFFFFFF00u) == 0xCC001000u && gx_pe_write(off & 0xFF, v)) return;   // GPU pixel engine
    if ((off & 0xFF00) == 0x6800 && size == 4 && exi_write(off & 0xFF, v)) return;
    raw_write(a, v, size);
}

void mmio_write64(uint32_t a, uint64_t v) {
    mmio_write(a, (uint32_t)(v >> 32), 4);
    mmio_write(a + 4, (uint32_t)v, 4);
}
