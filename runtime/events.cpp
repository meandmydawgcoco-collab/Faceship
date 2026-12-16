// events.cpp - interrupts, the PC way.
//
// On a Wii, finished disc reads, timers and the video "frame done" signal
// arrive as interrupts: the CPU stops what it is doing and runs a handler, but
// only while interrupts are enabled. Here such events are queued and delivered
// whenever the game turns interrupts back on (OSEnableInterrupts /
// OSRestoreInterrupts), which is exactly when real hardware could deliver them.
#include "ppc.h"
#include "events.h"
#include "game_symbols.h"
#include <cstdio>
#include <deque>
#include <thread>
#include <chrono>
#include <atomic>
#include <mutex>
#include <condition_variable>

#define HLE(name) void HLE_##name(Ctx* c)
static const uint32_t MSR_EE = 0x8000;

static std::deque<Event> g_queue;
static std::mutex g_queueLock;          // the drawing thread posts GPU interrupts too
static std::atomic<int> g_queueSize{0};
static std::condition_variable g_queueCv;   // wakes the idle loop as soon as something arrives
volatile uint32_t g_irqPending = 0;
void deliver_from_poll(Ctx* c);


static bool g_delivering = false;
static TimerHook g_timers = nullptr;

bool events_in_interrupt() { return g_delivering; }
void events_post(Event e) {
    std::lock_guard<std::mutex> lk(g_queueLock);
    g_queue.push_back(std::move(e));
    g_queueSize.fetch_add(1, std::memory_order_release);
    g_queueCv.notify_one();
}
void events_set_timer_hook(TimerHook h) { g_timers = h; }

static void deliver(Ctx* c);
void deliver_from_poll(Ctx* c) { deliver(c); }

// Run every queued event, with interrupts off (as on the Wii) and without
// disturbing the registers of the code that was interrupted.
static void deliver(Ctx* c) {
    if (g_delivering) return;
    if (g_timers) g_timers(c);
    if (g_queueSize.load(std::memory_order_acquire) == 0) return;
    g_delivering = true;
    Ctx saved = *c;
    // Like on the Wii, threads woken by an interrupt don't take over until the
    // interrupt is finished: pause the scheduler while handlers run.
    uint32_t pause = ld32(SYM_Reschedule);
    st32(SYM_Reschedule, pause + 1);
    for (;;) {
        Event e;
        {
            std::lock_guard<std::mutex> lk(g_queueLock);
            if (g_queue.empty()) break;
            e = std::move(g_queue.front());
            g_queue.pop_front();
            g_queueSize.fetch_sub(1, std::memory_order_relaxed);
        }
        *c = saved; c->msr &= ~MSR_EE;
        e(c);
    }
    st32(SYM_Reschedule, pause);
    *c = saved;
    g_delivering = false;
    // A woken thread may now deserve the CPU: let the game's scheduler decide.
    if (pause == 0 && ld32(SYM_RunQueueHint) && ld32(0x800000E4) != 0) {
        c->lr = 0;
        call_indirect(c, SYM___OSReschedule);
        *c = saved;
    }
}

// A loop in game code noticed g_irqPending: deliver now, if interrupts are on.
Ctx* volatile g_lastPollCtx = nullptr;
volatile uint32_t g_lastEnabledPollLr = 0;   // for the hang watchdog in timers.cpp
void irq_poll(Ctx* c) {
    g_lastPollCtx = c;
    if (!(c->msr & MSR_EE) || g_delivering) return;
    g_lastEnabledPollLr = c->lr;
    g_irqPending = 0;
    deliver_from_poll(c);
}

// The scheduler's idle loop: with no thread ready to run, the Wii waits for an
// interrupt. Here we wait for the next event instead of spinning on a CPU core.
void threads_dump();
void gx_fifo_debug();
static void idle_wait(Ctx* c) {
    int waited = 0;
    while (ld32(SYM_RunQueueBits) == 0) {
        deliver(c);
        if (ld32(SYM_RunQueueBits) != 0) break;
        {
            std::unique_lock<std::mutex> lk(g_queueLock);
            g_queueCv.wait_for(lk, std::chrono::microseconds(500), [] { return g_queueSize.load() != 0; });
        }
        if (++waited == 4000)
        { std::fprintf(stderr, "[events] every game thread has been waiting for 2 seconds (nothing to wake them yet)\n"); threads_dump(); gx_fifo_debug(); }
    }
}

HLE(OSDisableInterrupts) {
    uint32_t old = (c->msr & MSR_EE) ? 1 : 0;
    c->msr &= ~MSR_EE;
    c->r[3] = old;
}

HLE(OSEnableInterrupts) {
    uint32_t old = (c->msr & MSR_EE) ? 1 : 0;
    c->msr |= MSR_EE;
    deliver(c);
    if (ld32(0x800000E4) == 0 && !g_delivering) idle_wait(c);   // no current thread: idle loop
    c->r[3] = old;
}

HLE(OSRestoreInterrupts) {
    uint32_t level = c->r[3];
    uint32_t old = (c->msr & MSR_EE) ? 1 : 0;
    if (level) { c->msr |= MSR_EE; deliver(c); }
    else c->msr &= ~MSR_EE;
    c->r[3] = old;
}

// Call a game function as if from an interrupt: fn(r3, r4).
void call_guest(Ctx* c, uint32_t fn, uint32_t a0, uint32_t a1) {
    if (!fn) return;
    c->r[3] = a0; c->r[4] = a1; c->lr = 0;
    call_indirect(c, fn);
}
