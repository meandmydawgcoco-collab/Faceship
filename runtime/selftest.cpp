// selftest.cpp - "galaxy2 --gx-selftest": checks the software renderer without
// the game. It sends its own GPU commands (a few coloured shapes) through the
// same command reader the game uses, copies the result to an XFB in memory,
// checks some pixels and saves gx_selftest.bmp.
#include "ppc.h"
#include "gx.h"
#include "gx_render.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

static void b8(uint8_t v) { gx_fifo_write(v, 1); }
static void b16(uint16_t v) { gx_fifo_write(v, 2); }
static void b32(uint32_t v) { gx_fifo_write(v, 4); }
static void bf(float f) { uint32_t u; std::memcpy(&u, &f, 4); b32(u); }
static void cpw(uint8_t reg, uint32_t v) { b8(0x08); b8(reg); b32(v); }
static void bpw(uint8_t reg, uint32_t v) { b8(0x61); b32((uint32_t)reg << 24 | (v & 0xFFFFFF)); }
static void xfw(uint16_t addr, std::initializer_list<uint32_t> vals) {
    b8(0x10); b32(((uint32_t)(vals.size() - 1) << 16) | addr);
    for (uint32_t v : vals) b32(v);
}
static uint32_t fu(float f) { uint32_t u; std::memcpy(&u, &f, 4); return u; }

static void vtx(float x, float y, float z, uint32_t rgba) { bf(x); bf(y); bf(z); b32(rgba); }

void save_bmp(const char* path, const uint32_t* px, int w, int h) {
    FILE* f = std::fopen(path, "wb"); if (!f) return;
    int row = w * 3, pad = (4 - row % 4) % 4, size = 54 + (row + pad) * h;
    uint8_t hdr[54] = {'B', 'M'};
    auto put = [&](int o, uint32_t v) { for (int i = 0; i < 4; i++) hdr[o + i] = (uint8_t)(v >> (8 * i)); };
    put(2, (uint32_t)size); put(10, 54); put(14, 40); put(18, (uint32_t)w); put(22, (uint32_t)h);
    hdr[26] = 1; hdr[28] = 24;
    std::fwrite(hdr, 1, 54, f);
    for (int y = h - 1; y >= 0; y--) {
        for (int x = 0; x < w; x++) { uint32_t p = px[y * w + x]; uint8_t bgr[3] = {(uint8_t)(p >> 8), (uint8_t)(p >> 16), (uint8_t)(p >> 24)}; std::fwrite(bgr, 1, 3, f); }
        for (int i = 0; i < pad; i++) std::fputc(0, f);
    }
    std::fclose(f);
}

// ---------------------------------------------------------------- textured tests
// Writes small checkerboard textures of my own in Wii tile layouts, draws them
// with "texture x vertex colour", and checks the result.
static uint16_t to565(int r, int g, int b) { return (uint16_t)((r >> 3) << 11 | (g >> 2) << 5 | (b >> 3)); }
static bool checker(int x, int y) { return ((x / 4) + (y / 4)) & 1; }

static void write_rgb565(uint32_t addr, int w, int h) {   // 4x4 tiles, 2 bytes per pixel
    for (int by = 0; by < h; by += 4) for (int bx = 0; bx < w; bx += 4)
        for (int y = 0; y < 4; y++) for (int x = 0; x < 4; x++) {
            bool c = checker(bx + x, by + y);
            st16(addr, c ? to565(255, 200, 0) : to565(0, 80, 255)); addr += 2;
        }
}
static void write_i8(uint32_t addr, int w, int h) {       // 8x4 tiles, 1 byte per pixel
    for (int by = 0; by < h; by += 4) for (int bx = 0; bx < w; bx += 8)
        for (int y = 0; y < 4; y++) for (int x = 0; x < 8; x++) { st8(addr, checker(bx + x, by + y) ? 230 : 40); addr++; }
}
static void write_c8(uint32_t addr, int w, int h) {       // 8x4 tiles, palette index per pixel
    for (int by = 0; by < h; by += 4) for (int bx = 0; bx < w; bx += 8)
        for (int y = 0; y < 4; y++) for (int x = 0; x < 8; x++) { st8(addr, checker(bx + x, by + y) ? 1 : 2); addr++; }
}

static int textured_tests() {
    const uint32_t T565 = 0x80400000, TI8 = 0x80401000, TC8 = 0x80402000, PAL = 0x80403000;
    write_rgb565(T565, 16, 16); write_i8(TI8, 16, 16); write_c8(TC8, 16, 16);
    st16(PAL + 2, to565(255, 0, 0)); st16(PAL + 4, to565(255, 255, 255));        // palette: 1 = red, 2 = white
    bpw(0x64, (PAL & 0x1FFFFFFF) >> 5); bpw(0x65, (0x200) | (1 << 10));         // load 16 entries to TMEM 0x40000
    // vertex format 1: position XYZ float, colour RGBA8, texcoord 0 ST float
    cpw(0x50, (1u << 9) | (1u << 13)); cpw(0x60, 1u);
    cpw(0x71, 1u | (4u << 1) | (5u << 14) | (1u << 21) | (4u << 22));
    xfw(0x103F, {1});                                        // one texture coordinate
    xfw(0x1040, {(5u << 7)});                                // texgen 0 = texcoord 0 x matrix
    xfw(0x1018, {(10u << 6)});                               // texture 0 uses matrix 10
    xfw(10 * 4, {fu(1), 0, 0, 0,  0, fu(1), 0, 0});           // identity texture matrix
    bpw(0x28, 0 | (0 << 3) | (1 << 6) | (0 << 7) | (0x3F << 12));   // stage 0: texmap 0, coord 0, colour 0
    bpw(0xC0, (15 << 12) | (8 << 8) | (10 << 4) | 15 | (1 << 19));  // colour = TEXC x RASC
    bpw(0xC1, (7 << 13) | (4 << 10) | (5 << 7) | (7 << 4) | (1 << 19)); // alpha = TEXA x RASA
    // clear
    bpw(0x4B, 0x00200000 >> 5); bpw(0x52, (1 << 11));
    struct Q { uint32_t addr; uint32_t fmt; float x; uint32_t tint; };
    Q quads[3] = { {T565, 4, 40, 0xFFFFFFFF}, {TI8, 1, 240, 0x80FF80FF}, {TC8, 9, 440, 0xFFFFFFFF} };
    for (auto& q : quads) {
        bpw(0x80, 1 | (1 << 2));                              // repeat in S and T
        bpw(0x88, 15 | (15 << 10) | (q.fmt << 20));          // 16x16
        bpw(0x94, (q.addr & 0x1FFFFFFF) >> 5);
        bpw(0x98, 0x200 >> 0 | (1 << 10));                   // palette at TMEM 0x40000, RGB565
        b8(0x80 | 1); b16(4);
        auto v = [&](float x, float y, float s, float t) { bf(x); bf(y); bf(-0.5f); b32(q.tint); bf(s); bf(t); };
        v(q.x, 120, 0, 0); v(q.x + 160, 120, 2, 0); v(q.x + 160, 280, 2, 2); v(q.x, 280, 0, 2);   // 2x2 repeats
    }
    uint32_t xfb = 0x80300000;
    bpw(0x4B, (xfb & 0x1FFFFFFF) >> 5); bpw(0x52, (1 << 14));
    std::vector<uint32_t> img(640 * 480);
    render_xfb_to_rgba(xfb, 640, 480, 640 * 2, img.data());
    save_bmp("gx_selftest_textures.bmp", img.data(), 640, 480);
    // 16 texels over 80 pixels: each 4-texel checker square is 20 pixels
    auto near = [](uint32_t p, int r, int g, int b) {
        int pr = p >> 24, pg = (p >> 16) & 255, pb = (p >> 8) & 255;
        return std::abs(pr - r) < 45 && std::abs(pg - g) < 45 && std::abs(pb - b) < 45;
    };
    struct Check { int x, y, r, g, b; const char* what; } checks[] = {
        {50, 130, 0, 80, 255,     "RGB565 texture, blue square"},
        {70, 130, 255, 200, 0,    "RGB565 texture, yellow square"},
        {130, 210, 0, 80, 255,    "RGB565 texture repeats"},
        {250, 130, 20, 40, 20,    "I8 texture, dark square, green tint"},
        {270, 130, 115, 230, 115, "I8 texture, light square, green tint"},
        {450, 130, 255, 255, 255, "C8 palette texture, white"},
        {470, 130, 255, 0, 0,     "C8 palette texture, red"},
    };
    int fails = 0;
    for (auto& c : checks) {
        uint32_t p = img[c.y * 640 + c.x];
        bool ok = near(p, c.r, c.g, c.b);
        fails += !ok;
        std::printf("  %-48s %s (got %02X%02X%02X)\n", c.what, ok ? "OK" : "WRONG", p >> 24, (p >> 16) & 255, (p >> 8) & 255);
    }
    return fails;
}

// ---------------------------------------------------------------- lighting test
static int lighting_tests() {
    // vertex format 2: position XYZ float, normal XYZ float
    cpw(0x50, (1u << 9) | (1u << 11)); cpw(0x60, 0);
    cpw(0x72, 1u | (4u << 1) | (4u << 10));
    xfw(0x103F, {0});
    bpw(0x28, 0x3F | (0 << 7) | (0x3F << 12));               // stage 0: no texture, colour channel 0
    bpw(0xC0, (15 << 12) | (15 << 8) | (15 << 4) | 10 | (1 << 19));
    bpw(0xC1, (7 << 13) | (7 << 10) | (7 << 7) | (5 << 4) | (1 << 19));
    xfw(0x0400, {fu(1), 0, 0, 0, fu(1), 0, 0, 0, fu(1)});    // identity normal matrix 0
    xfw(0x100A, {0x303030FF});                               // ambient: dark grey
    xfw(0x100C, {0xFFFFFFFF});                               // material: white
    // light 0: white, far away towards the viewer (+z), no attenuation
    xfw(0x0600 + 3, {0xFFFFFFFF});
    xfw(0x0600 + 10, {0, 0, fu(100000.0f)});
    // channel 0: material from register, lighting on, light 0, clamped diffuse
    xfw(0x100E, {(1u << 1) | (1u << 2) | (2u << 7)});
    xfw(0x1010, {0});
    bpw(0x4B, 0x00200000 >> 5); bpw(0x52, (1 << 11));      // clear
    auto quad = [&](float x0, float nx, float ny, float nz) {
        b8(0x80 | 2); b16(4);
        float xs[4] = {x0, x0 + 150, x0 + 150, x0}, ys[4] = {150, 150, 300, 300};
        for (int i = 0; i < 4; i++) { bf(xs[i]); bf(ys[i]); bf(-0.5f); bf(nx); bf(ny); bf(nz); }
    };
    quad(40, 0, 0, 1);       // faces the light: full white
    quad(240, 0, 0, -1);     // faces away: ambient only
    xfw(0x0600 + 3, {0xFF4000FF});                           // light 0 turns orange
    quad(440, 0, 0, 1);
    uint32_t xfb = 0x80300000;
    bpw(0x4B, (xfb & 0x1FFFFFFF) >> 5); bpw(0x52, (1 << 14));
    std::vector<uint32_t> img(640 * 480);
    render_xfb_to_rgba(xfb, 640, 480, 640 * 2, img.data());
    save_bmp("gx_selftest_lighting.bmp", img.data(), 640, 480);
    auto near = [](uint32_t p, int r, int g, int b) {
        int pr = p >> 24, pg = (p >> 16) & 255, pb = (p >> 8) & 255;
        return std::abs(pr - r) < 40 && std::abs(pg - g) < 40 && std::abs(pb - b) < 40;
    };
    struct Check { int x, y, r, g, b; const char* what; } checks[] = {
        {100, 220, 255, 255, 255, "lit side: white"},
        {300, 220, 0x30, 0x30, 0x30, "unlit side: ambient grey"},
        {500, 220, 255, 0x70, 0x30, "orange light (+ grey ambient)"},
    };
    int fails = 0;
    for (auto& c : checks) {
        uint32_t p = img[c.y * 640 + c.x];
        bool ok = near(p, c.r, c.g, c.b);
        fails += !ok;
        std::printf("  %-48s %s (got %02X%02X%02X)\n", c.what, ok ? "OK" : "WRONG", p >> 24, (p >> 16) & 255, (p >> 8) & 255);
    }
    return fails;
}

int gx_selftest() {
    // vertex format 0: position XYZ float, colour 0 RGBA8, both sent directly
    cpw(0x50, (1u << 9) | (1u << 13));
    cpw(0x60, 0);
    cpw(0x70, (1u) | (4u << 1) | (5u << 14));
    // identity position matrix 0
    xfw(0x0000, {fu(1), 0, 0, 0,  0, fu(1), 0, 0,  0, 0, fu(1), 0});
    xfw(0x1018, {0});
    // orthographic projection: x 0..640, y 0..480 (down); depth z in 0..-1 maps to near..far
    xfw(0x1020, {fu(2.0f / 640), fu(-1), fu(-2.0f / 480), fu(1), fu(-1), fu(-1), 1});   // near=0 far=1, as GXSetOrtho computes
    // viewport 640x480
    xfw(0x101A, {fu(320), fu(-240), fu(16777215.0f), fu(320 + 342), fu(240 + 342), fu(16777215.0f)});
    bpw(0x20, (342u) | (342u << 12));                       // scissor top-left
    bpw(0x21, (342u + 479) | ((342u + 639) << 12));         // scissor bottom-right (y low, x high)
    bpw(0x40, 1 | (3 << 1) | (1 << 4));                     // depth test <=, write depth
    bpw(0x41, (1 << 3) | (1 << 4));                         // write colour and alpha
    bpw(0x00, 0);                                            // no culling, 1 TEV stage, no textures
    // defaults the game's graphics library sets: colour channel 0 = vertex colour,
    // TEV stage 0 passes the vertex colour through, alpha test always passes
    xfw(0x1009, {1});                                        // one colour channel
    xfw(0x100E, {1}); xfw(0x1010, {1});                      // colour/alpha from the vertex
    xfw(0x103F, {0});                                        // no texture coordinates
    bpw(0x28, 0x3F | (0 << 7) | (0x3F << 12));               // stage 0: no texture, colour channel 0
    bpw(0xC0, (15 << 12) | (15 << 8) | (15 << 4) | 10 | (1 << 19));   // colour = RASC
    bpw(0xC1, (7 << 13) | (7 << 10) | (7 << 7) | (5 << 4) | (1 << 19)); // alpha = RASA
    bpw(0xF3, (7 << 16) | (7 << 19));                        // alpha test: always
    // clear the EFB to dark blue by doing a clearing copy into a scratch buffer
    bpw(0x4F, (0xFF << 8) | 0x10);                          // alpha FF, red 10
    bpw(0x50, (0x18 << 8) | 0x40);                          // green 18, blue 40
    bpw(0x51, 0xFFFFFF);                                     // far depth
    bpw(0x49, 0); bpw(0x4A, (639) | (479 << 10));
    bpw(0x4B, 0x00200000 >> 5); bpw(0x4D, (640 * 2) >> 5);
    bpw(0x52, (1 << 11));                                    // copy (to texture) + clear
    // a red triangle, a green square in front of it, a blue/yellow gradient triangle
    b8(0x90 | 0); b16(3);
    vtx(100, 100, -0.5f, 0xE02020FF); vtx(300, 100, -0.5f, 0xE02020FF); vtx(200, 300, -0.5f, 0xE02020FF);
    b8(0x80 | 0); b16(4);
    vtx(220, 180, -0.2f, 0x20C040FF); vtx(380, 180, -0.2f, 0x20C040FF); vtx(380, 340, -0.2f, 0x20C040FF); vtx(220, 340, -0.2f, 0x20C040FF);
    b8(0x90 | 0); b16(3);
    vtx(400, 400, -0.8f, 0x2040FFFF); vtx(600, 380, -0.8f, 0xFFE020FF); vtx(500, 60, -0.8f, 0x2040FFFF);
    b8(0x61); b32((0x45u << 24) | 2);                          // draw done
    // copy EFB -> XFB at 0x00300000 (as the game does with GXCopyDisp)
    uint32_t xfb = 0x80300000;
    bpw(0x4B, (xfb & 0x1FFFFFFF) >> 5); bpw(0x4D, (640 * 2) >> 5); bpw(0x4E, 256);
    bpw(0x52, (1 << 14));
    const RenderStats& s = render_stats();
    std::vector<uint32_t> img(640 * 480);
    render_xfb_to_rgba(xfb, 640, 480, 640 * 2, img.data());
    save_bmp("gx_selftest.bmp", img.data(), 640, 480);
    // checks (YUV 4:2:2 blurs colours a little, so allow some slack)
    auto near = [](uint32_t p, int r, int g, int b) {
        int pr = p >> 24, pg = (p >> 16) & 255, pb = (p >> 8) & 255;
        return std::abs(pr - r) < 40 && std::abs(pg - g) < 40 && std::abs(pb - b) < 40;
    };
    struct Check { int x, y, r, g, b; const char* what; } checks[] = {
        {150, 130, 0xE0, 0x20, 0x20, "red triangle"},
        {300, 260, 0x20, 0xC0, 0x40, "green square, in front of the red triangle"},
        {230, 190, 0x20, 0xC0, 0x40, "overlap: green wins the depth test"},
        {20, 20, 0x10, 0x18, 0x40, "background clear colour"},
    };
    int fails = 0;
    for (auto& c : checks) {
        uint32_t p = img[c.y * 640 + c.x];
        bool ok = near(p, c.r, c.g, c.b);
        fails += !ok;
        std::printf("  %-48s %s (got %02X%02X%02X)\n", c.what, ok ? "OK" : "WRONG", p >> 24, (p >> 16) & 255, (p >> 8) & 255);
    }
    fails += textured_tests();
    fails += lighting_tests();
    std::printf("GPU self-test: %llu triangles, %llu XFB copies, %llu draw-done -> %s. Picture saved as gx_selftest.bmp\n",
                (unsigned long long)s.triangles, (unsigned long long)s.xfbCopies, (unsigned long long)g_gxStats.drawDones,
                fails ? "FAILED" : "PASSED");
    return fails ? 1 : 0;
}
