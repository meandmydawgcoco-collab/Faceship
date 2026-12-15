// interp.cpp - runs guest PowerPC code that was not translated ahead of time.
//
// Almost all of the game is in main.dol and was turned into C++ by
// tools/recomp.py. A few pieces of code only appear while the game runs: the
// Home Button menu module (ModuleData/HomeButtonMenuWrapperRSO.rso) is loaded
// into memory, fixed up by the game's own RSO linker, and then called through
// function pointers. call_indirect() sends any address it does not know here.
//
// This is a plain one-instruction-at-a-time interpreter. Every instruction
// does exactly what the C++ written by recomp.py does for it (same helpers from
// ppc.h), so translated and interpreted code behave the same.
//
// Calls: "bl x" where x is a translated function calls that function; anything
// else is interpreted recursively. "blr" returns to whoever called us. A jump
// ("b", "bctr") to a translated function is a tail call: run it, then return.
#include "ppc.h"
#include <cstdio>
#include <cstdlib>

GuestFn find_guest_fn(uint32_t addr);   // runtime.cpp

static inline int32_t sext16(uint32_t v) { return (int32_t)(int16_t)(v & 0xFFFF); }
static inline int32_t sext(uint32_t v, int bits) { uint32_t m = 1u << (bits - 1); return (int32_t)((v & (m - 1)) - (v & m)); }

static uint32_t mask32(uint32_t mb, uint32_t me) {
    uint32_t m = 0, i = mb;
    for (;;) { m |= 1u << (31 - i); if (i == me) break; i = (i + 1) & 31; }
    return m;
}

static inline bool branch_ok(Ctx* c, uint32_t bo, uint32_t bi) {
    bool ok = true;
    if (!(bo & 4)) { c->ctr--; ok = (bo & 2) ? (c->ctr == 0) : (c->ctr != 0); }
    if (!(bo & 16)) ok = ok && (crbit(c, bi) == ((bo >> 3) & 1));
    return ok;
}

static uint32_t crf_mask(uint32_t fm) {
    uint32_t m = 0;
    for (int i = 0; i < 8; i++) if (fm & (0x80u >> i)) m |= 0xFu << (28 - 4 * i);
    return m;
}

static bool guest_ram(uint32_t a) {
    uint32_t p = a & 0x1FFFFFFF, top = a >> 28;
    if ((a & 3) || (top != 0x8 && top != 0x9)) return false;
    return p < 0x01800000u || (p >= 0x10000000u && p < 0x14000000u);   // MEM1 24 MB, MEM2 64 MB
}

void interp_call(Ctx* c, uint32_t target);

// a call from interpreted code
static inline void do_call(Ctx* c, uint32_t t) {
    if (GuestFn f = find_guest_fn(t)) f(c); else interp_call(c, t);
}

[[noreturn]] static void bad(uint32_t pc, uint32_t ins) {
    std::fprintf(stderr, "[interp] unknown instruction 0x%08X at 0x%08X\n", ins, pc);
    std::fflush(stderr);
    std::abort();
}

void interp_call(Ctx* c, uint32_t entry) {
    if (!guest_ram(entry)) {
        std::fprintf(stderr, "[runtime] jump to 0x%08X, which is not the start of a known function or valid memory\n", entry);
        std::fflush(stderr);
        std::abort();
    }
    static int shown = 0;
    if (shown < 16) { shown++; std::fprintf(stderr, "[interp] running loaded code at 0x%08X (called from 0x%08X)\n", entry, c->lr); }

    uint32_t pc = entry;
    for (;;) {
        const uint32_t ins = ld32(pc);
        const uint32_t op = ins >> 26;
        const uint32_t D = (ins >> 21) & 31, A = (ins >> 16) & 31, B = (ins >> 11) & 31, C = (ins >> 6) & 31;
        const uint32_t rc = ins & 1;
        const int32_t simm = sext16(ins);
        const uint32_t uimm = ins & 0xFFFF;
        uint32_t* r = c->r;
        PS* f = c->f;
        const uint32_t ra0 = A ? r[A] : 0u;
        uint32_t next = pc + 4;

        // jump inside interpreted code (or a tail call to translated code)
        // returns true when this frame is finished
        auto jump = [&](uint32_t t) -> bool {
            if (GuestFn fn = find_guest_fn(t)) { fn(c); return true; }
            if (t <= pc && UNLIKELY(g_irqPending)) irq_poll(c);
            next = t;
            return false;
        };

        switch (op) {
        case 14: r[D] = ra0 + (uint32_t)simm; break;                                   // addi
        case 15: r[D] = ra0 + ((uint32_t)simm << 16); break;                           // addis
        case 24: r[A] = r[D] | uimm; break;                                            // ori
        case 25: r[A] = r[D] | (uimm << 16); break;
        case 26: r[A] = r[D] ^ uimm; break;
        case 27: r[A] = r[D] ^ (uimm << 16); break;
        case 28: r[A] = r[D] & uimm; rc0(c, r[A]); break;                             // andi.
        case 29: r[A] = r[D] & (uimm << 16); rc0(c, r[A]); break;
        case 7:  r[D] = (uint32_t)((int32_t)r[A] * simm); break;                       // mulli
        case 8: { uint64_t t = (uint64_t)(uint32_t)~r[A] + (uint32_t)simm + 1; c->xer_ca = (uint32_t)(t >> 32); r[D] = (uint32_t)t; break; }
        case 12: case 13: {
            uint64_t t = (uint64_t)r[A] + (uint32_t)simm; c->xer_ca = (uint32_t)(t >> 32); r[D] = (uint32_t)t;
            if (op == 13) rc0(c, r[D]);
            break; }
        case 10: set_crf(c, D >> 2, cmp_u(r[A], uimm, c->xer_so)); break;
        case 11: set_crf(c, D >> 2, cmp_s((int32_t)r[A], simm, c->xer_so)); break;
        case 20: case 21: case 23: {
            uint32_t m = mask32((ins >> 6) & 31, (ins >> 1) & 31);
            uint32_t amt = op == 23 ? (r[B] & 31) : B;
            if (op == 20) r[A] = (rotl32(r[D], amt) & m) | (r[A] & ~m);
            else          r[A] = rotl32(r[D], amt) & m;
            if (rc) rc0(c, r[A]);
            break; }
        case 18: {                                                                     // b / bl
            uint32_t t = (uint32_t)sext(ins & 0x03FFFFFC, 26) + ((ins & 2) ? 0 : pc);
            if (ins & 1) { c->lr = pc + 4; do_call(c, t); break; }
            if (jump(t)) return;
            break; }
        case 16: {                                                                     // bc
            uint32_t t = (uint32_t)sext(ins & 0xFFFC, 16) + ((ins & 2) ? 0 : pc);
            if (branch_ok(c, D, A)) {
                if (ins & 1) { c->lr = pc + 4; do_call(c, t); break; }
                if (jump(t)) return;
            }
            break; }
        case 17: sys_call(c, pc); break;
        case 3:  trap_(c, pc, D, r[A], (uint32_t)simm); break;

        case 19: {
            uint32_t xo = (ins >> 1) & 0x3FF;
            if (xo == 16) {                                                            // bclr
                if (branch_ok(c, D, A)) {
                    if (rc) { uint32_t t = c->lr; c->lr = pc + 4; do_call(c, t); break; }
                    return;
                }
                break;
            }
            if (xo == 528) {                                                           // bcctr
                if (branch_ok(c, D | 4, A)) {
                    if (rc) { c->lr = pc + 4; do_call(c, c->ctr); break; }
                    if (jump(c->ctr)) return;
                }
                break;
            }
            uint32_t a = crbit(c, A), b = crbit(c, B), v;
            switch (xo) {
            case 257: v = a & b; break;   case 129: v = a & ~b; break;  case 289: v = ~(a ^ b); break;
            case 225: v = ~(a & b); break; case 33: v = ~(a | b); break; case 449: v = a | b; break;
            case 417: v = a | ~b; break;  case 193: v = a ^ b; break;
            case 0:   set_crf(c, D >> 2, get_crf(c, A >> 2)); goto done;               // mcrf
            case 150: goto done;                                                       // isync
            case 50:  rfi_(c); return;
            default: bad(pc, ins);
            }
            set_crbit(c, D, v & 1);
            break; }

        case 31: {
            uint32_t xo = (ins >> 1) & 0x3FF, xo9 = xo & 0x1FF;
            uint32_t ea = ra0 + r[B];
            uint64_t t;
            switch (xo9) {   // arithmetic (overflow-enable bit ignored)
            case 266: r[D] = r[A] + r[B]; if (rc) rc0(c, r[D]); goto done;
            case 40:  r[D] = r[B] - r[A]; if (rc) rc0(c, r[D]); goto done;
            case 235: r[D] = (uint32_t)((int32_t)r[A] * (int32_t)r[B]); if (rc) rc0(c, r[D]); goto done;
            case 75:  r[D] = (uint32_t)(((int64_t)(int32_t)r[A] * (int32_t)r[B]) >> 32); if (rc) rc0(c, r[D]); goto done;
            case 11:  r[D] = (uint32_t)(((uint64_t)r[A] * r[B]) >> 32); if (rc) rc0(c, r[D]); goto done;
            case 491: r[D] = divw_(r[A], r[B]); if (rc) rc0(c, r[D]); goto done;
            case 459: r[D] = divwu_(r[A], r[B]); if (rc) rc0(c, r[D]); goto done;
            case 104: r[D] = (uint32_t)(-(int32_t)r[A]); if (rc) rc0(c, r[D]); goto done;
            case 10:  t = (uint64_t)r[A] + r[B]; goto carry;
            case 8:   t = (uint64_t)(uint32_t)~r[A] + r[B] + 1; goto carry;
            case 138: t = (uint64_t)r[A] + r[B] + c->xer_ca; goto carry;
            case 136: t = (uint64_t)(uint32_t)~r[A] + r[B] + c->xer_ca; goto carry;
            case 202: t = (uint64_t)r[A] + c->xer_ca; goto carry;
            case 200: t = (uint64_t)(uint32_t)~r[A] + c->xer_ca; goto carry;
            case 234: t = (uint64_t)r[A] + c->xer_ca + 0xFFFFFFFFu; goto carry;
            case 232: t = (uint64_t)(uint32_t)~r[A] + c->xer_ca + 0xFFFFFFFFu; goto carry;
            default: break;
            }
            switch (xo) {
            // logic
            case 28:  r[A] = r[D] & r[B]; goto logic;
            case 60:  r[A] = r[D] & ~r[B]; goto logic;
            case 444: r[A] = r[D] | r[B]; goto logic;
            case 412: r[A] = r[D] | ~r[B]; goto logic;
            case 316: r[A] = r[D] ^ r[B]; goto logic;
            case 476: r[A] = ~(r[D] & r[B]); goto logic;
            case 124: r[A] = ~(r[D] | r[B]); goto logic;
            case 284: r[A] = ~(r[D] ^ r[B]); goto logic;
            case 24:  r[A] = (r[B] & 32) ? 0u : (r[D] << (r[B] & 31)); goto logic;
            case 536: r[A] = (r[B] & 32) ? 0u : (r[D] >> (r[B] & 31)); goto logic;
            case 792: r[A] = sraw_(c, r[D], r[B]); goto logic;
            case 824: r[A] = sraw_(c, r[D], B); goto logic;
            case 26:  r[A] = cntlz32(r[D]); goto logic;
            case 922: r[A] = (uint32_t)(int32_t)(int16_t)r[D]; goto logic;
            case 954: r[A] = (uint32_t)(int32_t)(int8_t)r[D]; goto logic;
            case 0:   set_crf(c, D >> 2, cmp_s((int32_t)r[A], (int32_t)r[B], c->xer_so)); goto done;
            case 32:  set_crf(c, D >> 2, cmp_u(r[A], r[B], c->xer_so)); goto done;
            // indexed loads / stores
            case 23: case 20: r[D] = ld32(ea); goto done;
            case 87:  r[D] = ld8(ea); goto done;
            case 279: r[D] = ld16(ea); goto done;
            case 343: r[D] = (uint32_t)(int32_t)(int16_t)ld16(ea); goto done;
            case 534: r[D] = ld32le(ea); goto done;
            case 790: r[D] = ld16le(ea); goto done;
            case 55:  r[D] = ld32(ea); r[A] = ea; goto done;
            case 119: r[D] = ld8(ea); r[A] = ea; goto done;
            case 311: r[D] = ld16(ea); r[A] = ea; goto done;
            case 375: r[D] = (uint32_t)(int32_t)(int16_t)ld16(ea); r[A] = ea; goto done;
            case 151: st32(ea, r[D]); goto done;
            case 215: st8(ea, (uint8_t)r[D]); goto done;
            case 407: st16(ea, (uint16_t)r[D]); goto done;
            case 662: st32le(ea, r[D]); goto done;
            case 918: st16le(ea, (uint16_t)r[D]); goto done;
            case 183: st32(ea, r[D]); r[A] = ea; goto done;
            case 247: st8(ea, (uint8_t)r[D]); r[A] = ea; goto done;
            case 439: st16(ea, (uint16_t)r[D]); r[A] = ea; goto done;
            case 150: st32(ea, r[D]); set_crf(c, 0, 2 | c->xer_so); goto done;        // stwcx.
            case 535: case 567: { double v = u2f(ld32(ea)); f[D].ps0 = v; f[D].ps1 = v; if (xo == 567) r[A] = ea; goto done; }
            case 599: case 631: f[D].ps0 = bitsf(ld64(ea)); if (xo == 631) r[A] = ea; goto done;
            case 663: case 695: st32(ea, f2u((float)f[D].ps0)); if (xo == 695) r[A] = ea; goto done;
            case 727: case 759: st64(ea, fbits(f[D].ps0)); if (xo == 759) r[A] = ea; goto done;
            case 983: st32(ea, (uint32_t)fbits(f[D].ps0)); goto done;                  // stfiwx
            case 1014: dcbz_(ea); goto done;
            case 54: case 86: case 246: case 278: case 470: case 982: case 598: case 854: case 306: goto done;
            // special registers
            case 339: {
                uint32_t spr = A | (B << 5);
                if (spr == 8) r[D] = c->lr;
                else if (spr == 9) r[D] = c->ctr;
                else if (spr == 1) r[D] = (c->xer_so << 31) | (c->xer_ov << 30) | (c->xer_ca << 29) | c->xer_bc;
                else if (spr >= 912 && spr <= 919) r[D] = c->gqr[spr - 912];
                else r[D] = c->spr[spr];
                goto done; }
            case 467: {
                uint32_t spr = A | (B << 5), v = r[D];
                if (spr == 8) c->lr = v;
                else if (spr == 9) c->ctr = v;
                else if (spr == 1) { c->xer_so = v >> 31; c->xer_ov = (v >> 30) & 1; c->xer_ca = (v >> 29) & 1; c->xer_bc = v & 0x7F; }
                else if (spr >= 912 && spr <= 919) c->gqr[spr - 912] = v;
                else mtspr_hook(c, (int)spr, v);
                goto done; }
            case 371: r[D] = mftb_(c, (A | (B << 5)) == 269 ? 1 : 0); goto done;
            case 19:  r[D] = c->cr; goto done;
            case 144: { uint32_t m = crf_mask((ins >> 12) & 0xFF); c->cr = (c->cr & ~m) | (r[D] & m); goto done; }
            case 512: set_crf(c, D >> 2, (c->xer_so << 3) | (c->xer_ov << 2) | (c->xer_ca << 1)); c->xer_so = c->xer_ov = c->xer_ca = 0; goto done;
            case 83:  r[D] = c->msr; goto done;
            case 146: c->msr = r[D]; goto done;
            case 595: r[D] = c->sr[A & 15]; goto done;
            case 210: c->sr[A & 15] = r[D]; goto done;
            case 4:   trap_(c, pc, D, r[A], r[B]); goto done;
            default:  bad(pc, ins);
            }
        carry:
            c->xer_ca = (uint32_t)(t >> 32); r[D] = (uint32_t)t;
            if (rc) rc0(c, r[D]);
            goto done;
        logic:
            if (rc) rc0(c, r[A]);
            goto done;
        }

        case 59: {                                                                     // single-precision math
            double a = f[A].ps0, b = f[B].ps0, cc = f[C].ps0, v;
            switch ((ins >> 1) & 31) {
            case 21: v = a + b; break;  case 20: v = a - b; break;  case 25: v = a * cc; break;
            case 18: v = a / b; break;  case 29: v = a * cc + b; break; case 28: v = a * cc - b; break;
            case 31: v = -(a * cc + b); break; case 30: v = -(a * cc - b); break; case 24: v = 1.0 / b; break;
            default: bad(pc, ins);
            }
            v = rs(v); f[D].ps0 = v; f[D].ps1 = v;
            break; }

        case 63: {                                                                     // double-precision math, FPSCR
            uint32_t x5 = (ins >> 1) & 31, x10 = (ins >> 1) & 0x3FF;
            double a = f[A].ps0, b = f[B].ps0, cc = f[C].ps0;
            double& d = f[D].ps0;
            switch (x5) {
            case 21: d = a + b; goto done; case 20: d = a - b; goto done; case 25: d = a * cc; goto done;
            case 18: d = a / b; goto done; case 29: d = a * cc + b; goto done; case 28: d = a * cc - b; goto done;
            case 31: d = -(a * cc + b); goto done; case 30: d = -(a * cc - b); goto done;
            case 23: d = fsel_(a, cc, b); goto done; case 26: d = frsqrte_(b); goto done;
            default: break;
            }
            switch (x10) {
            case 72:  d = b; break;
            case 40:  d = -b; break;
            case 264: d = std::fabs(b); break;
            case 136: d = -std::fabs(b); break;
            case 12: { double v = rs(b); f[D].ps0 = v; f[D].ps1 = v; break; }
            case 14: case 15: d = bitsf((uint64_t)fctiw_(c, b, x10 == 15) | 0xFFF8000000000000ull); break;
            case 0: case 32: set_crf(c, D >> 2, fcmp(a, b)); break;
            case 583: d = bitsf((uint64_t)c->fpscr); break;
            case 711: { uint32_t m = crf_mask((ins >> 17) & 0xFF); c->fpscr = (c->fpscr & ~m) | ((uint32_t)fbits(b) & m); break; }
            case 38:  c->fpscr |= 1u << (31 - D); break;
            case 70:  c->fpscr &= ~(1u << (31 - D)); break;
            case 134: { uint32_t sh = 28 - 4 * (D >> 2); c->fpscr = (c->fpscr & ~(0xFu << sh)) | (((ins >> 12) & 0xF) << sh); break; }
            case 64:  set_crf(c, D >> 2, (c->fpscr >> (28 - 4 * (A >> 2))) & 0xF); break;
            default: bad(pc, ins);
            }
            break; }

        case 4: {                                                                      // paired singles
            uint32_t x5 = (ins >> 1) & 31, x6 = (ins >> 1) & 0x3F, x10 = (ins >> 1) & 0x3FF;
            PS a = f[A], b = f[B], cc = f[C];
            double v0, v1;
            bool single = true;
            if (x6 == 6 || x6 == 38 || x6 == 7 || x6 == 39) {                          // psq_lx / stx / lux / stux
                uint32_t w = (ins >> 10) & 1, i = (ins >> 7) & 7, ea = ra0 + r[B];
                if (x6 == 6 || x6 == 38) psq_load(c, ea, (int)w, (int)i, &f[D]);
                else psq_store(c, ea, (int)w, (int)i, &f[D]);
                if (x6 == 38 || x6 == 39) r[A] = ea;
                break;
            }
            switch (x10) {
            case 72:  v0 = b.ps0; v1 = b.ps1; single = false; goto ps_out;
            case 40:  v0 = -b.ps0; v1 = -b.ps1; single = false; goto ps_out;
            case 264: v0 = std::fabs(b.ps0); v1 = std::fabs(b.ps1); single = false; goto ps_out;
            case 136: v0 = -std::fabs(b.ps0); v1 = -std::fabs(b.ps1); single = false; goto ps_out;
            case 528: v0 = a.ps0; v1 = b.ps0; single = false; goto ps_out;
            case 560: v0 = a.ps0; v1 = b.ps1; single = false; goto ps_out;
            case 592: v0 = a.ps1; v1 = b.ps0; single = false; goto ps_out;
            case 624: v0 = a.ps1; v1 = b.ps1; single = false; goto ps_out;
            case 0: case 32:  set_crf(c, D >> 2, fcmp(a.ps0, b.ps0)); goto done;
            case 64: case 96: set_crf(c, D >> 2, fcmp(a.ps1, b.ps1)); goto done;
            case 1014: dcbz_(ra0 + r[B]); goto done;
            default: break;
            }
            switch (x5) {
            case 21: v0 = a.ps0 + b.ps0; v1 = a.ps1 + b.ps1; break;
            case 20: v0 = a.ps0 - b.ps0; v1 = a.ps1 - b.ps1; break;
            case 25: v0 = a.ps0 * cc.ps0; v1 = a.ps1 * cc.ps1; break;
            case 18: v0 = a.ps0 / b.ps0; v1 = a.ps1 / b.ps1; break;
            case 29: v0 = a.ps0 * cc.ps0 + b.ps0; v1 = a.ps1 * cc.ps1 + b.ps1; break;
            case 28: v0 = a.ps0 * cc.ps0 - b.ps0; v1 = a.ps1 * cc.ps1 - b.ps1; break;
            case 31: v0 = -(a.ps0 * cc.ps0 + b.ps0); v1 = -(a.ps1 * cc.ps1 + b.ps1); break;
            case 30: v0 = -(a.ps0 * cc.ps0 - b.ps0); v1 = -(a.ps1 * cc.ps1 - b.ps1); break;
            case 12: v0 = a.ps0 * cc.ps0; v1 = a.ps1 * cc.ps0; break;                  // ps_muls0
            case 13: v0 = a.ps0 * cc.ps1; v1 = a.ps1 * cc.ps1; break;                  // ps_muls1
            case 14: v0 = a.ps0 * cc.ps0 + b.ps0; v1 = a.ps1 * cc.ps0 + b.ps1; break;  // ps_madds0
            case 15: v0 = a.ps0 * cc.ps1 + b.ps0; v1 = a.ps1 * cc.ps1 + b.ps1; break;  // ps_madds1
            case 10: v0 = a.ps0 + b.ps1; v1 = cc.ps1; break;                           // ps_sum0
            case 11: v0 = cc.ps0; v1 = a.ps0 + b.ps1; break;                           // ps_sum1
            case 24: v0 = 1.0 / b.ps0; v1 = 1.0 / b.ps1; break;                        // ps_res
            case 26: v0 = frsqrte_(b.ps0); v1 = frsqrte_(b.ps1); break;
            case 23: v0 = fsel_(a.ps0, cc.ps0, b.ps0); v1 = fsel_(a.ps1, cc.ps1, b.ps1); break;
            default: bad(pc, ins);
            }
        ps_out:
            if (single) { v0 = rs(v0); v1 = rs(v1); }
            f[D].ps0 = v0; f[D].ps1 = v1;
            break; }

        // ---------------- D-form loads & stores
        case 32: r[D] = ld32(ra0 + (uint32_t)simm); break;
        case 34: r[D] = ld8(ra0 + (uint32_t)simm); break;
        case 40: r[D] = ld16(ra0 + (uint32_t)simm); break;
        case 42: r[D] = (uint32_t)(int32_t)(int16_t)ld16(ra0 + (uint32_t)simm); break;
        case 33: { uint32_t ea = ra0 + (uint32_t)simm; r[D] = ld32(ea); r[A] = ea; break; }
        case 35: { uint32_t ea = ra0 + (uint32_t)simm; r[D] = ld8(ea); r[A] = ea; break; }
        case 41: { uint32_t ea = ra0 + (uint32_t)simm; r[D] = ld16(ea); r[A] = ea; break; }
        case 43: { uint32_t ea = ra0 + (uint32_t)simm; r[D] = (uint32_t)(int32_t)(int16_t)ld16(ea); r[A] = ea; break; }
        case 36: st32(ra0 + (uint32_t)simm, r[D]); break;
        case 38: st8(ra0 + (uint32_t)simm, (uint8_t)r[D]); break;
        case 44: st16(ra0 + (uint32_t)simm, (uint16_t)r[D]); break;
        case 37: { uint32_t ea = ra0 + (uint32_t)simm; st32(ea, r[D]); r[A] = ea; break; }
        case 39: { uint32_t ea = ra0 + (uint32_t)simm; st8(ea, (uint8_t)r[D]); r[A] = ea; break; }
        case 45: { uint32_t ea = ra0 + (uint32_t)simm; st16(ea, (uint16_t)r[D]); r[A] = ea; break; }
        case 46: { uint32_t ea = ra0 + (uint32_t)simm; for (uint32_t i = D; i < 32; i++, ea += 4) r[i] = ld32(ea); break; }
        case 47: { uint32_t ea = ra0 + (uint32_t)simm; for (uint32_t i = D; i < 32; i++, ea += 4) st32(ea, r[i]); break; }
        case 48: case 49: { uint32_t ea = ra0 + (uint32_t)simm; double v = u2f(ld32(ea)); f[D].ps0 = v; f[D].ps1 = v; if (op == 49) r[A] = ea; break; }
        case 50: case 51: { uint32_t ea = ra0 + (uint32_t)simm; f[D].ps0 = bitsf(ld64(ea)); if (op == 51) r[A] = ea; break; }
        case 52: case 53: { uint32_t ea = ra0 + (uint32_t)simm; st32(ea, f2u((float)f[D].ps0)); if (op == 53) r[A] = ea; break; }
        case 54: case 55: { uint32_t ea = ra0 + (uint32_t)simm; st64(ea, fbits(f[D].ps0)); if (op == 55) r[A] = ea; break; }
        case 56: case 57: case 60: case 61: {                                          // psq_l(u) / psq_st(u)
            uint32_t ea = ra0 + (uint32_t)sext(ins & 0xFFF, 12);
            int w = (ins >> 15) & 1, i = (ins >> 12) & 7;
            if (op == 56 || op == 57) psq_load(c, ea, w, i, &f[D]); else psq_store(c, ea, w, i, &f[D]);
            if (op == 57 || op == 61) r[A] = ea;
            break; }
        default: bad(pc, ins);
        }
    done:
        pc = next;
    }
}
