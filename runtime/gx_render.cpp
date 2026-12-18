// gx_render.cpp - software renderer: the PC's CPU does the Wii GPU's job.
//
// Pipeline, in the same order as the Wii's GPU:
//   1. decode each vertex from the command stream (or from arrays in memory)
//   2. transform it with the game's position matrix, projection and viewport
//   3. rasterize triangles into the "EFB" (the GPU's 640x528 colour + depth buffer)
//   4. when the game asks for a copy, convert the EFB to the Wii's YUV format and
//      write it into game memory (the "XFB"), which the video unit then shows
// First version: vertex colours (or the material colour) only. No textures,
// lighting or TEV colour combining yet; those come next.
#include "ppc.h"
#include "gx.h"
#include "gx_render.h"
#include "gx_texture.h"
#include "raster_pool.h"
#include "gx_gpu.h"
static int g_dbgVtx = 0;
#include <cmath>
#include <cstdio>
#include <cstring>
#include <algorithm>
#include <cstdlib>
#include <vector>
#include <atomic>
#include <thread>
#include <chrono>
#if defined(__x86_64__) || defined(_M_X64)
#include <immintrin.h>
#define CPU_RELAX_R() _mm_pause()
#else
#define CPU_RELAX_R() ((void)0)
#endif

namespace {
// ---------------------------------------------------------------- GPU state
uint32_t cp[256];                 // command processor registers (vertex formats, arrays)
uint32_t xfMem[0x680];            // transform unit memory: matrices 0x000-0x5FF, lights 0x600-0x67F
uint32_t xfReg[0x60];             // transform unit registers 0x1000-0x105F
uint32_t bp[256];                 // pixel unit registers

float f_of(uint32_t u) { float f; std::memcpy(&f, &u, 4); return f; }

// ---------------------------------------------------------------- EFB
const int EFB_W = 640, EFB_H = 528;
uint32_t efbColor[EFB_W * EFB_H];  // 0xRRGGBBAA
float    efbDepth[EFB_W * EFB_H];  // 0 = near ... 1 = far

RenderStats stats;

// TEV registers (PREV, C0, C1, C2) and constant ("konst") colours, as R,G,B,A in 0..255
// (registers are signed 11-bit on the Wii, so they can go below 0 and above 255).
int tevReg[4][4];
int tevKonst[4][4];

// Power-on values the game normally overwrites: the four TEV swap tables are
// RGBA, RRRA, GGGA and BBBA (games often update only part of these registers).
struct InitDefaults {
    InitDefaults() {
        bp[0xF6] = 0 | 1 << 2; bp[0xF7] = 2 | 3 << 2;
        bp[0xF8] = 0 | 0 << 2; bp[0xF9] = 0 | 3 << 2;
        bp[0xFA] = 1 | 1 << 2; bp[0xFB] = 1 | 3 << 2;
        bp[0xFC] = 2 | 2 << 2; bp[0xFD] = 2 | 3 << 2;
    }
} s_initDefaults;

struct Vtx {
    float x, y, z;              // screen position and depth (after transform)
    float invW;                 // 1/w, for perspective-correct texture coordinates
    float mx, my, mz;           // position in model space (texture generation can use it)
    uint8_t r, g, b, a;         // colour channel 0 (vertex colour or material)
    uint8_t c1[4];              // colour channel 1
    float s[8], t[8], q[8];     // texture coordinates after texture generation
    float raw[8][2];            // texture coordinates as sent by the game
    int texMtx[8];              // per-vertex texture matrix index (-1 = use the register)
    float nx, ny, nz;           // normal (model space)
    float gpos[4], gclip[2];    // for the GPU renderer: OpenGL clip position, distances to near/far
    uint8_t vcol[2][4];         // colours as sent with the vertex
    bool haveCol[2];
    bool valid;
};

// ---------------------------------------------------------------- vertex decoding
struct Reader {
    const uint8_t* p;
    uint8_t  u8()  { return *p++; }
    uint16_t u16() { uint16_t v = (uint16_t)(p[0] << 8 | p[1]); p += 2; return v; }
    uint32_t u32() { uint32_t v = (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3]; p += 4; return v; }
};

// 1 / 2^frac for every frac, the same exact powers of two the division gave, w/o a division per number
static const struct FracScales {
    float v[32];
    FracScales() { for (int i = 0; i < 32; i++) v[i] = 1.0f / (float)(1u << i); }
} kFrac;

float read_comp(Reader& r, uint32_t type, uint32_t frac) {
    float scale = kFrac.v[frac & 31];
    switch (type) {
        case 0: return r.u8() * scale;
        case 1: return (int8_t)r.u8() * scale;
        case 2: return r.u16() * scale;
        case 3: return (int16_t)r.u16() * scale;
        default: return f_of(r.u32());
    }
}
// Same, but reading from game memory (indexed arrays).
float mem_comp(uint32_t& a, uint32_t type, uint32_t frac) {
    float scale = kFrac.v[frac & 31];
    switch (type) {
        case 0: return ld8(a++) * scale;
        case 1: return (int8_t)ld8(a++) * scale;
        case 2: { float v = ld16(a) * scale; a += 2; return v; }
        case 3: { float v = (int16_t)ld16(a) * scale; a += 2; return v; }
        default: { float v = f_of(ld32(a)); a += 4; return v; }
    }
}
template <typename F> void read_color(uint32_t type, F&& byte, uint8_t out[4]) {
    switch (type) {
        case 0: { uint16_t v = (uint16_t)(byte() << 8 | byte());                          // RGB565
                  out[0] = (uint8_t)(((v >> 11) & 31) * 255 / 31); out[1] = (uint8_t)(((v >> 5) & 63) * 255 / 63);
                  out[2] = (uint8_t)((v & 31) * 255 / 31); out[3] = 255; break; }
        case 1: out[0] = byte(); out[1] = byte(); out[2] = byte(); out[3] = 255; break;   // RGB8
        case 2: out[0] = byte(); out[1] = byte(); out[2] = byte(); byte(); out[3] = 255; break; // RGBX8
        case 3: { uint16_t v = (uint16_t)(byte() << 8 | byte());                          // RGBA4
                  out[0] = (uint8_t)((v >> 12) * 17); out[1] = (uint8_t)(((v >> 8) & 15) * 17);
                  out[2] = (uint8_t)(((v >> 4) & 15) * 17); out[3] = (uint8_t)((v & 15) * 17); break; }
        case 4: { uint32_t v = (uint32_t)byte() << 16; v |= (uint32_t)byte() << 8; v |= byte();   // RGBA6
                  out[0] = (uint8_t)(((v >> 18) & 63) * 255 / 63); out[1] = (uint8_t)(((v >> 12) & 63) * 255 / 63);
                  out[2] = (uint8_t)(((v >> 6) & 63) * 255 / 63); out[3] = (uint8_t)((v & 63) * 255 / 63); break; }
        default: out[0] = byte(); out[1] = byte(); out[2] = byte(); out[3] = byte(); break;  // RGBA8
    }
}

// Read one vertex from the stream: position and colour 0; everything else is skipped.
void decode_vertex(Reader& r, int fmt, int& pnIdxOut, Vtx& v) {
    uint32_t lo = cp[0x50], hi = cp[0x60], va = cp[0x70 + fmt], vb = cp[0x80 + fmt], vc = cp[0x90 + fmt];
    v.valid = true;
    v.r = v.g = v.b = v.a = 255;
    v.c1[0] = v.c1[1] = v.c1[2] = v.c1[3] = 255;
    pnIdxOut = -1;
    if (lo & 1) pnIdxOut = r.u8();
    for (int i = 0; i < 8; i++) v.texMtx[i] = ((lo >> (1 + i)) & 1) ? (int)r.u8() : -1;
    auto idx = [&](uint32_t mode) -> int { return mode == 2 ? r.u8() : r.u16(); };
    // position (array 0)
    {
        uint32_t mode = (lo >> 9) & 3, n = (va & 1) ? 3 : 2, type = (va >> 1) & 7, frac = (va >> 4) & 31;
        float c[3] = {0, 0, 0};
        if (mode == 1) for (uint32_t i = 0; i < n; i++) c[i] = read_comp(r, type, frac);
        else if (mode >= 2) {
            uint32_t a = cp[0xA0] + (uint32_t)idx(mode) * cp[0xB0];
            for (uint32_t i = 0; i < n; i++) c[i] = mem_comp(a, type, frac);
        }
        v.x = c[0]; v.y = c[1]; v.z = c[2];
        v.mx = c[0]; v.my = c[1]; v.mz = c[2];
    }
    // normal (skipped)
    {
        uint32_t mode = (lo >> 11) & 3; bool nbt = (va >> 9) & 1, idx3 = (va >> 31) & 1; uint32_t type = (va >> 10) & 7;
        uint32_t nfrac = type == 1 ? 6 : type == 3 ? 14 : 0;   // normals: s8 = x/64, s16 = x/16384
        float nv[9] = {0, 0, 1};
        if (mode == 1) { int n = nbt ? 9 : 3; for (int i = 0; i < n; i++) nv[i] = read_comp(r, type, nfrac); }
        else if (mode >= 2) {
            int n = (nbt && idx3) ? 3 : 1;
            for (int i = 0; i < n; i++) {
                uint32_t a = cp[0xA1] + (uint32_t)idx(mode) * cp[0xB1];
                if (i == 0) for (int k = 0; k < 3; k++) nv[k] = mem_comp(a, type, nfrac);
            }
        }
        v.nx = nv[0]; v.ny = nv[1]; v.nz = nv[2];
    }
    // colour 0 (array 2) and colour 1 (array 3)
    for (int ci = 0; ci < 2; ci++) {
        uint32_t mode = (lo >> (13 + 2 * ci)) & 3, type = (va >> (14 + 4 * ci)) & 7;
        uint8_t col[4] = {255, 255, 255, 255};
        if (mode == 1) read_color(type, [&]() { return r.u8(); }, col);
        else if (mode >= 2) {
            uint32_t a = cp[0xA2 + ci] + (uint32_t)idx(mode) * cp[0xB2 + ci];
            read_color(type, [&]() { return ld8(a++); }, col);
        }
        std::memcpy(v.vcol[ci], col, 4);
        v.haveCol[ci] = mode != 0;
    }
    // texture coordinates (skipped)
    uint32_t tc[8] = { (va >> 21) & 1, vb & 1, (vb >> 9) & 1, (vb >> 18) & 1, (vb >> 27) & 1, (vc >> 5) & 1, (vc >> 14) & 1, (vc >> 23) & 1 };
    uint32_t tt[8] = { (va >> 22) & 7, (vb >> 1) & 7, (vb >> 10) & 7, (vb >> 19) & 7, (vb >> 28) & 7, (vc >> 6) & 7, (vc >> 15) & 7, (vc >> 24) & 7 };
    uint32_t tf[8] = { (va >> 25) & 31, (vb >> 4) & 31, (vb >> 13) & 31, (vb >> 22) & 31, vc & 31, (vc >> 9) & 31, (vc >> 18) & 31, (vc >> 27) & 31 };
    for (int i = 0; i < 8; i++) {
        uint32_t mode = (hi >> (2 * i)) & 3, n = tc[i] ? 2u : 1u;
        v.raw[i][0] = v.raw[i][1] = 0;
        if (mode == 1) for (uint32_t k = 0; k < n; k++) v.raw[i][k] = read_comp(r, tt[i], tf[i]);
        else if (mode >= 2) {
            uint32_t a = cp[0xA4 + i] + (uint32_t)idx(mode) * cp[0xB4 + i];
            for (uint32_t k = 0; k < n; k++) v.raw[i][k] = mem_comp(a, tt[i], tf[i]);
        }
    }
}

// ---------------------------------------------------------------- texture coordinate generation
// Each of up to 8 "texgens" (XF 0x1040+i) makes a coordinate from a source
// (a texture coordinate, the position, ...) multiplied by a texture matrix.
// xfMem / xfReg: the transform state to use (the live one, or a draw's own copy on a helper thread)
void texgen(Vtx& v, const uint32_t* xfMem = ::xfMem, const uint32_t* xfReg = ::xfReg) {
    uint32_t n = xfReg[0x3F] & 15;
    for (uint32_t i = 0; i < 8; i++) {
        v.s[i] = v.t[i] = 0; v.q[i] = 1;
        if (i >= n) continue;
        uint32_t g = xfReg[0x40 + i];
        bool stq = (g >> 1) & 1;
        uint32_t src = (g >> 7) & 31;
        float in[4] = {0, 0, 1, 1};
        if (src == 0) { in[0] = v.mx; in[1] = v.my; in[2] = v.mz; }                         // position
        else if (src == 1 || src == 3 || src == 4) { in[0] = v.nx; in[1] = v.ny; in[2] = v.nz; }   // normal (binormals: normal for now)
        else if (src >= 5 && src <= 12) { in[0] = v.raw[src - 5][0]; in[1] = v.raw[src - 5][1]; }
        if (!((g >> 2) & 1)) in[2] = 1.0f;   // input form "AB11": the third input is 1
        uint32_t type = (g >> 4) & 7;
        if (type == 1) {   // emboss: the coordinate of an earlier texgen (the light offset is left out)
            uint32_t from = (g >> 12) & 7;
            if (from < i) { v.s[i] = v.s[from]; v.t[i] = v.t[from]; v.q[i] = v.q[from]; }
            continue;
        }
        if (type == 2 || type == 3) {   // colour channel 0 / 1 red and green as s and t
            const uint8_t* c = type == 2 ? &v.r : v.c1;
            v.s[i] = c[0] / 255.0f; v.t[i] = c[1] / 255.0f; v.q[i] = 1.0f;
            continue;
        }
        int idx = v.texMtx[i];
        if (idx < 0) idx = i < 4 ? (int)((xfReg[0x18] >> (6 + 6 * i)) & 63) : (int)((xfReg[0x19] >> (6 * (i - 4))) & 63);
        const uint32_t* M = &xfMem[(idx * 4) & 0x3FF];
        float s0 = f_of(M[0]) * in[0] + f_of(M[1]) * in[1] + f_of(M[2]) * in[2] + f_of(M[3]) * in[3];
        float t0 = f_of(M[4]) * in[0] + f_of(M[5]) * in[1] + f_of(M[6]) * in[2] + f_of(M[7]) * in[3];
        float q0 = stq ? f_of(M[8]) * in[0] + f_of(M[9]) * in[1] + f_of(M[10]) * in[2] + f_of(M[11]) * in[3] : 1.0f;
        if (xfReg[0x12] & 1) {   // "dual texture transform": optional normalise, then a post matrix (XF 0x500+)
            uint32_t post = xfReg[0x50 + i];
            float a0 = s0, a1 = t0, a2 = stq ? q0 : 1.0f;
            if ((post >> 8) & 1) {
                float l = std::sqrt(a0 * a0 + a1 * a1 + a2 * a2);
                if (l > 1e-12f) { a0 /= l; a1 /= l; a2 /= l; }
            }
            const uint32_t* P = &xfMem[0x500 + ((post & 63) * 4) % 0x100];
            s0 = f_of(P[0]) * a0 + f_of(P[1]) * a1 + f_of(P[2]) * a2 + f_of(P[3]);
            t0 = f_of(P[4]) * a0 + f_of(P[5]) * a1 + f_of(P[6]) * a2 + f_of(P[7]);
            q0 = f_of(P[8]) * a0 + f_of(P[9]) * a1 + f_of(P[10]) * a2 + f_of(P[11]);
        }
        if (std::fabs(q0) < 1e-6f) q0 = 1e-6f;
        v.s[i] = s0; v.t[i] = t0; v.q[i] = q0;
    }
}

// ---------------------------------------------------------------- lighting
// Per-vertex lighting, as the Wii does it: for each colour channel,
//   colour = material x clamp(ambient + sum of lights(colour x diffuse x attenuation))
// Light data lives in XF memory 0x600 + 16 x light.
static void light_channels_ref(Vtx& v, float px, float py, float pz, float nx, float ny, float nz, const uint32_t* xfMem = ::xfMem, const uint32_t* xfReg = ::xfReg) {
    int numChans = (int)(xfReg[0x09] & 3); if (numChans < 1) numChans = 1; if (numChans > 2) numChans = 2;
    for (int ch = 0; ch < numChans; ch++) {
        uint8_t* out = ch == 0 ? &v.r : v.c1;
        for (int part = 0; part < 2; part++) {          // 0 = colour (RGB), 1 = alpha
            uint32_t ctl = xfReg[(part ? 0x10 : 0x0E) + ch];
            uint32_t matReg = xfReg[0x0C + ch], ambReg = xfReg[0x0A + ch];
            float mat[4], amb[4];
            for (int k = 0; k < 4; k++) {
                mat[k] = ((ctl & 1) && v.haveCol[ch]) ? v.vcol[ch][k] : (float)((matReg >> (24 - 8 * k)) & 255);
                amb[k] = (((ctl >> 6) & 1) && v.haveCol[ch]) ? v.vcol[ch][k] : (float)((ambReg >> (24 - 8 * k)) & 255);
            }
            float res[4];
            if (!((ctl >> 1) & 1)) { for (int k = 0; k < 4; k++) res[k] = mat[k]; }   // lighting off
            else {
                float acc[4]; for (int k = 0; k < 4; k++) acc[k] = amb[k] / 255.0f;
                uint32_t mask = ((ctl >> 2) & 15) | (((ctl >> 11) & 15) << 4);
                uint32_t diffFn = (ctl >> 7) & 3; bool attnOn = (ctl >> 9) & 1, spot = (ctl >> 10) & 1;
                for (int l = 0; l < 8; l++) {
                    if (!(mask & (1u << l))) continue;
                    const uint32_t* L = &xfMem[0x600 + 16 * l];
                    float lx = f_of(L[10]) - px, ly = f_of(L[11]) - py, lz = f_of(L[12]) - pz;
                    float d2 = lx * lx + ly * ly + lz * lz, d = std::sqrt(d2);
                    if (d > 1e-12f) { lx /= d; ly /= d; lz /= d; }
                    float dot = lx * nx + ly * ny + lz * nz;
                    float diff = diffFn == 0 ? 1.0f : diffFn == 1 ? dot : std::max(0.0f, dot);
                    float att = 1.0f;
                    if (attnOn) {
                        float a0 = f_of(L[4]), a1 = f_of(L[5]), a2 = f_of(L[6]), k0 = f_of(L[7]), k1 = f_of(L[8]), k2 = f_of(L[9]);
                        if (spot) {
                            float cosA = std::max(0.0f, -(lx * f_of(L[13]) + ly * f_of(L[14]) + lz * f_of(L[15])));
                            float denom = k0 + k1 * d + k2 * d2;
                            att = std::max(0.0f, a0 + a1 * cosA + a2 * cosA * cosA) / (denom > 1e-6f ? denom : 1e-6f);
                        } else {                                   // specular: half-angle based
                            float hx = f_of(L[13]), hy = f_of(L[14]), hz = f_of(L[15]);
                            float hl = std::sqrt(hx * hx + hy * hy + hz * hz); if (hl > 1e-6f) { hx /= hl; hy /= hl; hz /= hl; }
                            float c = std::max(0.0f, nx * hx + ny * hy + nz * hz);
                            float denom = k0 + k1 * c + k2 * c * c;
                            att = dot > 0 ? std::max(0.0f, a0 + a1 * c + a2 * c * c) / (denom > 1e-6f ? denom : 1e-6f) : 0.0f;
                        }
                    }
                    for (int k = 0; k < 4; k++) acc[k] += ((L[3] >> (24 - 8 * k)) & 255) / 255.0f * diff * att;
                }
                for (int k = 0; k < 4; k++) res[k] = mat[k] * std::clamp(acc[k], 0.0f, 1.0f);
            }
            if (part == 0) for (int k = 0; k < 3; k++) out[k] = (uint8_t)std::clamp(res[k], 0.0f, 255.0f);
            else out[3] = (uint8_t)std::clamp(res[3], 0.0f, 255.0f);
        }
    }
}

// Same as light_channels_ref, w/ each light's strength (diffuse x attenuation) worked out once per vertex for
// every channel part that uses the same lighting settings, instead of again for colour and alpha. The sums are
// added in the same order, so the colours come out exactly the same.
void light_channels(Vtx& v, float px, float py, float pz, float nx, float ny, float nz, const uint32_t* xfMem = ::xfMem, const uint32_t* xfReg = ::xfReg) {
    int numChans = (int)(xfReg[0x09] & 3); if (numChans < 1) numChans = 1; if (numChans > 2) numChans = 2;
    // the light strengths for up to 4 sets of settings (2 channels x colour and alpha)
    struct Lit { uint32_t key; float diff[8], att[8]; } lits[4]; int nlits = 0;
    auto strengths = [&](uint32_t ctl) -> const Lit& {
        uint32_t key = ctl & 0x7FBC;   // light mask, diffuse function, attenuation, spot (not the colour sources)
        for (int i = 0; i < nlits; i++) if (lits[i].key == key) return lits[i];
        Lit& o = lits[nlits++]; o.key = key;
        uint32_t mask = ((ctl >> 2) & 15) | (((ctl >> 11) & 15) << 4);
        uint32_t diffFn = (ctl >> 7) & 3; bool attnOn = (ctl >> 9) & 1, spot = (ctl >> 10) & 1;
        for (int l = 0; l < 8; l++) {
            if (!(mask & (1u << l))) continue;
            const uint32_t* L = &xfMem[0x600 + 16 * l];
            float lx = f_of(L[10]) - px, ly = f_of(L[11]) - py, lz = f_of(L[12]) - pz;
            float d2 = lx * lx + ly * ly + lz * lz, d = std::sqrt(d2);
            if (d > 1e-12f) { lx /= d; ly /= d; lz /= d; }
            float dot = lx * nx + ly * ny + lz * nz;
            float diff = diffFn == 0 ? 1.0f : diffFn == 1 ? dot : std::max(0.0f, dot);
            float att = 1.0f;
            if (attnOn) {
                float a0 = f_of(L[4]), a1 = f_of(L[5]), a2 = f_of(L[6]), k0 = f_of(L[7]), k1 = f_of(L[8]), k2 = f_of(L[9]);
                if (spot) {
                    float cosA = std::max(0.0f, -(lx * f_of(L[13]) + ly * f_of(L[14]) + lz * f_of(L[15])));
                    float denom = k0 + k1 * d + k2 * d2;
                    att = std::max(0.0f, a0 + a1 * cosA + a2 * cosA * cosA) / (denom > 1e-6f ? denom : 1e-6f);
                } else {                                   // specular: half-angle based
                    float hx = f_of(L[13]), hy = f_of(L[14]), hz = f_of(L[15]);
                    float hl = std::sqrt(hx * hx + hy * hy + hz * hz); if (hl > 1e-6f) { hx /= hl; hy /= hl; hz /= hl; }
                    float c = std::max(0.0f, nx * hx + ny * hy + nz * hz);
                    float denom = k0 + k1 * c + k2 * c * c;
                    att = dot > 0 ? std::max(0.0f, a0 + a1 * c + a2 * c * c) / (denom > 1e-6f ? denom : 1e-6f) : 0.0f;
                }
            }
            o.diff[l] = diff; o.att[l] = att;
        }
        return o;
    };
    for (int ch = 0; ch < numChans; ch++) {
        uint8_t* out = ch == 0 ? &v.r : v.c1;
        for (int part = 0; part < 2; part++) {          // 0 = colour (RGB), 1 = alpha
            uint32_t ctl = xfReg[(part ? 0x10 : 0x0E) + ch];
            uint32_t matReg = xfReg[0x0C + ch], ambReg = xfReg[0x0A + ch];
            float mat[4], amb[4];
            for (int k = 0; k < 4; k++) {
                mat[k] = ((ctl & 1) && v.haveCol[ch]) ? v.vcol[ch][k] : (float)((matReg >> (24 - 8 * k)) & 255);
                amb[k] = (((ctl >> 6) & 1) && v.haveCol[ch]) ? v.vcol[ch][k] : (float)((ambReg >> (24 - 8 * k)) & 255);
            }
            float res[4];
            if (!((ctl >> 1) & 1)) { for (int k = 0; k < 4; k++) res[k] = mat[k]; }   // lighting off
            else {
                float acc[4]; for (int k = 0; k < 4; k++) acc[k] = amb[k] / 255.0f;
                uint32_t mask = ((ctl >> 2) & 15) | (((ctl >> 11) & 15) << 4);
                const Lit& lit = strengths(ctl);
                for (int l = 0; l < 8; l++) {
                    if (!(mask & (1u << l))) continue;
                    const uint32_t* L = &xfMem[0x600 + 16 * l];
                    float diff = lit.diff[l], att = lit.att[l];
                    for (int k = 0; k < 4; k++) acc[k] += ((L[3] >> (24 - 8 * k)) & 255) / 255.0f * diff * att;
                }
                for (int k = 0; k < 4; k++) res[k] = mat[k] * std::clamp(acc[k], 0.0f, 1.0f);
            }
            if (part == 0) for (int k = 0; k < 3; k++) out[k] = (uint8_t)std::clamp(res[k], 0.0f, 255.0f);
            else out[3] = (uint8_t)std::clamp(res[3], 0.0f, 255.0f);
        }
    }
    // G2_VTX_CHECK=1: works every vertex out the old way too and counts any colour that differs
    static const bool check = std::getenv("G2_VTX_CHECK") != nullptr;
    if (check) {
        static std::atomic<uint64_t> checked{0}, differ{0};
        Vtx old = v;
        light_channels_ref(old, px, py, pz, nx, ny, nz, xfMem, xfReg);
        bool same = old.r == v.r && old.g == v.g && old.b == v.b && old.a == v.a && std::memcmp(old.c1, v.c1, 4) == 0;
        if (!same) differ++;
        if (++checked % 1000000 == 0)
            std::fprintf(stderr, "[check] lighting: %llu vertices checked, %llu differ\n", (unsigned long long)checked.load(), (unsigned long long)differ.load());
    }
}

// ---------------------------------------------------------------- transform
void transform(Vtx& v, int pnIdx) {
    int m = pnIdx >= 0 ? pnIdx : (int)(xfReg[0x18] & 63);
    const uint32_t* M = &xfMem[(m * 4) & 0x3FF];
    float x = f_of(M[0]) * v.x + f_of(M[1]) * v.y + f_of(M[2])  * v.z + f_of(M[3]);
    float y = f_of(M[4]) * v.x + f_of(M[5]) * v.y + f_of(M[6])  * v.z + f_of(M[7]);
    float z = f_of(M[8]) * v.x + f_of(M[9]) * v.y + f_of(M[10]) * v.z + f_of(M[11]);
    {   // normal -> view space with the normal matrix (3x3 at XF 0x400 + 3 x index), then light
        bool lit = ((xfReg[0x0E] | xfReg[0x10] | xfReg[0x0F] | xfReg[0x11]) >> 1) & 1;
        if (!lit) { light_channels(v, x, y, z, 0, 0, 1); goto lit_done; }
        const uint32_t* N = &xfMem[0x400 + (m & 31) * 3];
        float nx = f_of(N[0]) * v.nx + f_of(N[1]) * v.ny + f_of(N[2]) * v.nz;
        float ny = f_of(N[3]) * v.nx + f_of(N[4]) * v.ny + f_of(N[5]) * v.nz;
        float nz = f_of(N[6]) * v.nx + f_of(N[7]) * v.ny + f_of(N[8]) * v.nz;
        float nl = std::sqrt(nx * nx + ny * ny + nz * nz);
        if (nl > 1e-12f) { nx /= nl; ny /= nl; nz /= nl; }
        light_channels(v, x, y, z, nx, ny, nz);
    }
lit_done:
    float p[6]; for (int i = 0; i < 6; i++) p[i] = f_of(xfReg[0x20 + i]);
    float cx, cy, cz, cw;
    if (xfReg[0x26] == 0) { cx = p[0] * x + p[1] * z; cy = p[2] * y + p[3] * z; cz = p[4] * z + p[5]; cw = -z; }
    else                  { cx = p[0] * x + p[1];     cy = p[2] * y + p[3];     cz = p[4] * z + p[5]; cw = 1.0f; }
    float wd = f_of(xfReg[0x1A]), ht = f_of(xfReg[0x1B]), zr = f_of(xfReg[0x1C]);
    float xo = f_of(xfReg[0x1D]), yo = f_of(xfReg[0x1E]), fz = f_of(xfReg[0x1F]);
    { if (g_dbgVtx > 0) { g_dbgVtx--; std::fprintf(stderr, "[vtx] pos %.4f %.4f %.4f  proj%s %.5g %.5g %.5g %.5g %.5g %.5g  vp z %.1f far %.1f  cz %.5g cw %.5g\n",
        x, y, z, xfReg[0x26] ? "(ortho)" : "", p[0], p[1], p[2], p[3], p[4], p[5], zr, fz, cz, cw); } }
    {   // GPU: the viewport as a clip-space transform (EFB row 0 = bottom of the render target)
        const float W = (float)EFB_W, H = (float)EFB_H, Z = 16777215.0f;
        v.gpos[0] = (2.0f * wd / W) * cx + (2.0f * (xo - 342.0f) / W - 1.0f) * cw;
        v.gpos[1] = (2.0f * ht / H) * cy + (2.0f * (yo - 342.0f) / H - 1.0f) * cw;
        v.gpos[2] = (2.0f * zr / Z) * cz + (2.0f * fz / Z - 1.0f) * cw;
        v.gpos[3] = cw;
        // the Wii keeps -w <= z <= 0; a little slack so geometry exactly on a plane (like the
        // full-screen quad that resets depth, at z = -w) is not lost to rounding
        float eps = 1e-5f * std::fabs(cw);
        v.gclip[0] = cz + cw + eps;
        v.gclip[1] = -cz + eps;
    }
    texgen(v);
    if (cw <= 1e-6f) { v.valid = false; return; }          // behind the camera (CPU renderer: no clipping yet)
    v.invW = 1.0f / cw;
    float nx = cx / cw, ny = cy / cw, nz = cz / cw;
    v.x = xo - 342.0f + wd * nx;
    v.y = yo - 342.0f + ht * ny;
    // The Wii maps depth to 0..16777215 as farZ + zRange * ndcZ; keep it as 0..1.
    v.z = (fz + zr * nz) / 16777215.0f;
}

// ---------------------------------------------------------------- rasterizer
bool depth_pass(float z, float old) {
    uint32_t zm = bp[0x40];
    if (!(zm & 1)) return true;
    switch ((zm >> 1) & 7) {
        case 0: return false; case 1: return z < old; case 2: return z == old; case 3: return z <= old;
        case 4: return z > old; case 5: return z != old; case 6: return z >= old; default: return true;
    }
}

// ---------------------------------------------------------------- TEV (colour combiner)
struct Pixel {
    float c0[4], c1[4];          // colour channels, 0..255
    float s[8], t[8];            // texture coordinates (already divided by q and w)
};

int wrap(int v, int size, uint32_t mode) {
    if (mode == 1) { v %= size; return v < 0 ? v + size : v; }                       // repeat
    if (mode == 2) { int p = size * 2; v %= p; if (v < 0) v += p; return v < size ? v : p - 1 - v; }  // mirror
    return v < 0 ? 0 : v >= size ? size - 1 : v;                                      // clamp
}

// The textures the current triangle uses, looked up once per triangle (not per
// pixel): the 8 texture maps' pixels, size and wrap modes.
struct TexSlot { const uint32_t* px = nullptr; int w = 1, h = 1; uint32_t wrapS = 0, wrapT = 0; };
TexSlot g_texSlots[8];

void prepare_textures() {
    int stages = (int)((bp[0x00] >> 10) & 15) + 1;
    bool want[8] = {};
    for (int i = 0; i < stages; i++) {
        uint32_t tref = bp[0x28 + i / 2] >> ((i & 1) ? 12 : 0);
        if ((tref >> 6) & 1) want[tref & 7] = true;
    }
    for (int m = 0; m < 8; m++) {
        TexSlot& ts = g_texSlots[m];
        ts = TexSlot{};
        if (!want[m]) continue;
        uint32_t mode0 = bp[m < 4 ? 0x80 + m : 0xA0 + m - 4];
        uint32_t img0  = bp[m < 4 ? 0x88 + m : 0xA8 + m - 4];
        uint32_t img3  = bp[m < 4 ? 0x94 + m : 0xB4 + m - 4];
        uint32_t tlut  = bp[m < 4 ? 0x98 + m : 0xB8 + m - 4];
        uint32_t w = (img0 & 0x3FF) + 1, h = ((img0 >> 10) & 0x3FF) + 1, fmt = (img0 >> 20) & 15;
        uint32_t addr = (img3 & 0xFFFFFF) << 5;
        if (!addr) continue;
        const DecodedTexture& tex = tex_decode(addr | 0x80000000u, fmt, w, h, (tlut & 0x3FF) << 9, (tlut >> 10) & 3);
        if (tex.pixels.size() < (size_t)w * h) continue;
        ts.px = tex.pixels.data(); ts.w = (int)w; ts.h = (int)h; ts.wrapS = mode0 & 3; ts.wrapT = (mode0 >> 2) & 3;
    }
}

void sample(int map, float s, float t, int out[4]) {
    const TexSlot& ts = g_texSlots[map & 7];
    if (!ts.px) { out[0] = out[1] = out[2] = out[3] = 255; return; }
    int x = wrap((int)std::floor(s * ts.w), ts.w, ts.wrapS);
    int y = wrap((int)std::floor(t * ts.h), ts.h, ts.wrapT);
    uint32_t p = ts.px[(size_t)y * ts.w + x];
    out[0] = p >> 24; out[1] = (p >> 16) & 255; out[2] = (p >> 8) & 255; out[3] = p & 255;
}

// Swap tables let a stage read e.g. a texture's red channel as its alpha.
void swap(int table, const int in[4], int out[4]) {
    uint32_t k0 = bp[0xF6 + 2 * table], k1 = bp[0xF7 + 2 * table];
    int sel[4] = { (int)(k0 & 3), (int)((k0 >> 2) & 3), (int)(k1 & 3), (int)((k1 >> 2) & 3) };
    for (int i = 0; i < 4; i++) out[i] = in[sel[i]];
}

int konst_value(uint32_t sel, int comp, bool alpha) {
    if (sel < 8) return (int)((8 - sel) * 255 / 8);                   // 1, 7/8, ... 1/8
    if (!alpha && sel >= 0x0C && sel <= 0x0F) return tevKonst[sel - 0x0C][comp];
    if (sel >= 0x10) { int k = (sel - 0x10) & 3, c = (int)((sel - 0x10) >> 2); return tevKonst[k][c]; }
    return 0;
}

bool alpha_test(int a) {
    uint32_t ac = bp[0xF3];
    int ref0 = ac & 255, ref1 = (ac >> 8) & 255;
    auto cmp = [&](uint32_t op, int ref) {
        switch (op) { case 0: return false; case 1: return a < ref; case 2: return a == ref; case 3: return a <= ref;
                      case 4: return a > ref; case 5: return a != ref; case 6: return a >= ref; default: return true; }
    };
    bool r0 = cmp((ac >> 16) & 7, ref0), r1 = cmp((ac >> 19) & 7, ref1);
    switch ((ac >> 22) & 3) { case 0: return r0 && r1; case 1: return r0 || r1; case 2: return r0 != r1; default: return r0 == r1; }
}

// Runs every TEV stage for one pixel. Returns false if the pixel is discarded.
bool tev(const Pixel& px, int out[4]) {
    int reg[4][4];
    std::memcpy(reg, tevReg, sizeof reg);
    int stages = (int)((bp[0x00] >> 10) & 15) + 1;
    for (int i = 0; i < stages; i++) {
        uint32_t tref = bp[0x28 + i / 2] >> ((i & 1) ? 12 : 0);
        int map = tref & 7, coord = (tref >> 3) & 7; bool texOn = (tref >> 6) & 1; int chan = (tref >> 7) & 7;
        uint32_t cenv = bp[0xC0 + 2 * i], aenv = bp[0xC1 + 2 * i];
        uint32_t ksel = bp[0xF6 + i / 2];
        uint32_t kc = (i & 1) ? (ksel >> 14) & 31 : (ksel >> 4) & 31, ka = (i & 1) ? (ksel >> 19) & 31 : (ksel >> 9) & 31;
        int texRaw[4] = {255, 255, 255, 255}, tex[4], rasRaw[4] = {0, 0, 0, 0}, ras[4];
        if (texOn) sample(map, px.s[coord], px.t[coord], texRaw);
        if (chan == 0) for (int k = 0; k < 4; k++) rasRaw[k] = (int)px.c0[k];
        else if (chan == 1) for (int k = 0; k < 4; k++) rasRaw[k] = (int)px.c1[k];
        swap((int)((aenv >> 2) & 3), texRaw, tex);
        swap((int)(aenv & 3), rasRaw, ras);
        // colour inputs
        auto cin = [&](uint32_t sel, int comp) -> int {
            switch (sel) {
                case 0: return reg[0][comp]; case 1: return reg[0][3];
                case 2: return reg[1][comp]; case 3: return reg[1][3];
                case 4: return reg[2][comp]; case 5: return reg[2][3];
                case 6: return reg[3][comp]; case 7: return reg[3][3];
                case 8: return tex[comp];    case 9: return tex[3];
                case 10: return ras[comp];   case 11: return ras[3];
                case 12: return 255;         case 13: return 128;
                case 14: return konst_value(kc, comp, false);
                default: return 0;
            }
        };
        auto ain = [&](uint32_t sel) -> int {
            switch (sel) {
                case 0: return reg[0][3]; case 1: return reg[1][3]; case 2: return reg[2][3]; case 3: return reg[3][3];
                case 4: return tex[3];    case 5: return ras[3];    case 6: return konst_value(ka, 3, true);
                default: return 0;
            }
        };
        auto combine = [](int d, int a, int b, int c, uint32_t env) {
            // d + ((1-c)*a + c*b), with 8-bit inputs a, b, c as on the hardware
            a &= 255; b &= 255; c &= 255;
            float lerp = (a * (255 - c) + b * c) / 255.0f;
            float v = (env >> 18) & 1 ? d - lerp : d + lerp;
            uint32_t bias = (env >> 16) & 3;
            if (bias == 1) v += 128; else if (bias == 2) v -= 128;
            switch ((env >> 20) & 3) { case 1: v *= 2; break; case 2: v *= 4; break; case 3: v *= 0.5f; break; }
            if ((env >> 19) & 1) v = std::clamp(v, 0.0f, 255.0f); else v = std::clamp(v, -1024.0f, 1023.0f);
            return (int)v;
        };
        int res[4];
        for (int k = 0; k < 3; k++)
            res[k] = combine(cin(cenv & 15, k), cin((cenv >> 12) & 15, k), cin((cenv >> 8) & 15, k), cin((cenv >> 4) & 15, k), cenv);
        res[3] = combine(ain((aenv >> 4) & 7), ain((aenv >> 13) & 7), ain((aenv >> 10) & 7), ain((aenv >> 7) & 7), aenv);
        int cd = (cenv >> 22) & 3, ad = (aenv >> 22) & 3;
        for (int k = 0; k < 3; k++) reg[cd][k] = res[k];
        reg[ad][3] = res[3];
    }
    for (int k = 0; k < 4; k++) out[k] = reg[0][k] & 255;   // the chip keeps only the low 8 bits (Mario's eye holes rely on the wrap)
    return alpha_test(out[3]);
}

// ---------------------------------------------------------------- pixel loop
struct RasterJob { const Vtx *a, *b, *c; float inv; int minx, maxx; };

// Fills rows y0..y1 of one triangle. Different rows never touch the same EFB
// pixels, so several threads can each do their own rows at once.
void raster_rows(const RasterJob& j, int y0, int y1) {
    const Vtx& a = *j.a; const Vtx& b = *j.b; const Vtx& c = *j.c;
    bool zUpdate = (bp[0x40] >> 4) & 1, colorUpdate = (bp[0x41] >> 3) & 1, alphaUpdate = (bp[0x41] >> 4) & 1;
    bool blend = bp[0x41] & 1;
    int numTex = (int)(xfReg[0x3F] & 15);
    float inv = j.inv;
    const Vtx* V[3] = {&a, &b, &c};
    Pixel px{};
    for (int y = y0; y <= y1; y++) {
        float py = y + 0.5f;
        for (int x = j.minx; x <= j.maxx; x++) {
            float pxf = x + 0.5f;
            float w0 = ((b.x - pxf) * (c.y - py) - (b.y - py) * (c.x - pxf)) * inv;
            float w1 = ((c.x - pxf) * (a.y - py) - (c.y - py) * (a.x - pxf)) * inv;
            float w2 = 1.0f - w0 - w1;
            if (w0 < 0 || w1 < 0 || w2 < 0) continue;
            float L[3] = {w0, w1, w2};
            float z = w0 * a.z + w1 * b.z + w2 * c.z;
            int i = y * EFB_W + x;
            if (!depth_pass(z, efbDepth[i])) continue;
            px.c0[0] = w0 * a.r + w1 * b.r + w2 * c.r; px.c0[1] = w0 * a.g + w1 * b.g + w2 * c.g;
            px.c0[2] = w0 * a.b + w1 * b.b + w2 * c.b; px.c0[3] = w0 * a.a + w1 * b.a + w2 * c.a;
            for (int k = 0; k < 4; k++) px.c1[k] = w0 * a.c1[k] + w1 * b.c1[k] + w2 * c.c1[k];
            for (int tc = 0; tc < numTex; tc++) {        // perspective-correct texture coordinates
                float S = 0, T = 0, Q = 0;
                for (int k = 0; k < 3; k++) {
                    float wk = L[k] * V[k]->invW;
                    S += wk * V[k]->s[tc]; T += wk * V[k]->t[tc]; Q += wk * V[k]->q[tc];
                }
                px.s[tc] = S / Q; px.t[tc] = T / Q;
            }
            int col4[4];
            if (!tev(px, col4)) continue;                // alpha test discarded it
            if (zUpdate) efbDepth[i] = z;
            float r = (float)col4[0], g = (float)col4[1], bl = (float)col4[2], al = (float)col4[3];
            uint32_t old = efbColor[i];
            if (blend) {   // "source alpha / one minus source alpha" (the usual case)
                float sa = al / 255.0f;
                r  = r  * sa + ((old >> 24) & 255) * (1 - sa);
                g  = g  * sa + ((old >> 16) & 255) * (1 - sa);
                bl = bl * sa + ((old >> 8) & 255) * (1 - sa);
            }
            uint32_t col = (uint32_t)std::clamp(r, 0.f, 255.f) << 24 | (uint32_t)std::clamp(g, 0.f, 255.f) << 16 |
                           (uint32_t)std::clamp(bl, 0.f, 255.f) << 8 | (uint32_t)std::clamp(al, 0.f, 255.f);
            if (!colorUpdate) col = (col & 0xFF) | (old & 0xFFFFFF00);
            if (!alphaUpdate) col = (col & 0xFFFFFF00) | (old & 0xFF);
            efbColor[i] = col;
        }
    }
}

// ---------------------------------------------------------------- triangles
void triangle(const Vtx& a, const Vtx& b, const Vtx& c) {
    if (!a.valid || !b.valid || !c.valid) { stats.trianglesSkipped++; return; }
    float area = (b.x - a.x) * (c.y - a.y) - (b.y - a.y) * (c.x - a.x);
    if (std::fabs(area) < 1e-6f) return;
    // culling (BP 0x00 GENMODE bits 14-15: 1 = cull back, 2 = cull front, 3 = all).
    // On the Wii, triangles that run clockwise on screen (y pointing down) face the viewer:
    // that is area > 0 here.
    uint32_t cull = (bp[0x00] >> 14) & 3;
    if (cull == 3) return;
    if (cull == 1 && area < 0) return;
    if (cull == 2 && area > 0) return;
    // scissor (BP 0x20/0x21); coordinates carry a 342 bias
    int sy0 = (int)(bp[0x20] & 0x7FF) - 342, sx0 = (int)((bp[0x20] >> 12) & 0x7FF) - 342;   // BP 0x20: top in bits 0-10, left in 12-22
    int sy1 = (int)(bp[0x21] & 0x7FF) - 342, sx1 = (int)((bp[0x21] >> 12) & 0x7FF) - 342;
    if (!bp[0x21]) { sx0 = 0; sy0 = 0; sx1 = EFB_W - 1; sy1 = EFB_H - 1; }
    int minx = std::max({0, sx0, (int)std::floor(std::min({a.x, b.x, c.x}))});
    int maxx = std::min({EFB_W - 1, sx1, (int)std::ceil(std::max({a.x, b.x, c.x}))});
    int miny = std::max({0, sy0, (int)std::floor(std::min({a.y, b.y, c.y}))});
    int maxy = std::min({EFB_H - 1, sy1, (int)std::ceil(std::max({a.y, b.y, c.y}))});
    if (minx > maxx || miny > maxy) return;
    stats.triangles++;
    prepare_textures();
    RasterJob job{&a, &b, &c, 1.0f / area, minx, maxx};
    int rows = maxy - miny + 1;
    if (rows >= 32 && (long)rows * (maxx - minx + 1) >= 12000 && raster_pool_size() > 0) {
        // Big triangle: split its rows over all CPU cores (bands of 8 rows).
        int bands = (rows + 7) / 8;
        raster_parallel(bands, [&](int band) {
            int y0 = miny + band * 8;
            raster_rows(job, y0, std::min(maxy, y0 + 7));
        });
    } else {
        raster_rows(job, miny, maxy);
    }
}

// ---------------------------------------------------------------- EFB -> XFB copy
uint8_t clamp8(float v) { return (uint8_t)std::clamp(v, 0.0f, 255.0f); }
void efb_copy_software(uint32_t ctrl);

// G2_GX_LOG_FRAME=N: describe every draw and copy of TV picture number N (for finding drawing bugs)
static long kLogFrame = std::getenv("G2_GX_LOG_FRAME") ? std::atol(std::getenv("G2_GX_LOG_FRAME")) : -1;
void request_log_next() { kLogFrame = (long)stats.xfbCopies + 1; }
static bool log_this_frame() { return kLogFrame >= 0 && (long)stats.xfbCopies == kLogFrame; }
static void log_draw(uint32_t prim, uint32_t count, const Vtx* v) {
    float x0 = 1e9f, y0 = 1e9f, x1 = -1e9f, y1 = -1e9f, z0 = 1e9f, z1 = -1e9f; int behind = 0;
    for (uint32_t i = 0; i < count; i++) {
        float w = v[i].gpos[3]; if (w <= 1e-6f) { behind++; continue; }
        z0 = std::min(z0, v[i].gpos[2] / w); z1 = std::max(z1, v[i].gpos[2] / w);
        float sx = (v[i].gpos[0] / w + 1) * 0.5f * EFB_W, sy = (v[i].gpos[1] / w + 1) * 0.5f * EFB_H;
        x0 = std::min(x0, sx); x1 = std::max(x1, sx); y0 = std::min(y0, sy); y1 = std::max(y1, sy);
    }
    int stages = (int)((bp[0x00] >> 10) & 15) + 1, ntex = (int)((bp[0x00] >> 4) & 15), nch = (int)(xfReg[0x09] & 3);
    std::fprintf(stderr, "[draw] prim %02X n=%u box (%.0f,%.0f)-(%.0f,%.0f)%s | tev %d tex %d chans %d texgens %u | z %03X blend %04X alpha %06X | c0 %02X%02X%02X%02X | z %.5f..%.5f ztex %X bias %06X cull %u sc %06X %06X\n",
        prim, count, x0, y0, x1, y1, behind ? " (some behind)" : "", stages, ntex, nch, xfReg[0x3F] & 15,
        bp[0x40] & 0xFFF, bp[0x41] & 0xFFFF, bp[0xF3] & 0xFFFFFF, v[0].r, v[0].g, v[0].b, v[0].a, z0, z1, bp[0xF5] & 0xFFFFFF, bp[0xF4] & 0xFFFFFF, (bp[0x00] >> 14) & 3, bp[0x20] & 0xFFFFFF, bp[0x21] & 0xFFFFFF);
    for (int i = 0; i < stages; i++) {
        uint32_t tref = (bp[0x28 + i / 2] >> ((i & 1) ? 12 : 0)) & 0xFFF;
        uint32_t ksel = bp[0xF6 + i / 2];
        uint32_t kc = (i & 1) ? (ksel >> 14) & 31 : (ksel >> 4) & 31, ka = (i & 1) ? (ksel >> 19) & 31 : (ksel >> 9) & 31;
        std::fprintf(stderr, "    stage %d: color %06X alpha %06X  tex map %u%s coord %u, ras %u  ind %06X  kc %u ka %u\n", i,
            bp[0xC0 + 2 * i] & 0xFFFFFF, bp[0xC1 + 2 * i] & 0xFFFFFF, tref & 7, (tref >> 6) & 1 ? "" : " (off)", (tref >> 3) & 7, (tref >> 7) & 7,
            bp[0x10 + i] & 0xFFFFFF, kc, ka);
    }
    std::fprintf(stderr, "    chan ctrl %04X %04X %04X %04X  mat %08X %08X  amb %08X %08X  swap %06X %06X %06X %06X\n",
        xfReg[0x0E] & 0x7FFF, xfReg[0x0F] & 0x7FFF, xfReg[0x10] & 0x7FFF, xfReg[0x11] & 0x7FFF, xfReg[0x0C], xfReg[0x0D], xfReg[0x0A], xfReg[0x0B],
        bp[0xF6] & 0xFFFFFF, bp[0xF8] & 0xFFFFFF, bp[0xFA] & 0xFFFFFF, bp[0xFC] & 0xFFFFFF);
    std::fprintf(stderr, "    regs prev %d %d %d %d  c0 %d %d %d %d  c1 %d %d %d %d  c2 %d %d %d %d | konst0 %d %d %d %d | dstalpha %03X pixfmt %u\n",
        tevReg[0][0], tevReg[0][1], tevReg[0][2], tevReg[0][3], tevReg[1][0], tevReg[1][1], tevReg[1][2], tevReg[1][3],
        tevReg[2][0], tevReg[2][1], tevReg[2][2], tevReg[2][3], tevReg[3][0], tevReg[3][1], tevReg[3][2], tevReg[3][3],
        tevKonst[0][0], tevKonst[0][1], tevKonst[0][2], tevKonst[0][3], bp[0x42] & 0x1FF, bp[0x43] & 7);
    if ((bp[0x00] >> 16) & 7)
        std::fprintf(stderr, "    indirect: %u stages, iref %06X, scale %06X %06X, mtx %06X %06X %06X / %06X %06X %06X / %06X %06X %06X\n",
            (bp[0x00] >> 16) & 7, bp[0x27] & 0xFFFFFF, bp[0x25] & 0xFFFFFF, bp[0x26] & 0xFFFFFF,
            bp[0x06] & 0xFFFFFF, bp[0x07] & 0xFFFFFF, bp[0x08] & 0xFFFFFF, bp[0x09] & 0xFFFFFF, bp[0x0A] & 0xFFFFFF,
            bp[0x0B] & 0xFFFFFF, bp[0x0C] & 0xFFFFFF, bp[0x0D] & 0xFFFFFF, bp[0x0E] & 0xFFFFFF);
    for (int m = 0; m < 8; m++) {
        uint32_t img0 = bp[m < 4 ? 0x88 + m : 0xA8 + m - 4], img3 = bp[m < 4 ? 0x94 + m : 0xB4 + m - 4];
        bool used = false;
        for (int i = 0; i < stages; i++) { uint32_t tref = bp[0x28 + i / 2] >> ((i & 1) ? 12 : 0); if (((tref >> 6) & 1) && (tref & 7) == (uint32_t)m) used = true; }
        if (used) std::fprintf(stderr, "    texture %d: %08X fmt %u %ux%u mode %06X\n", m, (img3 & 0xFFFFFF) << 5, (img0 >> 20) & 15,
            (img0 & 0x3FF) + 1, ((img0 >> 10) & 0x3FF) + 1, bp[m < 4 ? 0x80 + m : 0xA0 + m - 4] & 0xFFFFFF);
    }
    for (uint32_t t = 0; t < (xfReg[0x3F] & 15) && t < 2; t++)
        std::fprintf(stderr, "    texgen %u: %08X  v0 st (%.3f, %.3f, %.3f)\n", t, xfReg[0x40 + t], v[0].s[t], v[0].t[t], v[0].q[t]);
}
static const bool kProfile = std::getenv("G2_GPU_STATS") != nullptr;   // per-step timings (they cost a little)
static inline std::chrono::steady_clock::time_point prof_now() {
    return kProfile ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
}
void efb_copy(uint32_t ctrl) {
    GxTimer timer(g_gxStats.nsCopy);
    if (log_this_frame())
        std::fprintf(stderr, "[copy] ctrl %06X src (%u,%u) %ux%u -> %08X  %s fmt %u%s%s pixfmt %u clear %06X%06X\n", ctrl,
            bp[0x49] & 0x3FF, (bp[0x49] >> 10) & 0x3FF, (bp[0x4A] & 0x3FF) + 1, ((bp[0x4A] >> 10) & 0x3FF) + 1,
            (bp[0x4B] & 0xFFFFFF) << 5, (ctrl >> 14) & 1 ? "to TV" : "to texture", ((ctrl >> 4) & 7) | ((ctrl >> 3) & 1) << 3,
            (ctrl >> 9) & 1 ? " half" : "", (ctrl >> 11) & 1 ? " +clear" : "", bp[0x43] & 7, bp[0x4F] & 0xFFFF, bp[0x50] & 0xFFFF);
    int x0 = bp[0x49] & 0x3FF, y0 = (bp[0x49] >> 10) & 0x3FF;
    int w = (bp[0x4A] & 0x3FF) + 1, hgt = ((bp[0x4A] >> 10) & 0x3FF) + 1;
    uint32_t dst = (bp[0x4B] & 0xFFFFFF) << 5;
    uint32_t stride = (bp[0x4D] & 0x3FF) << 5;
    bool toXfb = (ctrl >> 14) & 1, clear = (ctrl >> 11) & 1;
    if (gpu_active()) {
        if (toXfb && dst && gpu_readback_wanted()) {
            // tests / saved pictures: bring the picture back to the CPU and write the real TV buffer too
            int rw = std::min(w, EFB_W - x0), rh = std::min(hgt, EFB_H - y0);
            if (rw > 0 && rh > 0) {
                static std::vector<uint32_t> tmp; tmp.resize((size_t)rw * rh);
                gpu_read_efb(x0, y0, rw, rh, tmp.data());
                for (int y = 0; y < rh; y++) std::memcpy(&efbColor[(y0 + y) * EFB_W + x0], &tmp[(size_t)y * rw], (size_t)rw * 4);
            }
            efb_copy_software(ctrl & ~(1u << 11));   // the YUV conversion, without the clear
            stats.readbackXfb = stats.lastXfb; stats.readbackW = stats.lastXfbWidth; stats.readbackH = stats.lastXfbHeight;
            stats.readbackStride = stats.lastXfbStride; stats.readbackCount++;
        } else if (toXfb && dst) {
            float yscale = (bp[0x4E] & 0x1FF) ? 256.0f / (float)(bp[0x4E] & 0x1FF) : 1.0f;
            stats.xfbCopies++;
            stats.lastXfb = dst; stats.lastXfbWidth = (uint32_t)w; stats.lastXfbStride = stride;
            stats.lastXfbHeight = (uint32_t)std::min(1024, (int)std::lround(hgt * yscale));
        } else stats.textureCopies++;
        gpu_efb_copy(ctrl);
        if (toXfb) gpu_frame_done();
        return;
    }
    efb_copy_software(ctrl);
}

void efb_copy_software(uint32_t ctrl) {
    int x0 = bp[0x49] & 0x3FF, y0 = (bp[0x49] >> 10) & 0x3FF;
    int w = (bp[0x4A] & 0x3FF) + 1, hgt = ((bp[0x4A] >> 10) & 0x3FF) + 1;
    uint32_t dst = (bp[0x4B] & 0xFFFFFF) << 5;
    uint32_t stride = (bp[0x4D] & 0x3FF) << 5;
    bool toXfb = (ctrl >> 14) & 1, clear = (ctrl >> 11) & 1;
    if (toXfb && dst) {
        // Vertical scale (BP 0x4E) stretches 528 EFB lines to the TV's 480/574
        float yscale = (bp[0x4E] & 0x1FF) ? 256.0f / (float)(bp[0x4E] & 0x1FF) : 1.0f;
        int outH = std::min(1024, (int)std::lround(hgt * yscale));
        for (int oy = 0; oy < outH; oy++) {
            int sy = std::min(EFB_H - 1, y0 + (int)(oy / yscale));
            for (int x = 0; x + 1 < w; x += 2) {
                uint32_t p0 = efbColor[sy * EFB_W + x0 + x], p1 = efbColor[sy * EFB_W + x0 + x + 1];
                float r0 = p0 >> 24, g0 = (p0 >> 16) & 255, b0 = (p0 >> 8) & 255;
                float r1 = p1 >> 24, g1 = (p1 >> 16) & 255, b1 = (p1 >> 8) & 255;
                float y0f = 16 + 0.257f * r0 + 0.504f * g0 + 0.098f * b0;
                float y1f = 16 + 0.257f * r1 + 0.504f * g1 + 0.098f * b1;
                float ra = (r0 + r1) / 2, ga = (g0 + g1) / 2, ba = (b0 + b1) / 2;
                float u = 128 - 0.148f * ra - 0.291f * ga + 0.439f * ba;
                float v = 128 + 0.439f * ra - 0.368f * ga - 0.071f * ba;
                uint32_t a = dst + (uint32_t)oy * stride + (uint32_t)x * 2;
                st8(a, clamp8(y0f)); st8(a + 1, clamp8(u)); st8(a + 2, clamp8(y1f)); st8(a + 3, clamp8(v));
            }
        }
        stats.xfbCopies++;
        stats.lastXfb = dst; stats.lastXfbWidth = (uint32_t)w; stats.lastXfbHeight = (uint32_t)outH; stats.lastXfbStride = stride;
    } else {
        stats.textureCopies++;   // EFB -> texture copies: later
    }
    if (clear) {
        uint32_t ar = bp[0x4F], gb = bp[0x50];
        uint32_t col = ((ar & 0xFF) << 24) | (((gb >> 8) & 0xFF) << 16) | ((gb & 0xFF) << 8) | ((ar >> 8) & 0xFF);
        float z = (bp[0x51] & 0xFFFFFF) / 16777215.0f;
        for (int y = y0; y < std::min(EFB_H, y0 + hgt); y++)
            for (int x = x0; x < std::min(EFB_W, x0 + w); x++) { efbColor[y * EFB_W + x] = col; efbDepth[y * EFB_W + x] = z; }
    }
}
std::atomic<uint32_t> g_peekZ{0xFFFFFFu};
}  // namespace

// GXPeekZ. The game reads depth straight from the EFB (e.g. how far away the
// thing under the Wii Remote pointer is). Without an answer every read was 0,
// "touching the lens", so the pointer could never land on anything.
uint32_t gx_peek_z(uint32_t x, uint32_t y) {
    if (x >= (uint32_t)EFB_W || y >= (uint32_t)EFB_H) return 0xFFFFFFu;
    gx_after_commands([x, y] {
        uint32_t z = gpu_active() ? gpu_read_depth((int)x, (int)y)
                                  : (uint32_t)std::lround(std::clamp(efbDepth[y * EFB_W + x], 0.0f, 1.0f) * 16777215.0f);
        g_peekZ.store(z, std::memory_order_relaxed);
        static const bool log = std::getenv("G2_PEEK_LOG") != nullptr;
        if (log) std::fprintf(stderr, "[peekz] (%u,%u) = %06X\n", x, y, z);
    });
    return g_peekZ.load(std::memory_order_relaxed);
}


// A "!log" line in the G2_INPUT_LIVE file logs the next TV picture like G2_GX_LOG_FRAME.
void gx_request_log() { request_log_next(); }

// ---------------------------------------------------------------- hooks from the command reader
void gx_on_cp(uint32_t reg, uint32_t value) { cp[reg & 0xFF] = value; }

void gx_on_bp(uint32_t reg, uint32_t value) {
    // BP 0xFE is a mask for the next write
    static uint32_t mask = 0xFFFFFF;
    if (reg == 0xFE) { mask = value; return; }
    bp[reg] = (bp[reg] & ~mask & 0xFFFFFF) | (value & mask);
    gpu_state_dirty();
    mask = 0xFFFFFF;
    uint32_t v = bp[reg];
    if (reg == 0x52) { efb_copy(v); if ((v >> 14) & 1) tex_invalidate_all(); }
    else if (reg == 0x65) {                       // load a palette into texture memory
        uint32_t src = ((bp[0x64] & 0xFFFFFF) << 5) | 0x80000000u;
        tex_load_tlut(src, (v & 0x3FF) << 9, ((v >> 10) & 0x7FF) << 5);
    } else if (reg >= 0xE0 && reg <= 0xE7) {      // TEV register or konst colour
        int idx = (int)(reg - 0xE0) / 2;
        auto s11 = [](uint32_t x) { x &= 0x7FF; return (int)(x & 0x400 ? x - 0x800 : x); };
        int lo = s11(v), hi = s11(v >> 12);
        int (*dst)[4] = ((v >> 23) & 1) ? tevKonst : tevReg;
        if (!(reg & 1)) { dst[idx][0] = lo; dst[idx][3] = hi; }   // RA
        else            { dst[idx][2] = lo; dst[idx][1] = hi; }   // BG
    }
}

static bool g_xfChanged = true;   // the transform state changed since the last copy (see VtxJobs)
void gx_on_xf(uint32_t addr, uint32_t count, const uint8_t* data) {
    for (uint32_t i = 0; i < count; i++, addr++) {
        uint32_t v = (uint32_t)data[4 * i] << 24 | data[4 * i + 1] << 16 | data[4 * i + 2] << 8 | data[4 * i + 3];
        if (addr < 0x680) xfMem[addr] = v;
        else if (addr >= 0x1000 && addr < 0x1060) xfReg[addr - 0x1000] = v;
    }
    g_xfChanged = true;
}

void gx_on_xf_indexed(uint32_t op, uint32_t value) {
    // Load matrices from memory arrays 12-15: index, (size-1) and XF address are packed in value.
    int arr = 12 + (int)((op - 0x20) >> 3);
    uint32_t index = value >> 16, size = ((value >> 12) & 15) + 1, addr = value & 0xFFF;
    uint32_t src = cp[0xA0 + arr] + index * cp[0xB0 + arr];
    for (uint32_t i = 0; i < size; i++)
        if (addr + i < 0x680) xfMem[addr + i] = ld32(src + 4 * i);
    g_xfChanged = true;
}


// ---------------------------------------------------------------- per-draw plans (the fast path)
// The Faceship hub sends ~14,000 small draws a frame of ~6 vertices each, so working the vertex
// format and the transform settings out again for every vertex cost more than the maths itself.
// These plans read them once per draw; decode_planned / transform_planned then do exactly the same
// arithmetic, in the same order, as decode_vertex / transform (G2_VTX_CHECK=1 compares the two).
struct AttrPlan { uint32_t mode, n, type, base, stride; float scale; };
struct DecodePlan {
    bool pnIdx; uint32_t texMtxMask;
    AttrPlan pos;
    uint32_t nrmMode, nrmType, nrmBase, nrmStride; bool nbt, idx3; float nrmScale;
    uint32_t colMode[2], colType[2], colBase[2], colStride[2];
    AttrPlan tex[8];
};
static DecodePlan make_decode_plan(int fmt) {
    uint32_t lo = cp[0x50], hi = cp[0x60], va = cp[0x70 + fmt], vb = cp[0x80 + fmt], vc = cp[0x90 + fmt];
    DecodePlan d{};
    d.pnIdx = lo & 1;
    d.texMtxMask = (lo >> 1) & 0xFF;
    d.pos = { (lo >> 9) & 3, (va & 1) ? 3u : 2u, (va >> 1) & 7, cp[0xA0], cp[0xB0], kFrac.v[((va >> 4) & 31)] };
    d.nrmMode = (lo >> 11) & 3; d.nbt = (va >> 9) & 1; d.idx3 = (va >> 31) & 1; d.nrmType = (va >> 10) & 7;
    d.nrmScale = kFrac.v[d.nrmType == 1 ? 6 : d.nrmType == 3 ? 14 : 0];
    d.nrmBase = cp[0xA1]; d.nrmStride = cp[0xB1];
    for (int ci = 0; ci < 2; ci++) {
        d.colMode[ci] = (lo >> (13 + 2 * ci)) & 3; d.colType[ci] = (va >> (14 + 4 * ci)) & 7;
        d.colBase[ci] = cp[0xA2 + ci]; d.colStride[ci] = cp[0xB2 + ci];
    }
    uint32_t tc[8] = { (va >> 21) & 1, vb & 1, (vb >> 9) & 1, (vb >> 18) & 1, (vb >> 27) & 1, (vc >> 5) & 1, (vc >> 14) & 1, (vc >> 23) & 1 };
    uint32_t tt[8] = { (va >> 22) & 7, (vb >> 1) & 7, (vb >> 10) & 7, (vb >> 19) & 7, (vb >> 28) & 7, (vc >> 6) & 7, (vc >> 15) & 7, (vc >> 24) & 7 };
    uint32_t tf[8] = { (va >> 25) & 31, (vb >> 4) & 31, (vb >> 13) & 31, (vb >> 22) & 31, vc & 31, (vc >> 9) & 31, (vc >> 18) & 31, (vc >> 27) & 31 };
    for (int i = 0; i < 8; i++) d.tex[i] = { (hi >> (2 * i)) & 3, tc[i] ? 2u : 1u, tt[i], cp[0xA4 + i], cp[0xB4 + i], kFrac.v[tf[i]] };
    return d;
}
static inline float comp_s(Reader& r, uint32_t type, float scale) {
    switch (type) {
        case 0: return r.u8() * scale;
        case 1: return (int8_t)r.u8() * scale;
        case 2: return r.u16() * scale;
        case 3: return (int16_t)r.u16() * scale;
        default: return f_of(r.u32());
    }
}
static inline float comp_m(uint32_t& a, uint32_t type, float scale) {
    switch (type) {
        case 0: return ld8(a++) * scale;
        case 1: return (int8_t)ld8(a++) * scale;
        case 2: { float v = ld16(a) * scale; a += 2; return v; }
        case 3: { float v = (int16_t)ld16(a) * scale; a += 2; return v; }
        default: { float v = f_of(ld32(a)); a += 4; return v; }
    }
}
static void decode_planned(Reader& r, const DecodePlan& d, int& pnIdxOut, Vtx& v) {
    v.valid = true;
    v.r = v.g = v.b = v.a = 255;
    v.c1[0] = v.c1[1] = v.c1[2] = v.c1[3] = 255;
    pnIdxOut = d.pnIdx ? (int)r.u8() : -1;
    for (int i = 0; i < 8; i++) v.texMtx[i] = ((d.texMtxMask >> i) & 1) ? (int)r.u8() : -1;
    auto idx = [&](uint32_t mode) -> uint32_t { return mode == 2 ? r.u8() : r.u16(); };
    {
        const AttrPlan& a = d.pos;
        float c[3] = {0, 0, 0};
        if (a.mode == 1) for (uint32_t i = 0; i < a.n; i++) c[i] = comp_s(r, a.type, a.scale);
        else if (a.mode >= 2) { uint32_t m = a.base + idx(a.mode) * a.stride; for (uint32_t i = 0; i < a.n; i++) c[i] = comp_m(m, a.type, a.scale); }
        v.x = c[0]; v.y = c[1]; v.z = c[2];
        v.mx = c[0]; v.my = c[1]; v.mz = c[2];
    }
    {
        float nv[9] = {0, 0, 1};
        if (d.nrmMode == 1) { int n = d.nbt ? 9 : 3; for (int i = 0; i < n; i++) nv[i] = comp_s(r, d.nrmType, d.nrmScale); }
        else if (d.nrmMode >= 2) {
            int n = (d.nbt && d.idx3) ? 3 : 1;
            for (int i = 0; i < n; i++) {
                uint32_t a = d.nrmBase + idx(d.nrmMode) * d.nrmStride;
                if (i == 0) for (int k = 0; k < 3; k++) nv[k] = comp_m(a, d.nrmType, d.nrmScale);
            }
        }
        v.nx = nv[0]; v.ny = nv[1]; v.nz = nv[2];
    }
    for (int ci = 0; ci < 2; ci++) {
        uint32_t mode = d.colMode[ci];
        uint8_t col[4] = {255, 255, 255, 255};
        if (mode == 1) read_color(d.colType[ci], [&]() { return r.u8(); }, col);
        else if (mode >= 2) { uint32_t a = d.colBase[ci] + idx(mode) * d.colStride[ci]; read_color(d.colType[ci], [&]() { return ld8(a++); }, col); }
        std::memcpy(v.vcol[ci], col, 4);
        v.haveCol[ci] = mode != 0;
    }
    for (int i = 0; i < 8; i++) {
        const AttrPlan& a = d.tex[i];
        v.raw[i][0] = v.raw[i][1] = 0;
        if (a.mode == 1) for (uint32_t k = 0; k < a.n; k++) v.raw[i][k] = comp_s(r, a.type, a.scale);
        else if (a.mode >= 2) { uint32_t m = a.base + idx(a.mode) * a.stride; for (uint32_t k = 0; k < a.n; k++) v.raw[i][k] = comp_m(m, a.type, a.scale); }
    }
}
struct XfPlan {
    int defMtx; bool lit, ortho;
    float p[6], wd, ht, zr, xo, yo, fz;
    float g0a, g0b, g1a, g1b, g2a, g2b, xo342, yo342;
};
static XfPlan make_xf_plan() {
    XfPlan x{};
    x.defMtx = (int)(xfReg[0x18] & 63);
    x.lit = ((xfReg[0x0E] | xfReg[0x10] | xfReg[0x0F] | xfReg[0x11]) >> 1) & 1;
    for (int i = 0; i < 6; i++) x.p[i] = f_of(xfReg[0x20 + i]);
    x.ortho = xfReg[0x26] != 0;
    x.wd = f_of(xfReg[0x1A]); x.ht = f_of(xfReg[0x1B]); x.zr = f_of(xfReg[0x1C]);
    x.xo = f_of(xfReg[0x1D]); x.yo = f_of(xfReg[0x1E]); x.fz = f_of(xfReg[0x1F]);
    const float W = (float)EFB_W, H = (float)EFB_H, Z = 16777215.0f;
    x.g0a = 2.0f * x.wd / W; x.g0b = 2.0f * (x.xo - 342.0f) / W - 1.0f;
    x.g1a = 2.0f * x.ht / H; x.g1b = 2.0f * (x.yo - 342.0f) / H - 1.0f;
    x.g2a = 2.0f * x.zr / Z; x.g2b = 2.0f * x.fz / Z - 1.0f;
    x.xo342 = x.xo - 342.0f; x.yo342 = x.yo - 342.0f;
    return x;
}
static void transform_planned(Vtx& v, int pnIdx, const XfPlan& P, const uint32_t* xfMem, const uint32_t* xfReg) {
    int m = pnIdx >= 0 ? pnIdx : P.defMtx;
    const uint32_t* M = &xfMem[(m * 4) & 0x3FF];
    float x = f_of(M[0]) * v.x + f_of(M[1]) * v.y + f_of(M[2])  * v.z + f_of(M[3]);
    float y = f_of(M[4]) * v.x + f_of(M[5]) * v.y + f_of(M[6])  * v.z + f_of(M[7]);
    float z = f_of(M[8]) * v.x + f_of(M[9]) * v.y + f_of(M[10]) * v.z + f_of(M[11]);
    if (!P.lit) light_channels(v, x, y, z, 0, 0, 1, xfMem, xfReg);
    else {
        const uint32_t* N = &xfMem[0x400 + (m & 31) * 3];
        float nx = f_of(N[0]) * v.nx + f_of(N[1]) * v.ny + f_of(N[2]) * v.nz;
        float ny = f_of(N[3]) * v.nx + f_of(N[4]) * v.ny + f_of(N[5]) * v.nz;
        float nz = f_of(N[6]) * v.nx + f_of(N[7]) * v.ny + f_of(N[8]) * v.nz;
        float nl = std::sqrt(nx * nx + ny * ny + nz * nz);
        if (nl > 1e-12f) { nx /= nl; ny /= nl; nz /= nl; }
        light_channels(v, x, y, z, nx, ny, nz, xfMem, xfReg);
    }
    const float* p = P.p;
    float cx, cy, cz, cw;
    if (!P.ortho) { cx = p[0] * x + p[1] * z; cy = p[2] * y + p[3] * z; cz = p[4] * z + p[5]; cw = -z; }
    else          { cx = p[0] * x + p[1];     cy = p[2] * y + p[3];     cz = p[4] * z + p[5]; cw = 1.0f; }
    v.gpos[0] = P.g0a * cx + P.g0b * cw;
    v.gpos[1] = P.g1a * cy + P.g1b * cw;
    v.gpos[2] = P.g2a * cz + P.g2b * cw;
    v.gpos[3] = cw;
    float eps = 1e-5f * std::fabs(cw);
    v.gclip[0] = cz + cw + eps;
    v.gclip[1] = -cz + eps;
    texgen(v, xfMem, xfReg);
    if (cw <= 1e-6f) { v.valid = false; return; }
    v.invW = 1.0f / cw;
    float nx = cx / cw, ny = cy / cw, nz = cz / cw;
    v.x = P.xo342 + P.wd * nx;
    v.y = P.yo342 + P.ht * ny;
    v.z = (P.fz + P.zr * nz) / 16777215.0f;
}
// G2_VTX_CHECK=1: the old way as well, for every vertex; reports any difference.
static bool same_vtx(const Vtx& a, const Vtx& b) {
    auto eq = [](const void* x, const void* y, size_t n) { return std::memcmp(x, y, n) == 0; };
    if (a.valid != b.valid || !eq(a.gpos, b.gpos, sizeof a.gpos) || !eq(a.gclip, b.gclip, sizeof a.gclip)) return false;
    if (a.r != b.r || a.g != b.g || a.b != b.b || a.a != b.a || !eq(a.c1, b.c1, 4)) return false;
    if (!eq(a.s, b.s, sizeof a.s) || !eq(a.t, b.t, sizeof a.t) || !eq(a.q, b.q, sizeof a.q)) return false;
    if (a.valid && (!eq(&a.x, &b.x, 4) || !eq(&a.y, &b.y, 4) || !eq(&a.z, &b.z, 4) || !eq(&a.invW, &b.invW, 4))) return false;
    return true;
}
static void check_vertex(const uint8_t* at, int fmt, const Vtx& fast, int fastPn, const uint8_t* fastEnd) {
    static std::atomic<uint64_t> checked{0}, differ{0};
    Reader r{at}; Vtx old; int pn;
    decode_vertex(r, fmt, pn, old); transform(old, pn);
    if (pn != fastPn || r.p != fastEnd || !same_vtx(old, fast)) {
        if (differ++ < 5) std::fprintf(stderr, "[check] vertex differs (fmt %d)\n", fmt);
    }
    if (++checked % 1000000 == 0)
        std::fprintf(stderr, "[check] vertices: %llu checked, %llu differ\n", (unsigned long long)checked.load(), (unsigned long long)differ.load());
}

uint64_t g_nsVerts = 0, g_nsPack = 0, g_nsSubmit = 0, g_vertsDone = 0;

// ---------------------------------------------------------------- vertex work on helper threads
// The game waits for "draw done" every frame, so all the drawing thread's work adds to the frame
// time. On the Faceship hub that is ~90,000 vertices in ~14,000 small draws, too many for one core.
// So each draw becomes a job: its vertex bytes, its format and transform plans and a copy of the
// transform state (shared by every draw until the state changes) go to helper threads, which work
// the vertices out straight into the draw's place in the batch. The batch waits for its jobs
// before it is handed to OpenGL. G2_VTX_THREADS=<n> sets the helpers (0 = off, the old way).
static void pack_vertex(const Vtx& a, GpuVtx& g, int numTex) {
    std::memcpy(g.pos, a.gpos, sizeof g.pos); std::memcpy(g.clip, a.gclip, sizeof g.clip);
    g.c0[0] = a.r; g.c0[1] = a.g; g.c0[2] = a.b; g.c0[3] = a.a;
    std::memcpy(g.c1, a.c1, 4);
    for (int t = 0; t < numTex; t++) { g.tc[t][0] = a.s[t]; g.tc[t][1] = a.t[t]; g.tc[t][2] = a.q[t]; }
    for (int t = numTex; t < 8; t++) { g.tc[t][0] = g.tc[t][1] = 0; g.tc[t][2] = 1; }
}
namespace {
struct XfCopy { uint32_t mem[0x680]; uint32_t reg[0x60]; };
struct VtxJob {
    const uint8_t* data; uint32_t count; int numTex;
    const XfCopy* xf; GpuVtx* out; const GpuVtx* expect;
    DecodePlan dp; XfPlan xp;
};
constexpr uint64_t kJobs = 16384;      // jobs between two waits
constexpr size_t kCopies = 1024;       // transform state copies between two waits
constexpr size_t kBytes = 8u << 20;    // vertex bytes between two waits
struct VtxJobs {
    std::vector<VtxJob> ring = std::vector<VtxJob>(kJobs);
    std::vector<XfCopy> copies = std::vector<XfCopy>(kCopies);
    std::vector<uint8_t> bytes = std::vector<uint8_t>(kBytes);
    std::vector<GpuVtx> expect;             // G2_VTX_CHECK: the old way's answers
    size_t copiesUsed = 0, bytesUsed = 0, expectUsed = 0;
    const XfCopy* cur = nullptr;
    uint64_t sinceWait = 0;
    alignas(64) std::atomic<uint64_t> next{0};
    alignas(64) std::atomic<uint64_t> submitted{0};
    alignas(64) std::atomic<uint64_t> done{0};
    std::atomic<uint64_t> checked{0}, differ{0};
    int helpers = -1;
    bool check = false;

    void run(const VtxJob& j) {
        Reader r{j.data};
        for (uint32_t i = 0; i < j.count; i++) {
            Vtx v; int pn;
            decode_planned(r, j.dp, pn, v);
            transform_planned(v, pn, j.xp, j.xf->mem, j.xf->reg);
            pack_vertex(v, j.out[i], j.numTex);
        }
        if (j.expect) {
            bool same = std::memcmp(j.out, j.expect, sizeof(GpuVtx) * j.count) == 0;
            if (!same && differ++ < 5) std::fprintf(stderr, "[check] a helper-thread draw differs (%u vertices)\n", j.count);
            uint64_t c = checked.fetch_add(j.count) + j.count;
            if (c / 1000000 != (c - j.count) / 1000000)
                std::fprintf(stderr, "[check] helper threads: %llu vertices checked, %llu draws differ\n", (unsigned long long)c, (unsigned long long)differ.load());
        }
    }
    bool take_one() {            // runs one waiting job, if there is one
        uint64_t n = next.load(std::memory_order_relaxed);
        while (n < submitted.load(std::memory_order_acquire)) {
            if (next.compare_exchange_weak(n, n + 1, std::memory_order_acq_rel)) {
                run(ring[n % kJobs]);
                done.fetch_add(1, std::memory_order_release);
                return true;
            }
        }
        return false;
    }
    void helper() {
        int idle = 0;
        for (;;) {
            if (take_one()) { idle = 0; continue; }
            if (++idle < 20000) CPU_RELAX_R();
            else if (idle < 40000) std::this_thread::yield();
            else { std::this_thread::sleep_for(std::chrono::microseconds(200)); idle = 39000; }
        }
    }
    void start() {
        int n = 3;
        unsigned hw = std::thread::hardware_concurrency();
        if (hw < 6) n = hw > 3 ? (int)hw - 3 : 0;
        if (const char* e = std::getenv("G2_VTX_THREADS")) n = std::atoi(e);
        if (n < 0) n = 0; if (n > 8) n = 8;
        helpers = n;
        check = std::getenv("G2_VTX_CHECK") != nullptr;
        for (int i = 0; i < n; i++) std::thread([this] { helper(); }).detach();
        std::fprintf(stderr, "[gx] vertex maths on %d helper threads\n", n);
    }
    // Waits until every job so far is done (the drawing thread helps), then starts the stores again.
    void wait_all() {
        uint64_t s = submitted.load(std::memory_order_relaxed);
        if (done.load(std::memory_order_acquire) != s) {
            while (take_one()) {}
            while (done.load(std::memory_order_acquire) != s) CPU_RELAX_R();
        }
        copiesUsed = bytesUsed = expectUsed = 0; cur = nullptr; sinceWait = 0;
    }
};
VtxJobs g_jobs;
}
void vtx_jobs_wait() { if (g_jobs.helpers > 0) g_jobs.wait_all(); }

// The parallel path for one draw; false = do it the old way here.
static bool draw_on_helpers(uint32_t prim, int fmt, uint32_t count, const uint8_t* data) {
    if (g_jobs.helpers < 0) g_jobs.start();
    if (g_jobs.helpers == 0 || !gpu_active() || log_this_frame()) return false;
    size_t vsize = (size_t)gx_vertex_size(fmt), nbytes = vsize * count;
    if (nbytes > kBytes) return false;
    uint32_t ntri = 0;
    switch (prim) {
        case 0x80: case 0x88: ntri = (count / 4) * 2; break;
        case 0x90: ntri = count / 3; break;
        case 0x98: case 0xA0: ntri = count >= 3 ? count - 2 : 0; break;
        default: stats.vertices += count; stats.linesAndPointsSkipped += count; return true;
    }
    stats.vertices += count; g_vertsDone += count;
    if (!ntri) return true;
    uint32_t* idx; uint32_t base;
    GpuVtx* out = gpu_begin_draw((int)count, (int)ntri * 3, &idx, &base);   // may wait for the jobs
    if (!out) return true;
    uint32_t* o = idx;
    auto tri = [&](uint32_t a, uint32_t b, uint32_t c) { o[0] = base + a; o[1] = base + b; o[2] = base + c; o += 3; };
    switch (prim) {
        case 0x80: case 0x88: for (uint32_t i = 0; i + 3 < count; i += 4) { tri(i, i + 1, i + 2); tri(i, i + 2, i + 3); } break;
        case 0x90: for (uint32_t i = 0; i + 2 < count; i += 3) tri(i, i + 1, i + 2); break;
        case 0x98: for (uint32_t i = 0; i + 2 < count; i++) { if (i & 1) tri(i + 1, i, i + 2); else tri(i, i + 1, i + 2); } break;
        case 0xA0: for (uint32_t i = 1; i + 1 < count; i++) tri(0, i, i + 1); break;
    }
    stats.triangles += ntri;
    VtxJobs& J = g_jobs;
    bool expectFull = J.check && J.expect.size() < J.expectUsed + count;
    if (J.sinceWait >= kJobs || J.bytesUsed + nbytes > kBytes || (J.copiesUsed >= kCopies && (g_xfChanged || !J.cur)) || expectFull) J.wait_all();
    if (expectFull && J.expect.size() < count) J.expect.resize(std::max<size_t>(J.expect.size() * 2, count + 65536));
    if (g_xfChanged || !J.cur) {
        XfCopy& c = J.copies[J.copiesUsed++];
        std::memcpy(c.mem, xfMem, sizeof c.mem); std::memcpy(c.reg, xfReg, sizeof c.reg);
        J.cur = &c; g_xfChanged = false;
    }
    uint8_t* mine = J.bytes.data() + J.bytesUsed; J.bytesUsed += nbytes;
    std::memcpy(mine, data, nbytes);
    int numTex = (int)(xfReg[0x3F] & 15); if (numTex > 8) numTex = 8;
    const GpuVtx* expect = nullptr;
    if (J.check) {   // the old way, here and now, to compare with what the helper works out
        GpuVtx* e = J.expect.data() + J.expectUsed; J.expectUsed += count;
        std::memset(e, 0, sizeof(GpuVtx) * count);
        Reader r{data};
        for (uint32_t i = 0; i < count; i++) { Vtx v; int pn; decode_vertex(r, fmt, pn, v); transform(v, pn); pack_vertex(v, e[i], numTex); }
        if ((size_t)(r.p - data) != vsize * count) std::fprintf(stderr, "[check] vertex size %zu, expected %zu\n", (size_t)(r.p - data) / count, vsize);
        expect = e;
    }
    uint64_t n = J.submitted.load(std::memory_order_relaxed);
    VtxJob& j = J.ring[n % kJobs];
    j.data = mine; j.count = count; j.numTex = numTex; j.xf = J.cur; j.out = out; j.expect = expect;
    j.dp = make_decode_plan(fmt); j.xp = make_xf_plan();
    J.sinceWait++;
    J.submitted.store(n + 1, std::memory_order_release);
    return true;
}

// G2_GX_DUMP_AT=100,2000,...: in the logged frame, save the screen buffer (colour and
// alpha) as it is just before those draws: efb_00100.bmp / efba_00100.bmp.
void save_bmp(const char* path, const uint32_t* px, int w, int h);
static void maybe_dump_efb() {
    static long frame = -1, idx = 0;
    static std::vector<long> at = [] {
        std::vector<long> v; const char* e = std::getenv("G2_GX_DUMP_AT");
        while (e && *e) { v.push_back(std::atol(e)); e = std::strchr(e, ','); if (e) e++; }
        return v;
    }();
    if (at.empty() || !gpu_active()) return;
    if (frame != (long)stats.xfbCopies) { frame = (long)stats.xfbCopies; idx = 0; }
    long i = idx++;
    if (std::find(at.begin(), at.end(), i) == at.end()) return;
    std::vector<uint32_t> px(640 * 528), al(640 * 528);
    gpu_read_efb(0, 0, 640, 528, px.data());
    std::vector<uint32_t> flip(640 * 528);
    for (int y = 0; y < 528; y++) for (int x = 0; x < 640; x++) {
        uint32_t p = px[(527 - y) * 640 + x]; flip[y * 640 + x] = p;
        uint32_t a = p & 0xFF; al[y * 640 + x] = a << 24 | a << 16 | a << 8;
    }
    uint64_t sum = 0; for (uint32_t q : px) sum = sum * 31 + q;
    std::fprintf(stderr, "[efbdump] draw %ld frame %ld sum %016llX\n", i, frame, (unsigned long long)sum);
    char name[64];
    std::snprintf(name, sizeof name, "efb_%05ld.bmp", i); save_bmp(name, flip.data(), 640, 528);
    std::snprintf(name, sizeof name, "efba_%05ld.bmp", i); save_bmp(name, al.data(), 640, 528);
}

void gx_on_draw(uint32_t prim, int fmt, uint32_t count, const uint8_t* data) {
    if (log_this_frame()) { maybe_dump_efb(); static int n = 0; if (n++ < 3 || n == 90) g_dbgVtx = 2; }
    GxTimer timer(g_gxStats.nsDraw);
    if (draw_on_helpers(prim, fmt, count, data)) return;
    auto tA = prof_now();
    Reader r{data};
    static Vtx buf[65536];
    if (count > 65536 || count == 0) return;
    static const bool check = std::getenv("G2_VTX_CHECK") != nullptr;
    const DecodePlan dp = make_decode_plan(fmt);
    const XfPlan xp = make_xf_plan();
    auto one = [&](Reader& rd, uint32_t i) {
        const uint8_t* at = rd.p; int pn;
        decode_planned(rd, dp, pn, buf[i]);
        transform_planned(buf[i], pn, xp, xfMem, xfReg);
        if (check) check_vertex(at, fmt, buf[i], pn, rd.p);
    };
    one(r, 0);   // vertex 0 tells the vertex size; big draws then split the rest over all cores
    size_t vsize = (size_t)(r.p - data);
    const uint32_t kChunk = 64;
    if (count >= 2 * kChunk && raster_pool_size() > 0 && vsize > 0) {
        int jobs = (int)((count - 1 + kChunk - 1) / kChunk);
        raster_parallel(jobs, [&](int j) {
            uint32_t i0 = 1 + (uint32_t)j * kChunk, i1 = std::min(count, i0 + kChunk);
            Reader rr{data + vsize * i0};
            for (uint32_t i = i0; i < i1; i++) one(rr, i);
        });
    } else {
        for (uint32_t i = 1; i < count; i++) one(r, i);
    }
    stats.vertices += count;
    if (log_this_frame()) log_draw(prim, count, buf);
    auto tB = prof_now();
    g_nsVerts += (uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(tB - tA).count(); g_vertsDone += count;
    if (gpu_active()) {
        uint32_t ntri = 0;
        switch (prim) {
            case 0x80: case 0x88: ntri = (count / 4) * 2; break;
            case 0x90: ntri = count / 3; break;
            case 0x98: case 0xA0: ntri = count >= 3 ? count - 2 : 0; break;
            default: stats.linesAndPointsSkipped += count; return;
        }
        if (!ntri) return;
        uint32_t* idx; uint32_t base;
        GpuVtx* out = gpu_begin_draw((int)count, (int)ntri * 3, &idx, &base);
        auto tC = prof_now();
        g_nsSubmit += (uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(tC - tB).count();
        if (!out) return;
        int numTex = (int)(xfReg[0x3F] & 15); if (numTex > 8) numTex = 8;
        for (uint32_t i = 0; i < count; i++) {
            const Vtx& a = buf[i]; GpuVtx& g = out[i];
            std::memcpy(g.pos, a.gpos, sizeof g.pos); std::memcpy(g.clip, a.gclip, sizeof g.clip);
            g.c0[0] = a.r; g.c0[1] = a.g; g.c0[2] = a.b; g.c0[3] = a.a;
            std::memcpy(g.c1, a.c1, 4);
            for (int t = 0; t < numTex; t++) { g.tc[t][0] = a.s[t]; g.tc[t][1] = a.t[t]; g.tc[t][2] = a.q[t]; }
            for (int t = numTex; t < 8; t++) { g.tc[t][0] = g.tc[t][1] = 0; g.tc[t][2] = 1; }
        }
        uint32_t* o = idx;
        auto tri = [&](uint32_t a, uint32_t b, uint32_t c) { o[0] = base + a; o[1] = base + b; o[2] = base + c; o += 3; };
        switch (prim) {
            case 0x80: case 0x88: for (uint32_t i = 0; i + 3 < count; i += 4) { tri(i, i + 1, i + 2); tri(i, i + 2, i + 3); } break;
            case 0x90: for (uint32_t i = 0; i + 2 < count; i += 3) tri(i, i + 1, i + 2); break;
            case 0x98: for (uint32_t i = 0; i + 2 < count; i++) { if (i & 1) tri(i + 1, i, i + 2); else tri(i, i + 1, i + 2); } break;
            case 0xA0: for (uint32_t i = 1; i + 1 < count; i++) tri(0, i, i + 1); break;
        }
        stats.triangles += ntri;
        g_nsPack += (uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(prof_now() - tC).count();
        return;
    }
    switch (prim) {
        case 0x80: case 0x88:                                         // quads
            for (uint32_t i = 0; i + 3 < count; i += 4) { triangle(buf[i], buf[i + 1], buf[i + 2]); triangle(buf[i], buf[i + 2], buf[i + 3]); }
            break;
        case 0x90:                                                    // triangles
            for (uint32_t i = 0; i + 2 < count; i += 3) triangle(buf[i], buf[i + 1], buf[i + 2]);
            break;
        case 0x98:                                                    // triangle strip
            for (uint32_t i = 0; i + 2 < count; i++)
                if (i & 1) triangle(buf[i + 1], buf[i], buf[i + 2]); else triangle(buf[i], buf[i + 1], buf[i + 2]);
            break;
        case 0xA0:                                                    // triangle fan
            for (uint32_t i = 1; i + 1 < count; i++) triangle(buf[0], buf[i], buf[i + 1]);
            break;
        default: stats.linesAndPointsSkipped += count; break;        // lines/points: later
    }
}

const RenderStats& render_stats() { return stats; }
static GxStateRefs state_refs() { return GxStateRefs{cp, xfMem, xfReg, bp, tevReg, tevKonst}; }
bool gx_gpu_start() { return gpu_init(state_refs()); }
bool gx_gpu_start_headless() { return gpu_init_headless(state_refs()); }
const uint32_t* render_efb() { return efbColor; }
const uint32_t* bp_regs() { return bp; }

// XFB (YUYV in game memory) -> RGBA, for showing on screen or saving a picture.
void render_xfb_to_rgba(uint32_t addr, uint32_t width, uint32_t height, uint32_t stride, uint32_t* out) {
    for (uint32_t y = 0; y < height; y++)
        for (uint32_t x = 0; x + 1 < width; x += 2) {
            uint32_t a = addr + y * stride + x * 2;
            float y0 = ld8(a) - 16.0f, u = ld8(a + 1) - 128.0f, y1 = ld8(a + 2) - 16.0f, v = ld8(a + 3) - 128.0f;
            for (int k = 0; k < 2; k++) {
                float yy = 1.164f * (k ? y1 : y0);
                uint8_t R = clamp8(yy + 1.596f * v), G = clamp8(yy - 0.392f * u - 0.813f * v), B = clamp8(yy + 2.017f * u);
                out[y * width + x + k] = (uint32_t)R << 24 | (uint32_t)G << 16 | (uint32_t)B << 8 | 255u;
            }
        }
}
