// gx_gpu.h - the graphics-chip (OpenGL 3.3) renderer. See gx_gpu.cpp.
#pragma once
#include <cstdint>

// One vertex as the GPU gets it: everything the Wii's transform unit worked out.
struct GpuVtx {
    float pos[4];      // clip-space position (OpenGL convention, EFB row 0 at the bottom of the render target)
    float clip[2];     // distances to the Wii's near and far planes (>= 0 = inside)
    uint8_t c0[4];     // colour channel 0, 0..255
    uint8_t c1[4];     // colour channel 1
    float tc[8][3];    // texture coordinates s, t, q
};

// Where the GX state lives (owned by gx_render.cpp).
struct GxStateRefs {
    const uint32_t* cp; const uint32_t* xfMem; const uint32_t* xfReg; const uint32_t* bp;
    const int (*tevReg)[4]; const int (*tevKonst)[4];
};

#include <string>
void gpu_request_hires_shot(const std::string& path);   // save the next TV picture at full resolution (PNG)
bool gpu_active();                         // true once the GPU renderer is running
bool gpu_init(const GxStateRefs& refs);    // needs a current OpenGL 3.3 context
bool gpu_init_headless(const GxStateRefs& refs);   // makes its own hidden window + context (tests, benchmarks)
int  gpu_scale();                          // internal resolution = 640x528 times this
// nv vertices and ni indices (3 per triangle, into v), drawn with the current GX state
void gpu_draw(const GpuVtx* v, int nv, const uint32_t* idx, int ni);
// EFB copy (BP 0x52). Returns true if the picture went to the TV buffer.
bool gpu_efb_copy(uint32_t ctrl);
// Read the EFB back at 1x into 0xRRGGBBAA pixels (for tests and saved pictures).
void gpu_read_efb(int x0, int y0, int w, int h, uint32_t* out);
// Depth at EFB pixel (x, y) as the Wii stores it: 0 (near) .. 0xFFFFFF (far).
uint32_t gpu_read_depth(int x, int y);
bool gpu_readback_wanted();                // tests / G2_SAVE_FRAMES want the TV picture in game memory too
void gpu_frame_done();                     // once per TV picture: texture cache bookkeeping
// Draw the last TV picture into the current window (letterboxed to aspect), not swapping.
void gpu_present(int winW, int winH, float aspect);
bool gpu_has_frame();
void gpu_set_readback(bool on);
// With the drawing thread: called on it after each TV picture (to show it).
void gpu_set_present_hook(void (*hook)());
void gpu_headless_release();
void gpu_headless_bind();
// Room for nv vertices and ni indices in the current batch; fill both, adding
// *base to each index. Returns nullptr if there is nothing to draw.
GpuVtx* gpu_begin_draw(int nv, int ni, uint32_t** idx, uint32_t* base);
void gpu_state_dirty();                      // a pixel-unit register changed
// Show pictures from a thread of its own: bind makes its (shared) context
// current, swap shows the window, size reports the window size and aspect.
void gpu_present_thread_start(void (*bind)(), void (*swap)(), void (*size)(int*, int*, float*));
// The PC menu: an RGBA picture (premultiplied alpha) laid over the game, or nullptr for none.
void gpu_set_overlay(const uint32_t* px, int w, int h);
void gpu_request_present();                  // show the last picture again (paused under the menu)
void gpu_set_vsync(bool on);                 // applied by the thread that shows pictures
