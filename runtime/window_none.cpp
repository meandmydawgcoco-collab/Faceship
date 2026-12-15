// Built without a window (G2_WINDOW=OFF).
#include "window.h"
#include "input.h"
bool window_init() { return false; }
void window_present() { input_frame(); }
