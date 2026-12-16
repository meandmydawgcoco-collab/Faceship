// threads.cpp - runs each of the game's OS threads on its own PC fiber.
//
// The game's own thread scheduler (translated from the disc) decides which
// thread runs next and then calls OSLoadContext to jump to it. On a Wii that
// swaps the CPU registers and stack in one go. Here every game thread has its
// own fiber, and OSLoadContext simply switches to the right fiber.
#include "ppc.h"
#include "fiber.h"
#include <cstdio>
#include <cstdlib>
#include <unordered_map>

#define HLE(name) void HLE_##name(Ctx* c)

// Layout of the game's OSContext structure in memory
enum : uint32_t {
    CTX_GPR = 0x000, CTX_CR = 0x080, CTX_LR = 0x084, CTX_CTR = 0x088, CTX_XER = 0x08C,
    CTX_FPR = 0x090, CTX_FPSCR = 0x194, CTX_SRR0 = 0x198, CTX_SRR1 = 0x19C,
    CTX_MODE = 0x1A0, CTX_STATE = 0x1A2, CTX_GQR = 0x1A4, CTX_PSF = 0x1C8,
};
static const size_t kFiberStack = 16u << 20;   // 16 MB of PC stack per game thread

struct GuestThread {
    Fiber* fiber;
    Ctx*   regs;
    uint32_t ctxAddr;
};
static std::unordered_map<uint32_t, GuestThread*> g_byContext;   // guest OSContext address -> thread
static std::unordered_map<Fiber*, GuestThread*>   g_byFiber;
static int g_threadCount = 0;

static void save_to_guest(Ctx* c, uint32_t ctx, uint32_t resumePc) {
    for (int i = 0; i < 32; i++) st32(ctx + CTX_GPR + 4 * i, c->r[i]);
    st32(ctx + CTX_CR, c->cr); st32(ctx + CTX_LR, c->lr); st32(ctx + CTX_CTR, c->ctr);
    st32(ctx + CTX_XER, (c->xer_so << 31) | (c->xer_ov << 30) | (c->xer_ca << 29) | c->xer_bc);
    for (int i = 0; i < 32; i++) {
        st64(ctx + CTX_FPR + 8 * i, fbits(c->f[i].ps0));
        st64(ctx + CTX_PSF + 8 * i, fbits(c->f[i].ps1));
    }
    st32(ctx + CTX_FPSCR, c->fpscr);
    st32(ctx + CTX_SRR0, resumePc);
    for (int i = 0; i < 8; i++) st32(ctx + CTX_GQR + 4 * i, c->gqr[i]);
}

static void load_from_guest(Ctx* c, uint32_t ctx) {
    for (int i = 0; i < 32; i++) c->r[i] = ld32(ctx + CTX_GPR + 4 * i);
    c->cr = ld32(ctx + CTX_CR); c->lr = ld32(ctx + CTX_LR); c->ctr = ld32(ctx + CTX_CTR);
    uint32_t x = ld32(ctx + CTX_XER);
    c->xer_so = x >> 31; c->xer_ov = (x >> 30) & 1; c->xer_ca = (x >> 29) & 1; c->xer_bc = x & 0x7F;
    for (int i = 0; i < 32; i++) {
        c->f[i].ps0 = bitsf(ld64(ctx + CTX_FPR + 8 * i));
        c->f[i].ps1 = bitsf(ld64(ctx + CTX_PSF + 8 * i));
    }
    c->fpscr = ld32(ctx + CTX_FPSCR);
    for (int i = 0; i < 8; i++) c->gqr[i] = ld32(ctx + CTX_GQR + 4 * i);
}

// A brand-new game thread starts here, on its own fiber.
static void thread_entry(void* arg) {
    GuestThread* t = (GuestThread*)arg;
    Ctx* c = t->regs;
    uint32_t pc = ld32(t->ctxAddr + CTX_SRR0);
    uint32_t exitFn = c->lr;           // OSCreateThread points LR at OSExitThread
    call_indirect(c, pc);              // run the thread's function
    // The function returned: like on the Wii, "return" lands in OSExitThread(result).
    if (exitFn) call_indirect(c, exitFn);
    std::fprintf(stderr, "[threads] a game thread finished without OSExitThread; parking it\n");
    for (;;) fiber_switch(g_byContext.begin()->second->fiber);
}

static GuestThread* current_thread(Ctx* c) {
    Fiber* f = fiber_current();
    auto it = g_byFiber.find(f);
    if (it != g_byFiber.end()) return it->second;
    // First time we see this fiber (the game's main thread): register it.
    GuestThread* t = new GuestThread{f, c, 0};
    g_byFiber[f] = t;
    return t;
}

// OSSaveContext(context): remember which fiber this context belongs to. Returns 0
// ("saved"); a later OSLoadContext of this context resumes the fiber right where
// it switched away, which the game's scheduler treats the same way.
HLE(OSSaveContext) {
    uint32_t ctx = c->r[3];
    GuestThread* t = current_thread(c);
    if (t->ctxAddr != ctx) {
        if (t->ctxAddr) g_byContext.erase(t->ctxAddr);
        t->ctxAddr = ctx;
        g_byContext[ctx] = t;
    }
    save_to_guest(c, ctx, c->lr);
    c->r[3] = 0;
}

// OSLoadContext(context): switch to the fiber that owns this context, creating
// a new one if this thread has never run before.
bool events_in_interrupt();
HLE(OSLoadContext) {
    uint32_t ctx = c->r[3];
    if (events_in_interrupt()) return;                // end of an interrupt handler: resume where we were
    GuestThread* self = current_thread(c);
    if (self->ctxAddr == ctx) return;                 // already running it
    GuestThread* t;
    auto it = g_byContext.find(ctx);
    if (it != g_byContext.end()) t = it->second;
    else {
        t = new GuestThread{nullptr, new Ctx(*c), ctx};
        load_from_guest(t->regs, ctx);
        // A new thread starts with the machine state OSCreateThread gave it
        // (interrupts on), not the scheduler's (which runs with them off).
        // Without this, a thread that busy-waits never lets interrupts in.
        t->regs->msr = ld32(ctx + CTX_SRR1);
        t->fiber = fiber_create(thread_entry, t, kFiberStack);
        g_byContext[ctx] = t;
        g_byFiber[t->fiber] = t;
        g_threadCount++;
        std::fprintf(stderr, "[threads] starting game thread #%d at 0x%08X (context 0x%08X)\n",
                     g_threadCount, ld32(ctx + CTX_SRR0), ctx);
    }
    fiber_switch(t->fiber);
    // ...we were switched back to: carry on in the scheduler as if resumed.
}

// OSInitContext(context, pc, stack): a context is being (re)built for a new
// thread. Forget any old fiber attached to this address so a fresh one starts.
HLE(OSInitContext) {
    uint32_t ctx = c->r[3], pc = c->r[4], sp = c->r[5];
    auto it = g_byContext.find(ctx);
    if (it != g_byContext.end()) {
        if (it->second->fiber != fiber_current()) it->second->ctxAddr = 0;
        g_byContext.erase(it);
    }
    for (uint32_t i = 0; i < 0x2C8; i += 4) st32(ctx + i, 0);
    st32(ctx + CTX_SRR0, pc);
    st32(ctx + CTX_GPR + 4 * 1, sp);
    st32(ctx + CTX_GPR + 4 * 2, c->r[2]);
    st32(ctx + CTX_GPR + 4 * 13, c->r[13]);
    st32(ctx + CTX_SRR1, 0x00009032);
}

int threads_started() { return g_threadCount; }

// Developer aid: print where every game thread is parked (return addresses up
// its stack). tools/symbolize.py turns the addresses into function names.
static void print_stack(uint32_t sp) {
    for (int i = 0; i < 16 && sp && sp != 0xFFFFFFFF && (sp >> 28) == 8; i++) {
        uint32_t next = ld32(sp);
        if (!next || next == 0xFFFFFFFF) break;
        std::fprintf(stderr, " %08X", ld32(next + 4));
        sp = next;
    }
}
// OSThread starts with its OSContext; after it: state (u16) at 0x2C8,
// suspend count at 0x2CC, priority at 0x2D0.
void threads_dump() {
    uint32_t cur = ld32(0x800000E4);
    std::fprintf(stderr, "[threads] --- where each game thread is waiting (current %08X) ---\n", cur);
    for (auto& [ctxAddr, t] : g_byContext) {
        uint32_t sp = ld32(ctxAddr + CTX_GPR + 4);
        std::fprintf(stderr, "[threads] context %08X (state %u, suspend %d, priority %d): pc %08X stack", ctxAddr,
                     ld16(ctxAddr + 0x2C8), (int32_t)ld32(ctxAddr + 0x2CC), (int32_t)ld32(ctxAddr + 0x2D0), ld32(ctxAddr + CTX_SRR0));
        if (ctxAddr != cur) print_stack(sp);
        std::fprintf(stderr, "\n");
    }
}
// The thread that is running right now (its stack pointer is live in r1).
void threads_dump_running(uint32_t sp, uint32_t pcHint) {
    std::fprintf(stderr, "[threads] running thread %08X: at %08X stack", ld32(0x800000E4), pcHint);
    print_stack(sp);
    std::fprintf(stderr, "\n");
}
