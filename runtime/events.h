#pragma once
#include <cstdint>
#include <functional>
struct Ctx;
using Event = std::function<void(Ctx*)>;
using TimerHook = void (*)(Ctx*);
// Queue something to run "as an interrupt" the next time the game enables interrupts.
void events_post(Event e);
// Called on every delivery point; used by the timer / alarm code.
void events_set_timer_hook(TimerHook h);
void call_guest(Ctx* c, uint32_t fn, uint32_t a0, uint32_t a1);

// Ask for a delivery soon (from the clock thread): loops will call irq_poll.
inline void events_kick() { extern volatile uint32_t g_irqPending; g_irqPending = 1; }
