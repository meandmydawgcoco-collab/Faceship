// gx_render.h - software renderer (see gx_render.cpp)
#pragma once
#include <cstdint>

struct RenderStats {
    uint64_t vertices = 0, triangles = 0, trianglesSkipped = 0, linesAndPointsSkipped = 0;
    uint64_t xfbCopies = 0, textureCopies = 0;
    uint32_t lastXfb = 0, lastXfbWidth = 0, lastXfbHeight = 0, lastXfbStride = 0;
    uint32_t readbackXfb = 0, readbackW = 0, readbackH = 0, readbackStride = 0;   // last TV picture actually written to memory (GPU renderer)
    uint64_t readbackCount = 0;
};
const RenderStats& render_stats();
const uint32_t* render_efb();      // 640x528, 0xRRGGBBAA
void render_xfb_to_rgba(uint32_t addr, uint32_t width, uint32_t height, uint32_t stride, uint32_t* out);
// Save 0xRRGGBBAA pixels as a .bmp picture (selftest.cpp).
void save_bmp(const char* path, const uint32_t* px, int w, int h);
// Start the graphics-chip renderer (needs a current OpenGL 3.3 context; the
// headless form makes a hidden one). Returns false if it can't run.
bool gx_gpu_start();
bool gx_gpu_start_headless();
