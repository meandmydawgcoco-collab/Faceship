// fiber.cpp - see fiber.h
#include "fiber.h"
#include <cstdio>
#include <cstdlib>
#include <cstdint>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

struct Fiber { void* handle; FiberEntry entry; void* arg; };
static thread_local Fiber* t_current = nullptr;

static VOID CALLBACK trampoline(LPVOID p) {
    Fiber* f = (Fiber*)p;
    f->entry(f->arg);
    std::fprintf(stderr, "[fiber] a fiber's entry function returned; stopping\n");
    std::abort();
}
Fiber* fiber_current() { return t_current; }
Fiber* fiber_create(FiberEntry entry, void* arg, size_t stackBytes) {
    Fiber* f = new Fiber{nullptr, entry, arg};
    f->handle = CreateFiberEx(64 * 1024, stackBytes, FIBER_FLAG_FLOAT_SWITCH, trampoline, f);
    if (!f->handle) { std::fprintf(stderr, "[fiber] CreateFiberEx failed\n"); std::abort(); }
    return f;
}
void fiber_switch(Fiber* to) {
    if (to == t_current) return;
    t_current = to;
    SwitchToFiber(to->handle);
}
void fiber_run_main(FiberEntry entry, void* arg, size_t stackBytes) {
    static Fiber host{nullptr, nullptr, nullptr};
    host.handle = ConvertThreadToFiber(nullptr);
    t_current = &host;
    Fiber* m = fiber_create(entry, arg, stackBytes);
    fiber_switch(m);
}

#else  // ---------------------------------------------------------- POSIX ucontext
#include <ucontext.h>

struct Fiber { ucontext_t uc; FiberEntry entry; void* arg; void* stack; };
static thread_local Fiber* t_current = nullptr;

static void trampoline(unsigned lo, unsigned hi) {
    Fiber* f = (Fiber*)(((uintptr_t)hi << 32) | (uintptr_t)lo);
    f->entry(f->arg);
    std::fprintf(stderr, "[fiber] a fiber's entry function returned; stopping\n");
    std::abort();
}
Fiber* fiber_current() { return t_current; }
Fiber* fiber_create(FiberEntry entry, void* arg, size_t stackBytes) {
    Fiber* f = new Fiber{};
    f->entry = entry; f->arg = arg;
    f->stack = std::malloc(stackBytes);
    getcontext(&f->uc);
    f->uc.uc_stack.ss_sp = f->stack;
    f->uc.uc_stack.ss_size = stackBytes;
    f->uc.uc_link = nullptr;
    uintptr_t p = (uintptr_t)f;
    makecontext(&f->uc, (void (*)())trampoline, 2, (unsigned)(p & 0xFFFFFFFFu), (unsigned)(p >> 32));
    return f;
}
void fiber_switch(Fiber* to) {
    Fiber* from = t_current;
    if (to == from) return;
    t_current = to;
    swapcontext(&from->uc, &to->uc);
}
void fiber_run_main(FiberEntry entry, void* arg, size_t stackBytes) {
    static Fiber host{};
    t_current = &host;
    Fiber* m = fiber_create(entry, arg, stackBytes);
    fiber_switch(m);
}
#endif
