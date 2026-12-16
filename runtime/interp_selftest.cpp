// interp_selftest.cpp - "galaxy2 --interp-selftest <main.dol>"
//
// Checks the interpreter (interp.cpp) against the translated code: for every
// small game function that calls nothing and has no loops, run it once as
// translated C++ and once through the interpreter, from the same starting
// registers and memory, and check that both leave exactly the same registers
// and the same MEM1 behind. Hardware registers are switched off meanwhile.
#include "ppc.h"
#include "func_table.h"
#include <cstdio>
#include <cstring>
#include <vector>
#include <random>

void interp_call(Ctx* c, uint32_t target);
extern bool g_mmioMuted;   // mmio.cpp

// Only straight-line functions that touch nothing but registers and memory.
extern const uint32_t g_hleAddrs[];   // generated/hle_glue.cpp, ends with 0

static bool suitable(uint32_t start, uint32_t end) {
    for (const uint32_t* h = g_hleAddrs; *h; h++)
        if (*h == start) return false;      // replaced by hand-written code: nothing to compare
    if (end - start > 0x400) return false;
    bool sawBlr = false;
    for (uint32_t pc = start; pc < end; pc += 4) {
        uint32_t ins = ld32(pc), op = ins >> 26, xo = (ins >> 1) & 0x3FF;
        uint32_t spr = ((ins >> 16) & 31) | (((ins >> 11) & 31) << 5);
        if (ins == 0) break;                                   // padding after the function
        if (op == 18 || op == 17 || op == 3) return false;     // b/bl, sc, twi
        if (op == 16) {                                        // bc: forward, no link, no CTR use
            int32_t d = (int16_t)(ins & 0xFFFC);
            if ((ins & 3) || d <= 0 || !((ins >> 21) & 4)) return false;
            continue;
        }
        if (op == 19) {
            if (xo == 16 && !(ins & 1)) { sawBlr = true; continue; }
            if (xo == 16 || xo == 528 || xo == 50) return false;
        }
        if (op == 31) {
            if (xo == 4 || xo == 83 || xo == 146 || xo == 210 || xo == 371) return false;  // tw, msr, sr, mftb
            if (xo == 467 && spr != 8 && spr != 9 && spr != 1 && !(spr >= 912 && spr <= 919)) return false;
        }
    }
    return sawBlr;
}

static void random_ctx(Ctx* c, std::mt19937& rng) {
    std::memset(c, 0, sizeof *c);
    for (int i = 0; i < 32; i++) c->r[i] = 0x81700000u + (rng() & 0x7FFF0u);   // pointers into a scratch area
    c->r[0] = rng() & 0xFF;
    c->r[1] = 0x817F0000u;                                                       // stack
    c->r[5] = rng() & 0xFF; c->r[6] = rng();                                      // a few non-pointer values
    for (int i = 0; i < 32; i++) {
        c->f[i].ps0 = (double)(float)((int)(rng() % 20001) - 10000) / 64.0;
        c->f[i].ps1 = (double)(float)((int)(rng() % 20001) - 10000) / 64.0;
    }
    c->cr = rng(); c->lr = 0x80001234u; c->ctr = rng() & 0xFFFF; c->xer_ca = rng() & 1;
    for (int i = 0; i < 8; i++) c->gqr[i] = 0;
    c->gqr[2] = 0x00040004u; c->gqr[3] = 0x00050005u; c->gqr[4] = 0x00060006u; c->gqr[5] = 0x00070007u;
}

int interp_selftest() {
    const uint32_t MEM1 = 0x01800000u;
    std::vector<uint8_t> base(g_phys, g_phys + MEM1), afterT(MEM1);
    // scratch area full of pointer-like and float-like words
    std::mt19937 rng(1234);
    for (uint32_t a = 0x81700000u; a < 0x817F8000u; a += 4)
    {
        // Every word, read as an address, must land inside MEM1 (which is reset
        // between runs): pointers, small numbers, and floats between 2 and 16
        // (their bit patterns 0x40../0xC0.. map to the start of MEM1).
        uint32_t k = rng() % 3, v;
        if (k == 0) v = 0x81700000u + (rng() & 0x7FFF0u);
        else if (k == 1) v = rng() & 0xFFFF;
        else { float x = 2.0f + (float)(rng() % 1300) / 100.0f; v = f2u((rng() & 1) ? -x : x); }
        st32(a, v);
    }
    std::memcpy(base.data(), g_phys, MEM1);

    g_mmioMuted = true;
    unsigned tested = 0, failed = 0;
    for (unsigned i = 0; i + 1 < g_funcCount; i++) {
        uint32_t a = g_funcTable[i].addr, e = g_funcTable[i + 1].addr;
        if (!suitable(a, e)) continue;
        for (int round = 0; round < 3; round++) {
            Ctx start, t, in;
            random_ctx(&start, rng);
            bool regsOk = false, memOk = false;
            // A wild store can land outside MEM1, which is not reset between runs;
            // the run after it then sees the leftover value. A second try settles it.
            for (int attempt = 0; attempt < 2 && !(regsOk && memOk); attempt++) {
                t = start; in = start;
                g_funcTable[i].fn(&t);
                std::memcpy(afterT.data(), g_phys, MEM1);
                std::memcpy(g_phys, base.data(), MEM1);
                interp_call(&in, a);
                regsOk = std::memcmp(&t, &in, sizeof t) == 0;
                memOk  = std::memcmp(afterT.data(), g_phys, MEM1) == 0;
                std::memcpy(g_phys, base.data(), MEM1);
            }
            if (!regsOk || !memOk) {
                failed++;
                std::fprintf(stderr, "[interp-selftest] MISMATCH in function 0x%08X (%s%s)\n", a,
                             regsOk ? "" : "registers ", memOk ? "" : "memory");
                if (!regsOk) {
                    for (int k = 0; k < 32; k++) if (t.r[k] != in.r[k]) std::fprintf(stderr, "    r%d: translated %08X, interpreted %08X\n", k, t.r[k], in.r[k]);
                    for (int k = 0; k < 32; k++) if (std::memcmp(&t.f[k], &in.f[k], sizeof(PS))) std::fprintf(stderr, "    f%d: translated %g/%g, interpreted %g/%g\n", k, t.f[k].ps0, t.f[k].ps1, in.f[k].ps0, in.f[k].ps1);
                    if (t.cr != in.cr) std::fprintf(stderr, "    cr: %08X vs %08X\n", t.cr, in.cr);
                    if (t.xer_ca != in.xer_ca) std::fprintf(stderr, "    ca: %u vs %u\n", t.xer_ca, in.xer_ca);
                }
                break;
            }
        }
        tested++;
    }
    g_mmioMuted = false;
    std::printf("Interpreter self-test: %u functions compared, %u mismatches.\n", tested, failed);
    return failed ? 1 : 0;
}
