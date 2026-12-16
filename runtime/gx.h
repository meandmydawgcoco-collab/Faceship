// gx.h - the graphics command stream (gx_fifo.cpp) and hooks for the renderer.
#pragma once
#include <cstdint>

struct GxStats {
    uint64_t bytes = 0, draws = 0, vertices = 0, bpWrites = 0, xfLoads = 0;
    uint64_t displayLists = 0, tokens = 0, drawDones = 0, unknownOps = 0;
    uint64_t nsFifo = 0, nsDraw = 0, nsCopy = 0;   // time spent (profiling)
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

#include <chrono>
// Adds the time spent in a block to a counter (developer profiling).
struct GxTimer {
    uint64_t& acc; std::chrono::steady_clock::time_point t0 = std::chrono::steady_clock::now();
    explicit GxTimer(uint64_t& a) : acc(a) {}
    ~GxTimer() { acc += (uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count(); }
};

#include <functional>
// Move command reading and drawing to a thread of its own; onStart runs on that
// thread first (to take over the OpenGL context). G2_GX_THREAD=0 turns it off.
bool gx_thread_start(std::function<void()> onStart);
bool gx_threaded();
// Run fn once every graphics command sent so far has been drawn: right away
// without the drawing thread, otherwise on that thread at the right point.
void gx_after_commands(std::function<void()> fn);
// GXPeekZ: the depth (0 near .. 0xFFFFFF far) at EFB pixel (x, y). With the
// drawing thread the answer is from the last time it was asked (about a frame old).
uint32_t gx_peek_z(uint32_t x, uint32_t y);
