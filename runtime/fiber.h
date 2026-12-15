// fiber.h - lightweight cooperative threads ("fibers") for the game's OS threads.
// Windows uses CreateFiber/SwitchToFiber; Linux/macOS use ucontext.
#pragma once
#include <cstddef>

struct Fiber;
using FiberEntry = void (*)(void* arg);

Fiber* fiber_current();                       // the fiber running right now
Fiber* fiber_create(FiberEntry entry, void* arg, size_t stackBytes);
void   fiber_switch(Fiber* to);               // suspend the current fiber, resume `to`
// Turns the calling OS thread into a fiber and runs entry(arg) on a new fiber with a big stack.
void   fiber_run_main(FiberEntry entry, void* arg, size_t stackBytes);
