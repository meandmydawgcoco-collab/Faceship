// Built without a window (G2_WINDOW=OFF).
#include "window.h"
#include "input.h"
bool window_init() { return false; }
void window_present() { input_frame(); }
// No SDL: no graphics-chip renderer either.
#include "gx_gpu.h"
bool gpu_active() { return false; }
bool gpu_init(const GxStateRefs&) { return false; }
bool gpu_init_headless(const GxStateRefs&) { return false; }
int gpu_scale() { return 1; }
void gpu_draw(const GpuVtx*, int, const uint32_t*, int) {}
bool gpu_efb_copy(uint32_t) { return false; }
void gpu_read_efb(int, int, int, int, uint32_t*) {}
uint32_t gpu_read_depth(int, int) { return 0xFFFFFF; }
bool gpu_readback_wanted() { return false; }
void gpu_request_readback() {}
void gpu_frame_done() {}
void gpu_present(int, int, float) {}
bool gpu_has_frame() { return false; }
void gpu_set_present_hook(void (*)()) {}
void gpu_headless_release() {}
void gpu_headless_bind() {}
GpuVtx* gpu_begin_draw(int, int, uint32_t**, uint32_t*) { return nullptr; }
void gpu_state_dirty() {}
void gpu_present_thread_start(void (*)(), void (*)(), void (*)(int*, int*, float*)) {}
#include <string>
void window_apply_settings() {}
std::string gpu_describe() { return "CPU renderer"; }
void timers_pause(bool) {}
