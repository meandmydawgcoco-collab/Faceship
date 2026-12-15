// gx_texture.h - Wii texture formats -> RGBA (see gx_texture.cpp)
#pragma once
#include <cstdint>
#include <vector>

struct DecodedTexture {
    uint32_t width = 0, height = 0;
    std::vector<uint32_t> pixels;    // 0xRRGGBBAA, row by row
};

// fmt: 0 I4, 1 I8, 2 IA4, 3 IA8, 4 RGB565, 5 RGB5A3, 6 RGBA8, 8 C4, 9 C8, 10 C14X2, 14 CMPR
// tlutAddr/tlutFmt: palette position in TMEM and its format (0 IA8, 1 RGB565, 2 RGB5A3)
const DecodedTexture& tex_decode(uint32_t addr, uint32_t fmt, uint32_t w, uint32_t h, uint32_t tlutAddr, uint32_t tlutFmt);
void tex_load_tlut(uint32_t srcAddr, uint32_t tmemAddr, uint32_t bytes);
void tex_invalidate_all();   // called once per frame: the game may have changed textures in memory
