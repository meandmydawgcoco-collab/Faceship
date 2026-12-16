// window.cpp - shows the game's TV picture in a window (SDL3).
//
// 60 times a second, right after the video interrupt, the frame the game last
// copied to its TV buffer (XFB) is converted to RGB and drawn into the window,
// scaled to fit and kept at the TV's 4:3 shape (16:9 comes with the widescreen work).
// Set G2_NO_WINDOW=1 to run without a window.
#include "ppc.h"
#include "gx_render.h"
#include "window.h"
#include "input.h"
#include "gx_gpu.h"
#include <cmath>
#include <SDL3/SDL.h>
#include <cstdio>
#include <cstdlib>
#include <vector>
#include <string>
#include <atomic>
#include "gx.h"

namespace {
SDL_Window*   g_window = nullptr;
SDL_Renderer* g_renderer = nullptr;
SDL_Texture*  g_texture = nullptr;
int g_texW = 0, g_texH = 0;
bool g_enabled = false;
bool g_gl = false;                 // drawing on the graphics chip (OpenGL)
SDL_GLContext g_glctx = nullptr;
float g_aspect = 4.0f / 3.0f;
std::atomic<int> g_pixW{1280}, g_pixH{960};   // window size, for the drawing thread
bool g_glThread = false;
std::vector<uint32_t> g_pixels;

// ---- controls
SDL_Gamepad* g_pad = nullptr;
float g_ptrX = 0, g_ptrY = 0;      // pointer position, -1..1
bool  g_mouseDown = false;

void open_first_gamepad() {
    if (g_pad) return;
    int n = 0;
    SDL_JoystickID* ids = SDL_GetGamepads(&n);
    if (ids && n > 0) {
        g_pad = SDL_OpenGamepad(ids[0]);
        if (g_pad) std::fprintf(stderr, "[input] controller: %s\n", SDL_GetGamepadName(g_pad));
    }
    SDL_free(ids);
}

float axis(SDL_GamepadAxis a) {
    float v = g_pad ? SDL_GetGamepadAxis(g_pad, a) / 32767.0f : 0.0f;
    const float dead = 0.18f;   // ignore small stick drift
    if (std::fabs(v) < dead) return 0.0f;
    v = (v - (v > 0 ? dead : -dead)) / (1.0f - dead);
    return v > 1 ? 1 : v < -1 ? -1 : v;
}

// Ally X (Xbox layout) -> Wii Remote + Nunchuk:
//   left stick = Nunchuk stick     A = A (jump)        B / RT = shake (spin)
//   X / LB = B (shoot Star Bits)   LT = Z (crouch)     RB = C (camera)
//   Y = 1   R3 = 2   Menu = +   View = -   D-pad = D-pad
//   right stick = pointer (moves it; it stays where you leave it)
//   touchscreen or mouse = pointer, tap/click = A
// Keyboard (for testing): arrows = stick, Space = A, Shift = spin, X = B,
//   Z = Z, C = C, Enter = +, Backspace = -, mouse = pointer.
void read_controls() {
    InputState st;
    const bool* k = SDL_GetKeyboardState(nullptr);
    auto btn = [](SDL_GamepadButton b) { return g_pad && SDL_GetGamepadButton(g_pad, b); };
    if (btn(SDL_GAMEPAD_BUTTON_SOUTH) || k[SDL_SCANCODE_SPACE] || g_mouseDown) st.buttons |= WB_A;
    if (btn(SDL_GAMEPAD_BUTTON_WEST) || btn(SDL_GAMEPAD_BUTTON_LEFT_SHOULDER) || k[SDL_SCANCODE_X]) st.buttons |= WB_B;
    if (axis(SDL_GAMEPAD_AXIS_LEFT_TRIGGER) > 0.3f || k[SDL_SCANCODE_Z]) st.buttons |= WB_Z;
    if (btn(SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER) || k[SDL_SCANCODE_C]) st.buttons |= WB_C;
    if (btn(SDL_GAMEPAD_BUTTON_NORTH) || k[SDL_SCANCODE_1]) st.buttons |= WB_1;
    if (btn(SDL_GAMEPAD_BUTTON_RIGHT_STICK) || k[SDL_SCANCODE_2]) st.buttons |= WB_2;
    if (btn(SDL_GAMEPAD_BUTTON_START) || k[SDL_SCANCODE_RETURN]) st.buttons |= WB_PLUS;
    if (btn(SDL_GAMEPAD_BUTTON_BACK) || k[SDL_SCANCODE_BACKSPACE]) st.buttons |= WB_MINUS;
    if (btn(SDL_GAMEPAD_BUTTON_DPAD_UP) || k[SDL_SCANCODE_I]) st.buttons |= WB_UP;
    if (btn(SDL_GAMEPAD_BUTTON_DPAD_DOWN) || k[SDL_SCANCODE_K]) st.buttons |= WB_DOWN;
    if (btn(SDL_GAMEPAD_BUTTON_DPAD_LEFT) || k[SDL_SCANCODE_J]) st.buttons |= WB_LEFT;
    if (btn(SDL_GAMEPAD_BUTTON_DPAD_RIGHT) || k[SDL_SCANCODE_L]) st.buttons |= WB_RIGHT;
    st.shake = btn(SDL_GAMEPAD_BUTTON_EAST) || axis(SDL_GAMEPAD_AXIS_RIGHT_TRIGGER) > 0.3f ||
               k[SDL_SCANCODE_LSHIFT] || k[SDL_SCANCODE_RSHIFT];
    st.stickX = axis(SDL_GAMEPAD_AXIS_LEFTX);
    st.stickY = -axis(SDL_GAMEPAD_AXIS_LEFTY);
    if (k[SDL_SCANCODE_LEFT])  st.stickX = -1;
    if (k[SDL_SCANCODE_RIGHT]) st.stickX = 1;
    if (k[SDL_SCANCODE_UP])    st.stickY = 1;
    if (k[SDL_SCANCODE_DOWN])  st.stickY = -1;
    // right stick moves the pointer (about 1.2 screen widths per second at full tilt)
    g_ptrX += axis(SDL_GAMEPAD_AXIS_RIGHTX) * 0.04f;
    g_ptrY += axis(SDL_GAMEPAD_AXIS_RIGHTY) * 0.04f;
    g_ptrX = g_ptrX > 1 ? 1 : g_ptrX < -1 ? -1 : g_ptrX;
    g_ptrY = g_ptrY > 1 ? 1 : g_ptrY < -1 ? -1 : g_ptrY;
    st.ptrX = g_ptrX; st.ptrY = g_ptrY;
    input_set_live(st);
}

// mouse / touch position in the window -> pointer position on the game picture
void pointer_from_window(float wx, float wy) {
    float x = 0, y = 0;
    if (g_gl) {   // the picture is letterboxed to g_aspect in the middle of the window
        int ww = 1, wh = 1; SDL_GetWindowSize(g_window, &ww, &wh);
        float vw = (float)ww, vh = ww / g_aspect;
        if (vh > wh) { vh = (float)wh; vw = wh * g_aspect; }
        float px = (wx - (ww - vw) / 2) / vw, py = (wy - (wh - vh) / 2) / vh;
        g_ptrX = std::fmin(1.f, std::fmax(-1.f, px * 2 - 1)); g_ptrY = std::fmin(1.f, std::fmax(-1.f, py * 2 - 1));
        return;
    }
    SDL_RenderCoordinatesFromWindow(g_renderer, wx, wy, &x, &y);
    int lw = 640, lh = 480; SDL_RendererLogicalPresentation mode;
    SDL_GetRenderLogicalPresentation(g_renderer, &lw, &lh, &mode);
    if (lw <= 0 || lh <= 0) return;
    g_ptrX = x / lw * 2 - 1; g_ptrY = y / lh * 2 - 1;
    g_ptrX = g_ptrX > 1 ? 1 : g_ptrX < -1 ? -1 : g_ptrX;
    g_ptrY = g_ptrY > 1 ? 1 : g_ptrY < -1 ? -1 : g_ptrY;
}
}

static bool try_gl_window() {
    const char* r = std::getenv("G2_RENDERER");
    if (r && std::string(r) == "software") return false;
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 3);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 3);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_CORE);
    extern bool widescreen_enabled();
    g_aspect = widescreen_enabled() ? 16.0f / 9.0f : 4.0f / 3.0f;
    g_window = SDL_CreateWindow("Super Mario Galaxy 2 (recomp, work in progress)", 1280, widescreen_enabled() ? 720 : 960,
                                SDL_WINDOW_RESIZABLE | SDL_WINDOW_OPENGL | SDL_WINDOW_HIGH_PIXEL_DENSITY);
    if (!g_window) return false;
    g_glctx = SDL_GL_CreateContext(g_window);
    if (!g_glctx || !SDL_GL_MakeCurrent(g_window, g_glctx) || !gx_gpu_start()) {
        if (g_glctx) SDL_GL_DestroyContext(g_glctx);
        SDL_DestroyWindow(g_window); g_window = nullptr; g_glctx = nullptr;
        return false;
    }
    // G2_VSYNC=1 waits for the screen; by default the game paces itself.
    SDL_GL_SetSwapInterval(std::getenv("G2_VSYNC") ? 1 : 0);
    g_gl = true;
    {   int pw = 1, ph = 1; SDL_GetWindowSizeInPixels(g_window, &pw, &ph); g_pixW = pw; g_pixH = ph; }
    // A second context, sharing textures, for the thread that shows pictures.
    static SDL_GLContext presentCtx = nullptr;
    SDL_GL_SetAttribute(SDL_GL_SHARE_WITH_CURRENT_CONTEXT, 1);
    presentCtx = SDL_GL_CreateContext(g_window);
    SDL_GL_SetAttribute(SDL_GL_SHARE_WITH_CURRENT_CONTEXT, 0);
    if (presentCtx) SDL_GL_SetSwapInterval(std::getenv("G2_VSYNC") ? 1 : 0);
    // hand OpenGL to the drawing thread
    SDL_GL_MakeCurrent(g_window, nullptr);
    if (gx_thread_start([] { SDL_GL_MakeCurrent(g_window, g_glctx); })) {
        g_glThread = true;
        if (presentCtx)
            gpu_present_thread_start([] { SDL_GL_MakeCurrent(g_window, presentCtx); },
                                     [] { SDL_GL_SwapWindow(g_window); },
                                     [](int* w, int* h, float* a) { *w = g_pixW; *h = g_pixH; *a = g_aspect; });
        else
            gpu_set_present_hook([] { gpu_present(g_pixW, g_pixH, g_aspect); SDL_GL_SwapWindow(g_window); });
    } else SDL_GL_MakeCurrent(g_window, g_glctx);
    return true;
}

bool window_init() {
    if (std::getenv("G2_NO_WINDOW")) {
        const char* r = std::getenv("G2_RENDERER");
        if (r && std::string(r) == "gpu" && gx_gpu_start_headless()) {   // benchmarks without a window
            gpu_headless_release();
            if (!gx_thread_start([] { gpu_headless_bind(); })) gpu_headless_bind();
        }
        return false;
    }
    if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_GAMEPAD)) {
        std::fprintf(stderr, "[window] no window (SDL_Init failed: %s)\n", SDL_GetError());
        return false;
    }
    if (try_gl_window()) {
        g_enabled = true;
        open_first_gamepad();
        std::fprintf(stderr, "[window] window open (graphics chip, OpenGL)\n");
        return true;
    }
    g_window = SDL_CreateWindow("Super Mario Galaxy 2 (recomp, work in progress)", 1280, 960, SDL_WINDOW_RESIZABLE);
    if (!g_window) { std::fprintf(stderr, "[window] could not create a window: %s\n", SDL_GetError()); return false; }
    g_renderer = SDL_CreateRenderer(g_window, nullptr);
    if (!g_renderer) { std::fprintf(stderr, "[window] could not create a renderer: %s\n", SDL_GetError()); return false; }
    SDL_SetRenderVSync(g_renderer, 0);   // the game paces itself with its own 60 Hz video interrupt
    // The game draws 16:9 squeezed into the Wii's 640-pixel-wide picture (like on a
    // widescreen TV); stretching it to a 16:9 shape here undoes the squeeze.
    extern bool widescreen_enabled();
    if (widescreen_enabled()) { SDL_SetWindowSize(g_window, 1280, 720); SDL_SetRenderLogicalPresentation(g_renderer, 854, 480, SDL_LOGICAL_PRESENTATION_LETTERBOX); }
    else SDL_SetRenderLogicalPresentation(g_renderer, 640, 480, SDL_LOGICAL_PRESENTATION_LETTERBOX);
    g_enabled = true;
    open_first_gamepad();
    std::fprintf(stderr, "[window] window open (%s)\n", SDL_GetRendererName(g_renderer));
    return true;
}

// Called once per video frame from the video interrupt.
void window_present() {
    if (!g_enabled) { input_frame(); return; }
    SDL_Event e;
    while (SDL_PollEvent(&e)) {
        if (e.type == SDL_EVENT_QUIT) { std::fprintf(stderr, "[window] closed\n"); std::exit(0); }
        if (e.type == SDL_EVENT_GAMEPAD_ADDED) open_first_gamepad();
        if (e.type == SDL_EVENT_GAMEPAD_REMOVED && g_pad && e.gdevice.which == SDL_GetGamepadID(g_pad)) {
            SDL_CloseGamepad(g_pad); g_pad = nullptr; open_first_gamepad();
        }
        if (e.type == SDL_EVENT_MOUSE_MOTION) pointer_from_window(e.motion.x, e.motion.y);
        if (e.type == SDL_EVENT_MOUSE_BUTTON_DOWN && e.button.button == SDL_BUTTON_LEFT) { pointer_from_window(e.button.x, e.button.y); g_mouseDown = true; }
        if (e.type == SDL_EVENT_MOUSE_BUTTON_UP && e.button.button == SDL_BUTTON_LEFT) g_mouseDown = false;
        if (e.type == SDL_EVENT_KEY_DOWN && e.key.key == SDLK_F11)
            SDL_SetWindowFullscreen(g_window, !(SDL_GetWindowFlags(g_window) & SDL_WINDOW_FULLSCREEN));
    }
    read_controls();
    input_frame();
    if (g_gl) {
        int pw = 1, ph = 1; SDL_GetWindowSizeInPixels(g_window, &pw, &ph);
        g_pixW = pw; g_pixH = ph;
        if (!g_glThread) { gpu_present(pw, ph, g_aspect); SDL_GL_SwapWindow(g_window); }
        return;
    }
    const RenderStats& rs = render_stats();
    if (rs.lastXfb && rs.lastXfbWidth && rs.lastXfbHeight) {
        int w = (int)rs.lastXfbWidth, h = (int)rs.lastXfbHeight;
        if (w != g_texW || h != g_texH) {
            if (g_texture) SDL_DestroyTexture(g_texture);
            g_texture = SDL_CreateTexture(g_renderer, SDL_PIXELFORMAT_RGBA8888, SDL_TEXTUREACCESS_STREAMING, w, h);
            SDL_SetTextureScaleMode(g_texture, SDL_SCALEMODE_LINEAR);
            g_texW = w; g_texH = h;
            g_pixels.resize((size_t)w * h);
        }
        render_xfb_to_rgba(rs.lastXfb, (uint32_t)w, (uint32_t)h, rs.lastXfbStride, g_pixels.data());
        SDL_UpdateTexture(g_texture, nullptr, g_pixels.data(), w * 4);
    }
    SDL_SetRenderDrawColor(g_renderer, 0, 0, 0, 255);
    SDL_RenderClear(g_renderer);
    if (g_texture) SDL_RenderTexture(g_renderer, g_texture, nullptr, nullptr);
    SDL_RenderPresent(g_renderer);
}
