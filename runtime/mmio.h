#pragma once
#include <cstdint>
struct GxFifoStats { uint64_t bytes = 0; };
extern GxFifoStats g_gxFifo;
uint32_t mmio_peek32(uint32_t a);
void     mmio_poke32(uint32_t a, uint32_t v);
