// gx.h - the graphics command stream (gx_fifo.cpp) and hooks for the renderer.
#pragma once
#include <cstdint>

struct GxStats {
    uint64_t bytes = 0, draws = 0, vertices = 0, bpWrites = 0, xfLoads = 0;
    uint64_t displayLists = 0, tokens = 0, drawDones = 0, unknownOps = 0;
};
extern GxStats g_gxStats;

void gx_fifo_write(uint32_t value, int size);     // called for writes to 0xCC008000
int  gx_vertex_size(int vertexFormat);
bool gx_pe_read(uint32_t off, uint32_t& v);       // PE registers 0xCC001000
bool gx_pe_write(uint32_t off, uint32_t v);

// Renderer hooks: called for every command as it is read.
void gx_on_bp(uint32_t reg, uint32_t value);
void gx_on_cp(uint32_t reg, uint32_t value);
void gx_on_xf(uint32_t addr, uint32_t count, const uint8_t* data);
void gx_on_xf_indexed(uint32_t op, uint32_t value);
void gx_on_draw(uint32_t primitive, int vertexFormat, uint32_t count, const uint8_t* vertices);
