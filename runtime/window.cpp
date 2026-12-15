// window.cpp - shows the game's TV picture in a window (SDL3).
//
// 60 times a second, right after the video interrupt, the frame the game last
// copied to its TV buffer (XFB) is converted to RGB and drawn into the window,
// scaled to fit and kept at the TV's 4:3 shape (16:9 comes with the widescreen work).
// Set G2_NO_WINDOW=1 to run without a window.
#include "ppc.h"
#include "gx_render.h"
#include "window.h"
#include <SDL3/SDL.h>
#include <cstdio>
#include <cstdlib>
#include <vector>

namespace {
SDL_Window*   g_window = nullptr;
SDL_Renderer* g_renderer = nullptr;
SDL_Texture*  g_texture = nullptr;
int g_texW = 0, g_texH = 0;
bool g_enabled = false;
std::vector<uint32_t> g_pixels;
}

bool window_init() {
    if (std::getenv("G2_NO_WINDOW")) return false;
    if (!SDL_Init(SDL_INIT_VIDEO)) {
        std::fprintf(stderr, "[window] no window (SDL_Init failed: %s)\n", SDL_GetError());
        return false;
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
    std::fprintf(stderr, "[window] window open (%s)\n", SDL_GetRendererName(g_renderer));
    return true;
}

// Called once per video frame from the video interrupt.
void window_present() {
    if (!g_enabled) return;
    SDL_Event e;
    while (SDL_PollEvent(&e)) {
        if (e.type == SDL_EVENT_QUIT) { std::fprintf(stderr, "[window] closed\n"); std::exit(0); }
        if (e.type == SDL_EVENT_KEY_DOWN && e.key.key == SDLK_F11)
            SDL_SetWindowFullscreen(g_window, !(SDL_GetWindowFlags(g_window) & SDL_WINDOW_FULLSCREEN));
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
