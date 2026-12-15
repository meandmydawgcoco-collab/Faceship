#pragma once
#include <cstdint>
// discHeader32: the first 32 bytes of the disc (sys/boot.bin), or nullptr
void setup_low_memory(const uint8_t* discHeader32);
