// ppc.h - the "pretend Wii CPU" that the translated game code runs on.
//
// Every translated function receives a pointer to a Ctx, which holds the
// Wii CPU's registers. Memory reads and writes go through the helpers below,
// which also flip byte order (the Wii is big-endian, a PC is little-endian).
#pragma once
#include <cstdint>
#include <cstring>
#include <cmath>

#if defined(_MSC_VER) && !defined(__clang__)
  #include <stdlib.h>
  #define BSWAP16 _byteswap_ushort
  #define BSWAP32 _byteswap_ulong
  #define BSWAP64 _byteswap_uint64
  #define FORCE_INLINE __forceinline
#else
  #define BSWAP16 __builtin_bswap16
  #define BSWAP32 __builtin_bswap32
  #define BSWAP64 __builtin_bswap64
  #define FORCE_INLINE inline __attribute__((always_inline))
#endif

struct PS { double ps0, ps1; };   // one paired-single floating-point register

struct Ctx {
    uint32_t r[32];      // general purpose registers
    PS       f[32];      // floating point / paired-single registers
    uint32_t cr;         // condition register (8 fields of 4 bits)
    uint32_t lr, ctr;    // link register, count register
    uint32_t xer_so, xer_ov, xer_ca, xer_bc;
    uint32_t fpscr;
    uint32_t msr;
    uint32_t gqr[8];     // quantization registers for psq_l / psq_st
    uint32_t sr[16];
    uint32_t spr[1024];  // everything else (HID0, WPAR, DMA regs ...)
};

typedef void (*GuestFn)(Ctx*);

// ---------------------------------------------------------------- memory
// The runtime sets these up. MEM1 (24 MB) and MEM2 (64 MB) live inside one
// 512 MB host block indexed by physical address; the CPU's locked cache
// (0xE0000000) gets its own 16 KB block.
extern uint8_t* g_phys;     // 512 MB block, physical address space
extern uint8_t  g_lockedCache[0x4000];

FORCE_INLINE uint8_t* M(uint32_t ea) {
    if ((ea >> 28) == 0xE) return g_lockedCache + (ea & 0x3FFF);
    return g_phys + (ea & 0x1FFFFFFF);
}
// Hardware registers live at 0xCC000000-0xCDFFFFFF. Reads and writes there go
// to the pretend hardware in mmio.cpp instead of plain memory.
#if defined(__GNUC__) || defined(__clang__)
  #define UNLIKELY(x) __builtin_expect(!!(x), 0)
#else
  #define UNLIKELY(x) (x)
#endif
FORCE_INLINE bool is_mmio(uint32_t a) { return (a & 0xFE000000u) == 0xCC000000u; }
uint32_t mmio_read (uint32_t a, int size);
void     mmio_write(uint32_t a, uint32_t v, int size);
void     mmio_write64(uint32_t a, uint64_t v);   // 8-byte stores (write-gather pipe)

FORCE_INLINE uint8_t  ld8 (uint32_t a) { if (UNLIKELY(is_mmio(a))) return (uint8_t)mmio_read(a, 1); return *M(a); }
FORCE_INLINE uint16_t ld16(uint32_t a) { if (UNLIKELY(is_mmio(a))) return (uint16_t)mmio_read(a, 2); uint16_t v; memcpy(&v, M(a), 2); return BSWAP16(v); }
FORCE_INLINE uint32_t ld32(uint32_t a) { if (UNLIKELY(is_mmio(a))) return mmio_read(a, 4); uint32_t v; memcpy(&v, M(a), 4); return BSWAP32(v); }
FORCE_INLINE uint64_t ld64(uint32_t a) { uint64_t v; memcpy(&v, M(a), 8); return BSWAP64(v); }
FORCE_INLINE void st8 (uint32_t a, uint8_t  v) { if (UNLIKELY(is_mmio(a))) { mmio_write(a, v, 1); return; } *M(a) = v; }
FORCE_INLINE void st16(uint32_t a, uint16_t v) { if (UNLIKELY(is_mmio(a))) { mmio_write(a, v, 2); return; } v = BSWAP16(v); memcpy(M(a), &v, 2); }
FORCE_INLINE void st32(uint32_t a, uint32_t v) { if (UNLIKELY(is_mmio(a))) { mmio_write(a, v, 4); return; } v = BSWAP32(v); memcpy(M(a), &v, 4); }
FORCE_INLINE void st64(uint32_t a, uint64_t v) { if (UNLIKELY(is_mmio(a))) { mmio_write64(a, v); return; } v = BSWAP64(v); memcpy(M(a), &v, 8); }
// byte-reversed forms (lwbrx & co) read little-endian, i.e. no swap
FORCE_INLINE uint16_t ld16le(uint32_t a) { uint16_t v; memcpy(&v, M(a), 2); return v; }
FORCE_INLINE uint32_t ld32le(uint32_t a) { uint32_t v; memcpy(&v, M(a), 4); return v; }
FORCE_INLINE void st16le(uint32_t a, uint16_t v) { memcpy(M(a), &v, 2); }
FORCE_INLINE void st32le(uint32_t a, uint32_t v) { memcpy(M(a), &v, 4); }

// ---------------------------------------------------------------- integer helpers
FORCE_INLINE uint32_t rotl32(uint32_t v, uint32_t n) { n &= 31; return n ? (v << n) | (v >> (32 - n)) : v; }
FORCE_INLINE uint32_t cntlz32(uint32_t v) {
    if (!v) return 32;
#if defined(_MSC_VER) && !defined(__clang__)
    unsigned long i; _BitScanReverse(&i, v); return 31 - i;
#else
    return (uint32_t)__builtin_clz(v);
#endif
}
FORCE_INLINE uint32_t cmp_s(int32_t a, int32_t b, uint32_t so) { return (a < b ? 8u : a > b ? 4u : 2u) | (so & 1); }
FORCE_INLINE uint32_t cmp_u(uint32_t a, uint32_t b, uint32_t so) { return (a < b ? 8u : a > b ? 4u : 2u) | (so & 1); }
FORCE_INLINE void set_crf(Ctx* c, int f, uint32_t v) { int sh = 28 - 4 * f; c->cr = (c->cr & ~(0xFu << sh)) | ((v & 0xF) << sh); }
FORCE_INLINE uint32_t get_crf(Ctx* c, int f) { return (c->cr >> (28 - 4 * f)) & 0xF; }
FORCE_INLINE uint32_t crbit(Ctx* c, int b) { return (c->cr >> (31 - b)) & 1; }
FORCE_INLINE void set_crbit(Ctx* c, int b, uint32_t v) { c->cr = (c->cr & ~(1u << (31 - b))) | ((v & 1u) << (31 - b)); }
FORCE_INLINE void rc0(Ctx* c, uint32_t v) { set_crf(c, 0, cmp_s((int32_t)v, 0, c->xer_so)); }
FORCE_INLINE uint32_t divw_(uint32_t a, uint32_t b) {
    int32_t sa = (int32_t)a, sb = (int32_t)b;
    if (sb == 0 || (sa == INT32_MIN && sb == -1)) return sa < 0 ? 0xFFFFFFFFu : 0u;
    return (uint32_t)(sa / sb);
}
FORCE_INLINE uint32_t divwu_(uint32_t a, uint32_t b) { return b ? a / b : 0u; }
FORCE_INLINE uint32_t sraw_(Ctx* c, uint32_t s, uint32_t n) {
    n &= 63; int32_t v = (int32_t)s;
    if (n > 31) { c->xer_ca = v < 0; return v < 0 ? 0xFFFFFFFFu : 0u; }
    c->xer_ca = (v < 0) && n && (s & ((1u << n) - 1));
    return (uint32_t)(v >> n);
}

// ---------------------------------------------------------------- float helpers
FORCE_INLINE double rs(double x) { return (double)(float)x; }  // round to single
FORCE_INLINE uint64_t fbits(double d) { uint64_t u; memcpy(&u, &d, 8); return u; }
FORCE_INLINE double   bitsf(uint64_t u) { double d; memcpy(&d, &u, 8); return d; }
FORCE_INLINE float    u2f(uint32_t u) { float f; memcpy(&f, &u, 4); return f; }
FORCE_INLINE uint32_t f2u(float f) { uint32_t u; memcpy(&u, &f, 4); return u; }
FORCE_INLINE uint32_t fcmp(double a, double b) {
    if (std::isnan(a) || std::isnan(b)) return 1;  // unordered
    return a < b ? 8u : a > b ? 4u : 2u;
}
FORCE_INLINE double fsel_(double a, double b, double c) { return a >= 0.0 ? b : c; }
uint32_t fctiw_(Ctx* c, double v, bool truncate);  // runtime.cpp
FORCE_INLINE double fres_(double b)    { return rs(1.0 / b); }
FORCE_INLINE double frsqrte_(double b) { return 1.0 / std::sqrt(b); }

// paired-single quantized load / store (psq_l / psq_st)
void psq_load (Ctx* c, uint32_t ea, int w, int i, PS* out);   // runtime.cpp
void psq_store(Ctx* c, uint32_t ea, int w, int i, const PS* in);

// ---------------------------------------------------------------- interrupts (events.cpp)
// Set by a clock thread when an interrupt is due; checked at the end of every loop.
extern volatile uint32_t g_irqPending;
void irq_poll(Ctx* c);

// ---------------------------------------------------------------- system hooks (runtime.cpp)
void call_indirect(Ctx* c, uint32_t target);           // bctrl / blrl / unknown targets
void sys_call(Ctx* c, uint32_t pc);                    // sc
void rfi_(Ctx* c);                                     // rfi
void trap_(Ctx* c, uint32_t pc, uint32_t to, uint32_t a, uint32_t b);
void unimpl(Ctx* c, uint32_t pc, uint32_t ins);        // instruction the translator does not know
uint32_t mftb_(Ctx* c, int upper);
void mtspr_hook(Ctx* c, int spr, uint32_t v);           // HID / DMA / WPAR writes
void dcbz_(uint32_t ea);
