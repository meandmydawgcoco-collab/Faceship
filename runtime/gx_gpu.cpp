// gx_gpu.cpp - the graphics-chip renderer (OpenGL 3.3).
//
// The CPU still decodes, transforms and lights every vertex exactly as the
// software renderer does (gx_render.cpp). What moves to the graphics chip is
// the expensive part: filling pixels. The Wii's colour combiner ("TEV", up to
// 16 stages) is rebuilt as one shader that reads the game's TEV registers.
//
// Everything is drawn into an "EFB" render target that is the Wii's 640x528
// times a scale factor (G2_SCALE, default from the screen size: 4 = about 4K).
// Copies to the TV buffer stay on the graphics chip and are shown directly.
//
// Texture packs: PNG files named like Dolphin's ("tex1_WxH_hash_..._fmt.png")
// in a "textures" folder next to the program (or G2_TEXTURE_DIR) replace the
// game's textures. G2_DUMP_TEXTURES=1 saves every texture the game uses, with
// those names, into "textures_dump" so packs can be made.
#include "ppc.h"
#include "gx_gpu.h"
#include "gx_texture.h"
#include <SDL3/SDL.h>
#include <SDL3/SDL_opengl.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cmath>
#include <string>
#include <vector>
#include <unordered_map>
#include <filesystem>
#include <algorithm>
#include <mutex>
#include <condition_variable>
#include <thread>
#include <atomic>
#include <functional>
#include <memory>
void vtx_jobs_wait();   // gx_render.cpp: the helper threads finish the vertices they are working out
static std::string g_desc;   // renderer description for the PC menu

namespace fs = std::filesystem;
const uint8_t* tex_tmem_ptr(uint32_t tmemAddr);   // gx_texture.cpp

namespace {
// ---------------------------------------------------------------- OpenGL functions (loaded at run time)
#define GL_FUNCS(F) \
    F(void, Enable, (GLenum)) F(void, Disable, (GLenum)) F(void, Viewport, (GLint, GLint, GLsizei, GLsizei)) \
    F(void, Scissor, (GLint, GLint, GLsizei, GLsizei)) F(void, Clear, (GLbitfield)) \
    F(void, ClearColor, (GLfloat, GLfloat, GLfloat, GLfloat)) F(void, ClearDepth, (GLdouble)) \
    F(void, DepthFunc, (GLenum)) F(void, DepthMask, (GLboolean)) F(void, ColorMask, (GLboolean, GLboolean, GLboolean, GLboolean)) \
    F(void, BlendFunc, (GLenum, GLenum)) F(void, BlendEquation, (GLenum)) F(void, CullFace, (GLenum)) F(void, FrontFace, (GLenum)) \
    F(void, GenTextures, (GLsizei, GLuint*)) F(void, DeleteTextures, (GLsizei, const GLuint*)) F(void, BindTexture, (GLenum, GLuint)) \
    F(void, TexImage2D, (GLenum, GLint, GLint, GLsizei, GLsizei, GLint, GLenum, GLenum, const void*)) \
    F(void, TexParameteri, (GLenum, GLenum, GLint)) F(void, PixelStorei, (GLenum, GLint)) \
    F(void, ReadPixels, (GLint, GLint, GLsizei, GLsizei, GLenum, GLenum, void*)) F(void, DrawArrays, (GLenum, GLint, GLsizei)) \
    F(void, DrawElements, (GLenum, GLsizei, GLenum, const void*)) \
    F(GLenum, GetError, (void)) F(const GLubyte*, GetString, (GLenum)) \
    F(void, ActiveTexture, (GLenum)) F(void, GenVertexArrays, (GLsizei, GLuint*)) F(void, BindVertexArray, (GLuint)) \
    F(void, GenBuffers, (GLsizei, GLuint*)) F(void, BindBuffer, (GLenum, GLuint)) \
    F(void, BufferData, (GLenum, GLsizeiptr, const void*, GLenum)) \
    F(void, VertexAttribPointer, (GLuint, GLint, GLenum, GLboolean, GLsizei, const void*)) F(void, EnableVertexAttribArray, (GLuint)) \
    F(GLuint, CreateShader, (GLenum)) F(void, ShaderSource, (GLuint, GLsizei, const GLchar* const*, const GLint*)) \
    F(void, CompileShader, (GLuint)) F(void, GetShaderiv, (GLuint, GLenum, GLint*)) F(void, GetShaderInfoLog, (GLuint, GLsizei, GLsizei*, GLchar*)) \
    F(GLuint, CreateProgram, (void)) F(void, AttachShader, (GLuint, GLuint)) F(void, LinkProgram, (GLuint)) \
    F(void, GetProgramiv, (GLuint, GLenum, GLint*)) F(void, GetProgramInfoLog, (GLuint, GLsizei, GLsizei*, GLchar*)) \
    F(void, UseProgram, (GLuint)) F(GLint, GetUniformLocation, (GLuint, const GLchar*)) \
    F(void, Uniform1i, (GLint, GLint)) F(void, Uniform1ui, (GLint, GLuint)) F(void, Uniform4iv, (GLint, GLsizei, const GLint*)) \
    F(void, Uniform4uiv, (GLint, GLsizei, const GLuint*)) F(void, Uniform4f, (GLint, GLfloat, GLfloat, GLfloat, GLfloat)) \
    F(void, Uniform1uiv, (GLint, GLsizei, const GLuint*)) F(void, Uniform4fv, (GLint, GLsizei, const GLfloat*)) \
    F(void, GenFramebuffers, (GLsizei, GLuint*)) F(void, BindFramebuffer, (GLenum, GLuint)) \
    F(void, FramebufferTexture2D, (GLenum, GLenum, GLenum, GLuint, GLint)) F(GLenum, CheckFramebufferStatus, (GLenum)) \
    F(void, BlitFramebuffer, (GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLbitfield, GLenum)) \
    F(void, DeleteFramebuffers, (GLsizei, const GLuint*)) F(void, Flush, (void)) \
    F(GLsync, FenceSync, (GLenum, GLbitfield)) F(GLenum, ClientWaitSync, (GLsync, GLbitfield, GLuint64)) F(void, DeleteSync, (GLsync))

#define DECLARE(ret, name, args) typedef ret (APIENTRY* PFN_##name) args; PFN_##name gl##name##_;
GL_FUNCS(DECLARE)
#undef DECLARE

bool load_gl() {
    bool ok = true;
#define LOAD(ret, name, args) gl##name##_ = (PFN_##name)SDL_GL_GetProcAddress("gl" #name); \
    if (!gl##name##_) { std::fprintf(stderr, "[gpu] missing OpenGL function gl" #name "\n"); ok = false; }
    GL_FUNCS(LOAD)
#undef LOAD
    return ok;
}
#define GL(name) gl##name##_

// ---------------------------------------------------------------- XXH64 (texture hashes, Dolphin-compatible names)
const uint64_t P1 = 0x9E3779B185EBCA87ull, P2 = 0xC2B2AE3D27D4EB4Full, P3 = 0x165667B19E3779F9ull,
               P4 = 0x85EBCA77C2B2AE63ull, P5 = 0x27D4EB2F165667C5ull;
inline uint64_t rotl(uint64_t x, int r) { return (x << r) | (x >> (64 - r)); }
inline uint64_t rd64(const uint8_t* p) { uint64_t v; std::memcpy(&v, p, 8); return v; }
inline uint32_t rd32(const uint8_t* p) { uint32_t v; std::memcpy(&v, p, 4); return v; }
inline uint64_t xround(uint64_t acc, uint64_t in) { acc += in * P2; acc = rotl(acc, 31); return acc * P1; }
inline uint64_t xmerge(uint64_t acc, uint64_t v) { acc ^= xround(0, v); return acc * P1 + P4; }
uint64_t xxh64(const uint8_t* p, size_t len, uint64_t seed = 0) {
    const uint8_t* end = p + len; uint64_t h;
    if (len >= 32) {
        uint64_t v1 = seed + P1 + P2, v2 = seed + P2, v3 = seed, v4 = seed - P1;
        const uint8_t* limit = end - 32;
        do { v1 = xround(v1, rd64(p)); v2 = xround(v2, rd64(p + 8)); v3 = xround(v3, rd64(p + 16)); v4 = xround(v4, rd64(p + 24)); p += 32; }
        while (p <= limit);
        h = rotl(v1, 1) + rotl(v2, 7) + rotl(v3, 12) + rotl(v4, 18);
        h = xmerge(h, v1); h = xmerge(h, v2); h = xmerge(h, v3); h = xmerge(h, v4);
    } else h = seed + P5;
    h += (uint64_t)len;
    while (p + 8 <= end) { h ^= xround(0, rd64(p)); h = rotl(h, 27) * P1 + P4; p += 8; }
    if (p + 4 <= end) { h ^= (uint64_t)rd32(p) * P1; h = rotl(h, 23) * P2 + P3; p += 4; }
    while (p < end) { h ^= (*p) * P5; h = rotl(h, 11) * P1; p++; }
    h ^= h >> 33; h *= P2; h ^= h >> 29; h *= P3; h ^= h >> 32;
    return h;
}

// ---------------------------------------------------------------- state
GxStateRefs S;
bool g_active = false;
int g_scale = 2;
const int EFB_W = 640, EFB_H = 528;
GLuint g_efbFbo, g_efbColor, g_efbDepth;
GLuint g_prog, g_vao, g_vbo, g_ibo, g_white, g_quadVao;
GLuint g_presentProg, g_copyProg, g_copyFbo, g_readFbo, g_readTex;
static GLuint g_overlayProg = 0; static GLint u_overlayRect = -1;
GLint u_constAlpha;
GLint u_stages, u_stage, u_reg, u_konst, u_swap, u_alpha, u_tex[8], u_ztex, u_zbias;
struct ProgLocs { GLuint prog; GLint stages, stage, reg, konst, swap, alpha, constAlpha, ztex, zbias,
                  numInd, iref, indSS, indCmd, indMtx, texSize; };
ProgLocs g_progs[4];   // bit 0: depth from a z texture; bit 1: indirect texturing
int g_progIdx = -1;
GLint u_copyFmt, u_copyDepth, u_copyIntensity, u_copyNoAlpha, u_copyRect, u_copySrc;
GLint u_presentRect;
uint64_t g_frame = 1;

struct XfbPicture { GLuint tex = 0; int w = 0, h = 0; } g_xfb;   // the last TV picture
bool g_haveFrame = false;

// ---------------------------------------------------------------- shaders
const char* kVS = R"(#version 330 core
layout(location = 0) in vec4 aPos;
layout(location = 1) in vec2 aClip;
layout(location = 2) in vec4 aC0;
layout(location = 3) in vec4 aC1;
layout(location = 4) in vec3 aT0; layout(location = 5) in vec3 aT1; layout(location = 6) in vec3 aT2; layout(location = 7) in vec3 aT3;
layout(location = 8) in vec3 aT4; layout(location = 9) in vec3 aT5; layout(location = 10) in vec3 aT6; layout(location = 11) in vec3 aT7;
out vec4 vC0; out vec4 vC1;
out vec3 vT0; out vec3 vT1; out vec3 vT2; out vec3 vT3; out vec3 vT4; out vec3 vT5; out vec3 vT6; out vec3 vT7;
void main() {
    gl_Position = aPos;
    gl_ClipDistance[0] = aClip.x; gl_ClipDistance[1] = aClip.y;
    vC0 = aC0; vC1 = aC1;
    vT0 = aT0; vT1 = aT1; vT2 = aT2; vT3 = aT3; vT4 = aT4; vT5 = aT5; vT6 = aT6; vT7 = aT7;
}
)";

// The TEV, mirroring tev() in gx_render.cpp line by line.
const char* kFS = R"(#version 330 core
in vec4 vC0; in vec4 vC1;
in vec3 vT0; in vec3 vT1; in vec3 vT2; in vec3 vT3; in vec3 vT4; in vec3 vT5; in vec3 vT6; in vec3 vT7;
layout(location = 0, index = 0) out vec4 oColor;
layout(location = 0, index = 1) out vec4 oSrc1;   // the TEV alpha, for blending (BP 0x42 only changes what is stored)
uniform int uStages;
uniform uvec4 uStage[16];   // colour env, alpha env, tex/ras ref, konst selects (kc | ka << 8)
uniform ivec4 uReg[4];
uniform ivec4 uKonst[4];
uniform uvec4 uSwap[4];
uniform uint uAlpha;
uniform uint uConstAlpha;
uniform uint uZtex;          // BP 0xF5: z texture format (bits 0-1) and operation (bits 2-3)
uniform int uZbias;          // BP 0xF4
#ifdef IND
// Indirect texturing: a first texture lookup bends the coordinates of later ones (heat haze,
// water, eye highlights...). Values in units of 1/128 texel, like the hardware.
uniform int uNumInd;          // GENMODE bits 16-18
uniform uint uIref;           // BP 0x27: map and coordinate of each indirect stage
uniform uint uIndSS[2];       // BP 0x25/0x26: coordinate scale of each indirect stage
uniform uint uIndCmd[16];     // BP 0x10-0x1F: what each TEV stage does with it
uniform ivec4 uIndMtx[6];     // 3 matrices x 2 rows: (m0, m1, m2, shift)
uniform vec4 uTexSize[8];     // xy: size of texture map n; zw: coordinate scale of texcoord n (SU_SSIZE/TSIZE)
#endif
uniform sampler2D uTex0; uniform sampler2D uTex1; uniform sampler2D uTex2; uniform sampler2D uTex3;
uniform sampler2D uTex4; uniform sampler2D uTex5; uniform sampler2D uTex6; uniform sampler2D uTex7;

vec3 tcoord(int i) {
    if (i == 0) return vT0; if (i == 1) return vT1; if (i == 2) return vT2; if (i == 3) return vT3;
    if (i == 4) return vT4; if (i == 5) return vT5; if (i == 6) return vT6; return vT7;
}
vec4 tsample(int m, vec2 st) {
    if (m == 0) return texture(uTex0, st); if (m == 1) return texture(uTex1, st);
    if (m == 2) return texture(uTex2, st); if (m == 3) return texture(uTex3, st);
    if (m == 4) return texture(uTex4, st); if (m == 5) return texture(uTex5, st);
    if (m == 6) return texture(uTex6, st); return texture(uTex7, st);
}
int konst(uint sel, int comp, bool alpha) {
    if (sel < 8u) return int((8u - sel) * 255u / 8u);
    if (!alpha && sel >= 12u && sel <= 15u) return uKonst[int(sel - 12u)][comp];
    if (sel >= 16u) { int k = int((sel - 16u) & 3u), c = int((sel - 16u) >> 2); return uKonst[k][c]; }
    return 0;
}
ivec4 swz(ivec4 v, uint t) { uvec4 s = uSwap[t]; return ivec4(v[int(s.x)], v[int(s.y)], v[int(s.z)], v[int(s.w)]); }
int combine(int d, int a, int b, int c, uint env) {
    a &= 255; b &= 255; c &= 255;
    float lerp = float(a * (255 - c) + b * c) / 255.0;
    float v = ((env >> 18) & 1u) != 0u ? float(d) - lerp : float(d) + lerp;
    uint bias = (env >> 16) & 3u;
    if (bias == 1u) v += 128.0; else if (bias == 2u) v -= 128.0;
    uint sc = (env >> 20) & 3u;
    if (sc == 1u) v *= 2.0; else if (sc == 2u) v *= 4.0; else if (sc == 3u) v *= 0.5;
    if (((env >> 19) & 1u) != 0u) v = clamp(v, 0.0, 255.0); else v = clamp(v, -1024.0, 1023.0);
    return int(v);
}
bool acmp(uint op, int a, int ref) {
    if (op == 0u) return false; if (op == 1u) return a < ref; if (op == 2u) return a == ref; if (op == 3u) return a <= ref;
    if (op == 4u) return a > ref; if (op == 5u) return a != ref; if (op == 6u) return a >= ref; return true;
}
void main() {
    ivec4 reg[4]; reg[0] = uReg[0]; reg[1] = uReg[1]; reg[2] = uReg[2]; reg[3] = uReg[3];
    ivec4 c0 = ivec4(vC0), c1 = ivec4(vC1);
    ivec4 lastTex = ivec4(0);
#ifdef IND
    ivec3 indtex[4]; indtex[0] = ivec3(0); indtex[1] = ivec3(0); indtex[2] = ivec3(0); indtex[3] = ivec3(0);
    for (int n = 0; n < uNumInd; n++) {
        int imap = int((uIref >> uint(6 * n)) & 7u), icrd = int((uIref >> uint(6 * n + 3)) & 7u);
        uint ss = uIndSS[n >> 1] >> uint((n & 1) * 8);
        vec3 t = tcoord(icrd);
        ivec2 fx = ivec2(floor(t.xy / t.z * uTexSize[icrd].zw * 128.0));
        fx = ivec2(fx.x >> int(ss & 15u), fx.y >> int((ss >> 4) & 15u));
        ivec4 v = ivec4(tsample(imap, vec2(fx) / 128.0 / uTexSize[imap].xy) * 255.0 + 0.5);
        indtex[n] = v.abg;
    }
    ivec2 prevCoord = ivec2(0);
#endif
    for (int i = 0; i < uStages; i++) {
        uvec4 st = uStage[i];
        uint cenv = st.x, aenv = st.y, tref = st.z;
        uint kc = st.w & 255u, ka = (st.w >> 8) & 255u;
        int map = int(tref & 7u), coord = int((tref >> 3) & 7u); bool texOn = ((tref >> 6) & 1u) != 0u; uint chan = (tref >> 7) & 7u;
        ivec4 texRaw = ivec4(255), rasRaw = ivec4(0);
#ifdef IND
        uint icmd = uIndCmd[i];
        int abump = 0;
        {
            int bt = int(icmd & 3u); uint ifmt = (icmd >> 2) & 3u, ibias = (icmd >> 4) & 7u, ibs = (icmd >> 7) & 3u;
            uint mid = (icmd >> 9) & 15u, isw = (icmd >> 13) & 7u, itw = (icmd >> 16) & 7u; bool fb = ((icmd >> 20) & 1u) != 0u;
            ivec3 raw = indtex[bt], crd, ab;
            if (ifmt == 0u) { crd = raw & 255; ab = raw & 0xF8; }
            else if (ifmt == 1u) { crd = raw & 0x1F; ab = raw & 0xE0; }
            else if (ifmt == 2u) { crd = raw & 0x0F; ab = raw & 0xF0; }
            else { crd = raw & 0x07; ab = raw & 0xF8; }
            int bv = ifmt == 0u ? -128 : 1;
            if ((ibias & 1u) != 0u) crd.x += bv; if ((ibias & 2u) != 0u) crd.y += bv; if ((ibias & 4u) != 0u) crd.z += bv;
            if (ibs == 1u) abump = ab.x; else if (ibs == 2u) abump = ab.y; else if (ibs == 3u) abump = ab.z;
            vec3 t = tcoord(coord);
            ivec2 fuv = ivec2(floor(t.xy / t.z * uTexSize[coord].zw * 128.0));
            ivec2 tr = ivec2(0);
            if (mid >= 1u && mid <= 3u) {
                int m = int(mid) - 1; ivec4 r0 = uIndMtx[2 * m], r1 = uIndMtx[2 * m + 1];
                tr = ivec2(r0.x * crd.x + r0.y * crd.y + r0.z * crd.z, r1.x * crd.x + r1.y * crd.y + r1.z * crd.z) >> 3;
                tr = r0.w >= 0 ? tr >> r0.w : tr << -r0.w;
            } else if ((mid >= 5u && mid <= 7u) || (mid >= 9u && mid <= 11u)) {
                int m = int(mid & 3u) - 1; int sh = uIndMtx[2 * m].w;
                tr = (mid < 8u ? fuv * crd.x : fuv * crd.y) >> 8;
                tr = sh >= 0 ? tr >> sh : tr << -sh;
            }
            ivec2 wr;
            wr.x = isw == 0u ? fuv.x : isw == 6u ? 0 : (fuv.x & ((256 >> int(isw - 1u)) * 128 - 1));
            wr.y = itw == 0u ? fuv.y : itw == 6u ? 0 : (fuv.y & ((256 >> int(itw - 1u)) * 128 - 1));
            ivec2 tc = (fb ? prevCoord : ivec2(0)) + wr + tr;
            prevCoord = tc;
            if (texOn) texRaw = ivec4(tsample(map, vec2(tc) / 128.0 / uTexSize[map].xy) * 255.0 + 0.5);
        }
        if (chan == 0u) rasRaw = c0; else if (chan == 1u) rasRaw = c1;
        else if (chan == 5u) rasRaw = ivec4(abump); else if (chan == 6u) rasRaw = ivec4(abump | (abump >> 5));
#else
        if (texOn) { vec3 t = tcoord(coord); texRaw = ivec4(tsample(map, t.xy / t.z) * 255.0 + 0.5); }
        if (chan == 0u) rasRaw = c0; else if (chan == 1u) rasRaw = c1;
#endif
        ivec4 tex = swz(texRaw, (aenv >> 2) & 3u), ras = swz(rasRaw, aenv & 3u);
        if (texOn) lastTex = tex;
        ivec3 cin[4]; int ain[4];
        for (int j = 0; j < 4; j++) {          // j: 0 = a, 1 = b, 2 = c, 3 = d
            uint sel = (cenv >> uint(12 - 4 * j)) & 15u;
            ivec3 v = ivec3(0);
            if (sel == 0u) v = reg[0].rgb; else if (sel == 1u) v = ivec3(reg[0].a);
            else if (sel == 2u) v = reg[1].rgb; else if (sel == 3u) v = ivec3(reg[1].a);
            else if (sel == 4u) v = reg[2].rgb; else if (sel == 5u) v = ivec3(reg[2].a);
            else if (sel == 6u) v = reg[3].rgb; else if (sel == 7u) v = ivec3(reg[3].a);
            else if (sel == 8u) v = tex.rgb; else if (sel == 9u) v = ivec3(tex.a);
            else if (sel == 10u) v = ras.rgb; else if (sel == 11u) v = ivec3(ras.a);
            else if (sel == 12u) v = ivec3(255); else if (sel == 13u) v = ivec3(128);
            else if (sel == 14u) v = ivec3(konst(kc, 0, false), konst(kc, 1, false), konst(kc, 2, false));
            cin[j] = v;
            uint asel = (aenv >> uint(13 - 3 * j)) & 7u;
            int w = 0;
            if (asel == 0u) w = reg[0].a; else if (asel == 1u) w = reg[1].a; else if (asel == 2u) w = reg[2].a;
            else if (asel == 3u) w = reg[3].a; else if (asel == 4u) w = tex.a; else if (asel == 5u) w = ras.a;
            else if (asel == 6u) w = konst(ka, 3, true);
            ain[j] = w;
        }
        int res[4];
        if (((cenv >> 16) & 3u) == 3u) {        // compare mode: d + (a OP b ? c : 0)
            uint mode = (((cenv >> 20) & 3u) << 1) | ((cenv >> 18) & 1u);
            ivec3 A = cin[0] & 255, B = cin[1] & 255;
            for (int k = 0; k < 3; k++) {
                bool hit;
                if (mode == 0u) hit = A.r > B.r; else if (mode == 1u) hit = A.r == B.r;
                else if (mode == 2u) hit = (A.g * 256 + A.r) > (B.g * 256 + B.r);
                else if (mode == 3u) hit = (A.g * 256 + A.r) == (B.g * 256 + B.r);
                else if (mode == 4u) hit = (A.b * 65536 + A.g * 256 + A.r) > (B.b * 65536 + B.g * 256 + B.r);
                else if (mode == 5u) hit = (A.b * 65536 + A.g * 256 + A.r) == (B.b * 65536 + B.g * 256 + B.r);
                else if (mode == 6u) hit = A[k] > B[k]; else hit = A[k] == B[k];
                float v = float(cin[3][k] + (hit ? (cin[2][k] & 255) : 0));
                res[k] = int(((cenv >> 19) & 1u) != 0u ? clamp(v, 0.0, 255.0) : clamp(v, -1024.0, 1023.0));
            }
        } else {
            for (int k = 0; k < 3; k++) res[k] = combine(cin[3][k], cin[0][k], cin[1][k], cin[2][k], cenv);
        }
        if (((aenv >> 16) & 3u) == 3u) {
            uint mode = (((aenv >> 20) & 3u) << 1) | ((aenv >> 18) & 1u);
            ivec3 A = cin[0] & 255, B = cin[1] & 255;   // modes 0-5 compare the colour inputs
            bool hit;
            if (mode == 0u) hit = A.r > B.r; else if (mode == 1u) hit = A.r == B.r;
            else if (mode == 2u) hit = (A.g * 256 + A.r) > (B.g * 256 + B.r);
            else if (mode == 3u) hit = (A.g * 256 + A.r) == (B.g * 256 + B.r);
            else if (mode == 4u) hit = (A.b * 65536 + A.g * 256 + A.r) > (B.b * 65536 + B.g * 256 + B.r);
            else if (mode == 5u) hit = (A.b * 65536 + A.g * 256 + A.r) == (B.b * 65536 + B.g * 256 + B.r);
            else if (mode == 6u) hit = (ain[0] & 255) > (ain[1] & 255); else hit = (ain[0] & 255) == (ain[1] & 255);
            float v = float(ain[3] + (hit ? (ain[2] & 255) : 0));
            res[3] = int(((aenv >> 19) & 1u) != 0u ? clamp(v, 0.0, 255.0) : clamp(v, -1024.0, 1023.0));
        } else {
            res[3] = combine(ain[3], ain[0], ain[1], ain[2], aenv);
        }
        int cd = int((cenv >> 22) & 3u), ad = int((aenv >> 22) & 3u);
        reg[cd].r = res[0]; reg[cd].g = res[1]; reg[cd].b = res[2];
        reg[ad].a = res[3];
    }
    ivec4 outc = reg[0] & 255;   // the chip keeps only the low 8 bits of the last result (Mario's eye holes rely on the wrap)
    int ref0 = int(uAlpha & 255u), ref1 = int((uAlpha >> 8) & 255u);
    bool r0 = acmp((uAlpha >> 16) & 7u, outc.a, ref0), r1 = acmp((uAlpha >> 19) & 7u, outc.a, ref1);
    uint lg = (uAlpha >> 22) & 3u;
    bool pass = lg == 0u ? (r0 && r1) : lg == 1u ? (r0 || r1) : lg == 2u ? (r0 != r1) : (r0 == r1);
    if (!pass) discard;
    oSrc1 = vec4(outc) / 255.0;
    if ((uConstAlpha & 256u) != 0u) outc.a = int(uConstAlpha & 255u);   // BP 0x42: fixed alpha written to the EFB
    oColor = vec4(outc) / 255.0;
#ifdef ZTEX
    // Z texture: the last texture sampled sets (replace) or offsets (add) the pixel's depth.
    // The game uses it to reset the depth buffer with a full-screen quad.
    uint zfmt = uZtex & 3u, zop = (uZtex >> 2) & 3u;
    int zt = zfmt == 0u ? lastTex.a : zfmt == 1u ? lastTex.r + lastTex.a * 256 : lastTex.r * 65536 + lastTex.g * 256 + lastTex.b;
    float zc = zop == 1u ? gl_FragCoord.z * 16777215.0 + float(zt + uZbias) : float(zt + uZbias);
    gl_FragDepth = clamp(zc, 0.0, 16777215.0) / 16777215.0;
#endif
}
)";

// Fullscreen quad helpers: rect = (x0, y0, x1, y1) in 0..1 of the source.
const char* kQuadVS = R"(#version 330 core
uniform vec4 uRect;
out vec2 vUV;
void main() {
    vec2 p = vec2(float(gl_VertexID & 1), float((gl_VertexID >> 1) & 1));
    vUV = mix(uRect.xy, uRect.zw, p);
    gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0);
}
)";
const char* kPresentFS = R"(#version 330 core
in vec2 vUV; out vec4 oColor; uniform sampler2D uSrc;
void main() { oColor = vec4(texture(uSrc, vec2(vUV.x, 1.0 - vUV.y)).rgb, 1.0); }
)";
// The PC menu / on-screen displays: a premultiplied-alpha picture laid over the game.
const char* kOverlayFS = R"(#version 330 core
in vec2 vUV; out vec4 oColor; uniform sampler2D uSrc;
void main() { oColor = texture(uSrc, vec2(vUV.x, 1.0 - vUV.y)); }
)";
// EFB -> texture copies: 0 = colour, 1 = intensity (the Wii's Y formula), 2 = depth.
const char* kCopyFS = R"(#version 330 core
// EFB -> texture copies. The result is stored the way the game will read it
// back (as I8, IA8, RGB565, ...), so e.g. an "alpha only" copy becomes (A,A,A,A).
in vec2 vUV; out vec4 oColor; uniform sampler2D uSrc;
uniform int uFmt;        // copy format, 0-15
uniform int uDepth;      // 1: the source is the depth buffer
uniform int uIntensity;  // 1: convert colour to the Wii's intensity (Y)
uniform int uNoAlpha;    // 1: the EFB has no alpha channel (RGB8 / RGB565 pixel format)
float byte_of(float v) { return floor(v + 0.5) / 255.0; }
void main() {
    vec4 c = texture(uSrc, vUV);
    if (uDepth == 1) {
        float z = floor(clamp(c.r, 0.0, 1.0) * 16777215.0 + 0.5);
        float hi = floor(z / 65536.0), mid = mod(floor(z / 256.0), 256.0), lo = mod(z, 256.0);
        if (uFmt == 6) { oColor = vec4(hi, mid, lo, 255.0) / 255.0; return; }            // Z24X8
        if (uFmt == 3) { oColor = vec4(vec3(mid), hi) / 255.0; return; }                  // Z16 (read as IA8)
        if (uFmt == 11) { oColor = vec4(vec3(lo), mid) / 255.0; return; }                 // Z16L
        if (uFmt == 9) { oColor = vec4(mid) / 255.0; return; }                            // Z8M
        if (uFmt == 10) { oColor = vec4(lo) / 255.0; return; }                            // Z8L
        if (uFmt == 12) { oColor = vec4(vec3(lo), mid) / 255.0; return; }
        oColor = vec4(hi) / 255.0; return;                                                // Z4 / Z8
    }
    if (uNoAlpha == 1) c.a = 1.0;
    if (uIntensity == 1) {
        float y = clamp(0.257 * c.r + 0.504 * c.g + 0.098 * c.b + 16.0 / 255.0, 0.0, 1.0);
        c.rgb = vec3(y);
    }
    if (uFmt == 0 || uFmt == 1 || uFmt == 8) oColor = vec4(c.r);                         // R4 / R8 (I4 / I8)
    else if (uFmt == 2 || uFmt == 3) oColor = vec4(vec3(c.r), c.a);                       // RA4 / RA8 (IA4 / IA8)
    else if (uFmt == 4) oColor = vec4(c.rgb, 1.0);                                        // RGB565
    else if (uFmt == 7) oColor = vec4(c.a);                                               // A8
    else if (uFmt == 9) oColor = vec4(c.g);                                               // G8
    else if (uFmt == 10) oColor = vec4(c.b);                                              // B8
    else if (uFmt == 11) oColor = vec4(vec3(c.g), c.r);                                   // RG8 (read as IA8)
    else if (uFmt == 12) oColor = vec4(vec3(c.b), c.g);                                   // GB8
    else oColor = c;                                                                      // RGB5A3 / RGBA8
}
)";

GLuint compile(GLenum type, const char* src) {
    GLuint s = GL(CreateShader)(type);
    GL(ShaderSource)(s, 1, &src, nullptr);
    GL(CompileShader)(s);
    GLint ok = 0; GL(GetShaderiv)(s, GL_COMPILE_STATUS, &ok);
    if (!ok) { char log[4096]; GL(GetShaderInfoLog)(s, sizeof log, nullptr, log); std::fprintf(stderr, "[gpu] shader error:\n%s\n", log); return 0; }
    return s;
}
GLuint link(const char* vs, const char* fsrc) {
    GLuint v = compile(GL_VERTEX_SHADER, vs), f = compile(GL_FRAGMENT_SHADER, fsrc);
    if (!v || !f) return 0;
    GLuint p = GL(CreateProgram)();
    GL(AttachShader)(p, v); GL(AttachShader)(p, f); GL(LinkProgram)(p);
    GLint ok = 0; GL(GetProgramiv)(p, GL_LINK_STATUS, &ok);
    if (!ok) { char log[4096]; GL(GetProgramInfoLog)(p, sizeof log, nullptr, log); std::fprintf(stderr, "[gpu] link error:\n%s\n", log); return 0; }
    return p;
}

GLuint make_tex(int w, int h, GLint ifmt, GLenum fmt, GLenum type, GLint filter) {
    GLuint t; GL(GenTextures)(1, &t);
    GL(BindTexture)(GL_TEXTURE_2D, t);
    GL(TexImage2D)(GL_TEXTURE_2D, 0, ifmt, w, h, 0, fmt, type, nullptr);
    GL(TexParameteri)(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, filter);
    GL(TexParameteri)(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, filter);
    GL(TexParameteri)(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    GL(TexParameteri)(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    GL(TexParameteri)(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, 0);
    return t;
}

// ---------------------------------------------------------------- textures
// Raw size of a Wii texture in memory: formats are stored in tiles.
void tex_layout(uint32_t fmt, int& bpp, int& bw, int& bh) {
    switch (fmt) {
        case 0: case 8: case 14: bpp = 4; bw = 8; bh = 8; break;   // I4, C4, CMPR
        case 1: case 2: case 9:  bpp = 8; bw = 8; bh = 4; break;   // I8, IA4, C8
        case 6:                  bpp = 32; bw = 4; bh = 4; break;  // RGBA8
        default:                 bpp = 16; bw = 4; bh = 4; break;  // IA8, RGB565, RGB5A3, C14X2
    }
}
uint32_t tex_bytes(uint32_t fmt, uint32_t w, uint32_t h) {
    int bpp, bw, bh; tex_layout(fmt, bpp, bw, bh);
    uint32_t pw = (w + bw - 1) / bw * bw, ph = (h + bh - 1) / bh * bh;
    return pw * ph * (uint32_t)bpp / 8;
}
bool in_ram(uint32_t a, uint32_t len) {
    uint32_t p = a & 0x1FFFFFFF;
    return (p + len <= 0x01800000u) || (p >= 0x10000000u && p + len <= 0x14000000u);
}

struct TexKey {
    uint32_t addr, fmt, w, h, tlutAddr, tlutFmt;
    bool operator==(const TexKey& o) const { return std::memcmp(this, &o, sizeof *this) == 0; }
};
struct TexKeyHash { size_t operator()(const TexKey& k) const { return (size_t)xxh64((const uint8_t*)&k, sizeof k); } };
struct TexEntry { GLuint tex = 0; uint64_t hash = 0; uint64_t checkedFrame = 0; };
std::unordered_map<TexKey, TexEntry, TexKeyHash> g_texCache;

// Texture packs
std::unordered_map<std::string, std::string> g_packFiles;    // "tex1_..." (lower case) -> file path
bool g_dumpTextures = false;
fs::path g_dumpDir;

void scan_pack() {
    fs::path dir;
    if (std::getenv("G2_NO_TEXTURE_PACK")) return;   // turned off in the PC menu
    if (const char* d = std::getenv("G2_TEXTURE_DIR")) dir = d;
    else {
        const char* base = SDL_GetBasePath();
        dir = fs::path(base ? base : "") / "textures";
    }
    std::error_code ec;
    if (!fs::is_directory(dir, ec)) return;
    for (auto it = fs::recursive_directory_iterator(dir, ec); it != fs::recursive_directory_iterator(); it.increment(ec)) {
        if (ec) break;
        if (!it->is_regular_file(ec)) continue;
        std::string ext = it->path().extension().string();
        std::transform(ext.begin(), ext.end(), ext.begin(), ::tolower);
        if (ext != ".png") continue;
        std::string name = it->path().stem().string();
        std::transform(name.begin(), name.end(), name.begin(), ::tolower);
        g_packFiles[name] = it->path().string();
    }
    std::fprintf(stderr, "[gpu] texture pack: %zu replacement pictures in %s\n", g_packFiles.size(), dir.string().c_str());
}

// Dolphin's name for a texture: tex1_<w>x<h>_<hash>[_<palette hash>]_<format>
std::string texture_name(const TexKey& k, uint64_t hash) {
    char buf[96];
    int n = std::snprintf(buf, sizeof buf, "tex1_%ux%u_%016llx", k.w, k.h, (unsigned long long)hash);
    if (k.fmt == 8 || k.fmt == 9 || k.fmt == 10) {
        // palette hash over the colours this texture actually uses
        uint32_t bytes = tex_bytes(k.fmt, k.w, k.h);
        const uint8_t* src = M(k.addr);
        uint32_t lo = 0xFFFF, hi = 0;
        if (k.fmt == 8) for (uint32_t i = 0; i < bytes; i++) { uint32_t a = src[i] >> 4, b = src[i] & 15; lo = std::min({lo, a, b}); hi = std::max({hi, a, b}); }
        else if (k.fmt == 9) for (uint32_t i = 0; i < bytes; i++) { lo = std::min<uint32_t>(lo, src[i]); hi = std::max<uint32_t>(hi, src[i]); }
        else for (uint32_t i = 0; i + 1 < bytes; i += 2) { uint32_t v = (src[i] << 8 | src[i + 1]) & 0x3FFF; lo = std::min(lo, v); hi = std::max(hi, v); }
        if (lo > hi) lo = hi = 0;
        uint64_t th = xxh64(tex_tmem_ptr(k.tlutAddr + lo * 2), (hi - lo + 1) * 2);
        n += std::snprintf(buf + n, sizeof buf - n, "_%016llx", (unsigned long long)th);
    }
    std::snprintf(buf + n, sizeof buf - n, "_%u", k.fmt);
    return buf;
}

bool upload_replacement(GLuint tex, const std::string& name) {
    auto it = g_packFiles.find(name);
    if (it == g_packFiles.end()) return false;
    SDL_Surface* s = SDL_LoadPNG(it->second.c_str());
    if (!s) return false;
    SDL_Surface* c = SDL_ConvertSurface(s, SDL_PIXELFORMAT_ABGR8888);   // bytes R, G, B, A
    SDL_DestroySurface(s);
    if (!c) return false;
    GL(BindTexture)(GL_TEXTURE_2D, tex);
    GL(PixelStorei)(GL_UNPACK_ROW_LENGTH, c->pitch / 4);
    GL(TexImage2D)(GL_TEXTURE_2D, 0, GL_RGBA8, c->w, c->h, 0, GL_RGBA, GL_UNSIGNED_BYTE, c->pixels);
    GL(PixelStorei)(GL_UNPACK_ROW_LENGTH, 0);
    SDL_DestroySurface(c);
    return true;
}

void dump_texture(const std::string& name, const DecodedTexture& d) {
    fs::path p = g_dumpDir / (name + ".png");
    std::error_code ec;
    if (fs::exists(p, ec)) return;
    std::vector<uint8_t> px(d.pixels.size() * 4);
    for (size_t i = 0; i < d.pixels.size(); i++) {
        uint32_t v = d.pixels[i];
        px[4 * i] = v >> 24; px[4 * i + 1] = (v >> 16) & 255; px[4 * i + 2] = (v >> 8) & 255; px[4 * i + 3] = v & 255;
    }
    SDL_Surface* s = SDL_CreateSurfaceFrom((int)d.width, (int)d.height, SDL_PIXELFORMAT_ABGR8888, px.data(), (int)d.width * 4);
    if (s) { SDL_SavePNG(s, p.string().c_str()); SDL_DestroySurface(s); }
}

// EFB copies the game made into texture memory: drawn on the GPU, used on the GPU.
struct EfbCopy { GLuint tex = 0; int w = 0, h = 0; uint64_t memHash = 0; };
std::unordered_map<uint32_t, EfbCopy> g_efbCopies;   // by address (physical)
uint64_t mem_probe(uint32_t addr) { return in_ram(addr, 256) ? xxh64(M(addr), 256) : 0; }

void break_batch();
GLuint texture_for(const TexKey& k) {
    uint32_t bytes = tex_bytes(k.fmt, k.w, k.h);
    auto ec = g_efbCopies.find(k.addr & 0x1FFFFFFF);
    if (ec != g_efbCopies.end()) {
        if (ec->second.memHash == mem_probe(k.addr)) return ec->second.tex;   // still the picture we copied there
        g_efbCopies.erase(ec);
    }
    if (!in_ram(k.addr, bytes)) return g_white;
    TexEntry& e = g_texCache[k];
    if (e.tex && e.checkedFrame == g_frame) return e.tex;
    uint64_t h = xxh64(M(k.addr), bytes);
    if (e.tex && e.hash == h) { e.checkedFrame = g_frame; return e.tex; }
    break_batch();   // pending draws may still use the old picture
    if (!e.tex) GL(GenTextures)(1, &e.tex);
    e.hash = h; e.checkedFrame = g_frame;
    std::string name;
    if (!g_packFiles.empty() || g_dumpTextures) name = texture_name(k, h);
    if (!g_packFiles.empty() && upload_replacement(e.tex, name)) return e.tex;
    const DecodedTexture& d = tex_decode(k.addr | 0x80000000u, k.fmt, k.w, k.h, k.tlutAddr, k.tlutFmt);
    if (d.pixels.size() < (size_t)k.w * k.h) return g_white;
    GL(BindTexture)(GL_TEXTURE_2D, e.tex);
    GL(TexImage2D)(GL_TEXTURE_2D, 0, GL_RGBA8, (GLsizei)k.w, (GLsizei)k.h, 0, GL_RGBA, GL_UNSIGNED_INT_8_8_8_8, d.pixels.data());
    GL(TexParameteri)(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, 0);
    if (g_dumpTextures) dump_texture(name, d);
    return e.tex;
}

GLint wrap_mode(uint32_t m) { return m == 1 ? GL_REPEAT : m == 2 ? GL_MIRRORED_REPEAT : GL_CLAMP_TO_EDGE; }

GLenum blend_factor(uint32_t f, bool src, bool noAlpha = false) {
    if (noAlpha && f == 6) return GL_ONE;     // no alpha in the EFB: it reads as fully opaque
    if (noAlpha && f == 7) return GL_ZERO;
    switch (f) {
        case 0: return GL_ZERO; case 1: return GL_ONE;
        case 2: return src ? GL_DST_COLOR : GL_SRC_COLOR;
        case 3: return src ? GL_ONE_MINUS_DST_COLOR : GL_ONE_MINUS_SRC_COLOR;
        case 4: return 0x8589 /* GL_SRC1_ALPHA */; case 5: return 0x88FB /* GL_ONE_MINUS_SRC1_ALPHA */;
        case 6: return GL_DST_ALPHA; default: return GL_ONE_MINUS_DST_ALPHA;
    }
}

// ---------------------------------------------------------------- batching
// The game sends tens of thousands of small draws per frame. Each one's full
// pixel-unit state is gathered into a GxDrawState; consecutive draws with the
// same state are merged into one OpenGL draw.
struct GxDrawState {
    GLuint st[64]; GLint reg[16], kon[16]; GLuint sw[16]; GLuint alpha; GLint stages;
    GLuint depthFunc, depthMask, colorMask, blend, cull;   // packed pixel-unit settings
    GLuint constAlpha, ztex; GLint zbias;
    GLint numInd; GLuint iref, indSS[2], indCmd[16]; GLint indMtx[24]; GLint texSize[32];   // indirect texturing
    GLint sc[4];
    GLuint tex[8], wrap[8], filt[8];
};
GxDrawState g_cur;
bool g_curValid = false;
std::vector<GpuVtx> g_pending;
std::vector<uint32_t> g_pendingIdx;
uint64_t g_statDraws = 0, g_statBatches = 0, g_nsGather = 0;
static const bool kGpuStats = std::getenv("G2_GPU_STATS") != nullptr;
inline uint64_t now_ns() { return kGpuStats ? SDL_GetTicksNS() : 0; }

void bind_efb_only() { GL(BindFramebuffer)(GL_FRAMEBUFFER, g_efbFbo); GL(Viewport)(0, 0, EFB_W * g_scale, EFB_H * g_scale); }

void flush() {
    vtx_jobs_wait();
    if (g_pendingIdx.empty()) { g_pending.clear(); return; }
    bind_efb_only();
    GL(UseProgram)(g_prog);
    GL(BindVertexArray)(g_vao);
    GL(BindBuffer)(GL_ARRAY_BUFFER, g_vbo);
    GL(BufferData)(GL_ARRAY_BUFFER, (GLsizeiptr)(sizeof(GpuVtx) * g_pending.size()), g_pending.data(), GL_STREAM_DRAW);
    GL(BufferData)(GL_ELEMENT_ARRAY_BUFFER, (GLsizeiptr)(4 * g_pendingIdx.size()), g_pendingIdx.data(), GL_STREAM_DRAW);
    GL(DrawElements)(GL_TRIANGLES, (GLsizei)g_pendingIdx.size(), GL_UNSIGNED_INT, nullptr);
    g_pending.clear(); g_pendingIdx.clear();
    g_statBatches++;
}

void gather_state(GxDrawState& d) {
    std::memset(&d, 0, sizeof d);
    const uint32_t* bp = S.bp;
    d.stages = (GLint)((bp[0x00] >> 10) & 15) + 1;
    for (int i = 0; i < d.stages; i++) {
        uint32_t ksel = bp[0xF6 + i / 2];
        uint32_t kc = (i & 1) ? (ksel >> 14) & 31 : (ksel >> 4) & 31, ka = (i & 1) ? (ksel >> 19) & 31 : (ksel >> 9) & 31;
        d.st[4 * i] = bp[0xC0 + 2 * i]; d.st[4 * i + 1] = bp[0xC1 + 2 * i];
        d.st[4 * i + 2] = (bp[0x28 + i / 2] >> ((i & 1) ? 12 : 0)) & 0xFFF;
        d.st[4 * i + 3] = kc | ka << 8;
    }
    for (int i = 0; i < 4; i++) for (int k = 0; k < 4; k++) { d.reg[4 * i + k] = S.tevReg[i][k]; d.kon[4 * i + k] = S.tevKonst[i][k]; }
    for (int t = 0; t < 4; t++) {
        uint32_t k0 = bp[0xF6 + 2 * t], k1 = bp[0xF7 + 2 * t];
        d.sw[4 * t] = k0 & 3; d.sw[4 * t + 1] = (k0 >> 2) & 3; d.sw[4 * t + 2] = k1 & 3; d.sw[4 * t + 3] = (k1 >> 2) & 3;
    }
    d.alpha = bp[0xF3] & 0xFFFFFF;
    d.constAlpha = bp[0x42] & 0x1FF;
    d.ztex = ((bp[0xF5] >> 2) & 3) ? (bp[0xF5] & 0xF) : 0;
    {   // indirect texturing: only gathered when used, so other draws still batch together
        static const bool noInd = std::getenv("G2_NO_INDIRECT") != nullptr;
        bool ind = !noInd && ((bp[0x00] >> 16) & 7) != 0;
        for (int i = 0; i < d.stages && !ind && !noInd; i++) if (bp[0x10 + i] & 0x1FFFFF) ind = true;
        if (ind) {
            d.numInd = (GLint)((bp[0x00] >> 16) & 7); if (d.numInd > 4) d.numInd = 4;
            d.iref = bp[0x27] & 0xFFFFFF; d.indSS[0] = bp[0x25] & 0xFFFF; d.indSS[1] = bp[0x26] & 0xFFFF;
            for (int i = 0; i < d.stages; i++) d.indCmd[i] = bp[0x10 + i] & 0x1FFFFF;
            auto s11 = [](uint32_t v) { v &= 0x7FF; return (GLint)((v & 0x400) ? (int)v - 0x800 : (int)v); };
            for (int m = 0; m < 3; m++) {
                uint32_t A = bp[0x06 + 3 * m], B = bp[0x07 + 3 * m], C = bp[0x08 + 3 * m];
                int scale = (int)(((A >> 22) & 3) | ((B >> 22) & 3) << 2 | ((C >> 22) & 3) << 4);
                GLint* r = &d.indMtx[8 * m];
                r[0] = s11(A); r[1] = s11(B); r[2] = s11(C); r[3] = 17 - scale;
                r[4] = s11(A >> 11); r[5] = s11(B >> 11); r[6] = s11(C >> 11); r[7] = 17 - scale;
            }
            for (int t = 0; t < 8; t++) {
                d.texSize[4 * t + 2] = (GLint)(bp[0x30 + 2 * t] & 0xFFFF) + 1;
                d.texSize[4 * t + 3] = (GLint)(bp[0x31 + 2 * t] & 0xFFFF) + 1;
            }
            d.ztex |= 0x100;   // marks "indirect program"
        }
    }
    d.zbias = d.ztex ? (int32_t)(bp[0xF4] & 0xFFFFFF) : 0;
    uint32_t zm = bp[0x40];
    d.depthFunc = (zm & 1) ? GL_NEVER + ((zm >> 1) & 7) : GL_ALWAYS;
    d.depthMask = (zm >> 4) & 1;
    { static const bool noDepth = std::getenv("G2_DBG_NODEPTH") != nullptr; if (noDepth) d.depthFunc = GL_ALWAYS; }
    uint32_t bm = bp[0x41];
    d.colorMask = ((bm >> 3) & 1) | ((bm >> 4) & 1) << 1;
    uint32_t pixfmt = bp[0x43] & 7;
    d.blend = (bm & 1) ? (1 | (bm & 0xFE0)) : 0;
    if (d.blend && (pixfmt == 0 || pixfmt == 2)) d.blend |= 1u << 16;   // EFB without alpha
    d.cull = (bp[0x00] >> 14) & 3;
    int sy0 = (int)(bp[0x20] & 0x7FF) - 342, sx0 = (int)((bp[0x20] >> 12) & 0x7FF) - 342;   // BP 0x20: top in bits 0-10, left in 12-22
    int sy1 = (int)(bp[0x21] & 0x7FF) - 342, sx1 = (int)((bp[0x21] >> 12) & 0x7FF) - 342;
    if (!bp[0x21]) { sx0 = 0; sy0 = 0; sx1 = EFB_W - 1; sy1 = EFB_H - 1; }
    sx0 = std::max(sx0, 0); sy0 = std::max(sy0, 0); sx1 = std::min(sx1, EFB_W - 1); sy1 = std::min(sy1, EFB_H - 1);
    if (sx1 < sx0 || sy1 < sy0) { d.sc[0] = d.sc[1] = d.sc[2] = d.sc[3] = 0; }
    else { d.sc[0] = sx0 * g_scale; d.sc[1] = sy0 * g_scale; d.sc[2] = (sx1 - sx0 + 1) * g_scale; d.sc[3] = (sy1 - sy0 + 1) * g_scale; }
    bool want[8] = {};
    for (int i = 0; i < d.stages; i++) {
        uint32_t tref = bp[0x28 + i / 2] >> ((i & 1) ? 12 : 0);
        if ((tref >> 6) & 1) want[tref & 7] = true;
    }
    for (int n = 0; n < d.numInd; n++) want[(d.iref >> (6 * n)) & 7] = true;
    for (int m = 0; m < 8; m++) {
        d.tex[m] = g_white;
        if (!want[m]) continue;
        uint32_t mode0 = bp[m < 4 ? 0x80 + m : 0xA0 + m - 4];
        uint32_t img0  = bp[m < 4 ? 0x88 + m : 0xA8 + m - 4];
        uint32_t img3  = bp[m < 4 ? 0x94 + m : 0xB4 + m - 4];
        uint32_t tlut  = bp[m < 4 ? 0x98 + m : 0xB8 + m - 4];
        TexKey k{ (img3 & 0xFFFFFF) << 5, (img0 >> 20) & 15, (img0 & 0x3FF) + 1, ((img0 >> 10) & 0x3FF) + 1,
                  (tlut & 0x3FF) << 9, (tlut >> 10) & 3 };
        if (k.fmt != 8 && k.fmt != 9 && k.fmt != 10) { k.tlutAddr = 0; k.tlutFmt = 0; }
        d.tex[m] = k.addr ? texture_for(k) : g_white;
        if (d.ztex & 0x100) { d.texSize[4 * m] = (GLint)k.w; d.texSize[4 * m + 1] = (GLint)k.h; }
        d.wrap[m] = (mode0 & 15);
        d.filt[m] = ((mode0 >> 4) & 1) | ((mode0 >> 7) & 1) << 1;
    }
}

void set_gl_state(const GxDrawState& d, const GxDrawState* old) {
    bool all = old == nullptr;
    if (all || d.depthFunc != old->depthFunc) GL(DepthFunc)(d.depthFunc);
    if (all || d.depthMask != old->depthMask) GL(DepthMask)(d.depthMask ? GL_TRUE : GL_FALSE);
    if (all || d.colorMask != old->colorMask) { bool c = d.colorMask & 1, a = (d.colorMask >> 1) & 1; GL(ColorMask)(c, c, c, a); }
    if (all || d.blend != old->blend) {
        if (d.blend & 1) {
            GL(Enable)(GL_BLEND);
            if ((d.blend >> 11) & 1) { GL(BlendEquation)(GL_FUNC_REVERSE_SUBTRACT); GL(BlendFunc)(GL_ONE, GL_ONE); }
            else { GL(BlendEquation)(GL_FUNC_ADD); GL(BlendFunc)(blend_factor((d.blend >> 8) & 7, true, (d.blend >> 16) & 1), blend_factor((d.blend >> 5) & 7, false, (d.blend >> 16) & 1)); }
        } else GL(Disable)(GL_BLEND);
    }
    if (all || d.cull != old->cull) {
        if (d.cull == 0) GL(Disable)(GL_CULL_FACE);
        else { GL(Enable)(GL_CULL_FACE); GL(FrontFace)(GL_CCW);   /* screen row 0 is at the bottom of our render target, which mirrors the winding: the Wii's clockwise front faces arrive counter-clockwise */ GL(CullFace)(d.cull == 1 ? GL_BACK : d.cull == 2 ? GL_FRONT : GL_FRONT_AND_BACK); }
    }
    if (all || std::memcmp(d.sc, old->sc, sizeof d.sc)) GL(Scissor)(d.sc[0], d.sc[1], d.sc[2], d.sc[3]);
    int pi = ((d.ztex & 0xFF) ? 1 : 0) | ((d.ztex & 0x100) ? 2 : 0);
    const ProgLocs& L = g_progs[pi];
    bool allU = all || pi != g_progIdx;      // each program keeps its own uniform values
    if (pi != g_progIdx) { g_progIdx = pi; g_prog = L.prog; }
    GL(UseProgram)(g_prog);
    if (allU) old = nullptr;
    bool au = old == nullptr;
    if (au || d.stages != old->stages) GL(Uniform1i)(L.stages, d.stages);
    if (au || std::memcmp(d.st, old->st, sizeof d.st)) GL(Uniform4uiv)(L.stage, 16, d.st);
    if (au || std::memcmp(d.reg, old->reg, sizeof d.reg)) GL(Uniform4iv)(L.reg, 4, d.reg);
    if (au || std::memcmp(d.kon, old->kon, sizeof d.kon)) GL(Uniform4iv)(L.konst, 4, d.kon);
    if (au || std::memcmp(d.sw, old->sw, sizeof d.sw)) GL(Uniform4uiv)(L.swap, 4, d.sw);
    if (au || d.alpha != old->alpha) GL(Uniform1ui)(L.alpha, d.alpha);
    if (au || d.constAlpha != old->constAlpha) GL(Uniform1ui)(L.constAlpha, d.constAlpha);
    if (pi & 1) { GL(Uniform1ui)(L.ztex, d.ztex & 0xFF); GL(Uniform1i)(L.zbias, d.zbias); }
    if (pi & 2) {
        GL(Uniform1i)(L.numInd, d.numInd); GL(Uniform1ui)(L.iref, d.iref);
        GL(Uniform1uiv)(L.indSS, 2, d.indSS); GL(Uniform1uiv)(L.indCmd, 16, d.indCmd);
        GL(Uniform4iv)(L.indMtx, 6, d.indMtx);
        float ts[32]; for (int i = 0; i < 32; i++) ts[i] = d.texSize[i] ? (float)d.texSize[i] : 1.0f;
        GL(Uniform4fv)(L.texSize, 8, ts);
    }
    if (allU) { old = nullptr; all = true; }
    for (int m = 0; m < 8; m++) {
        if (!all && d.tex[m] == old->tex[m] && d.wrap[m] == old->wrap[m] && d.filt[m] == old->filt[m]) continue;
        GL(ActiveTexture)(GL_TEXTURE0 + m);
        GL(BindTexture)(GL_TEXTURE_2D, d.tex[m]);
        if (d.tex[m] == g_white) continue;
        GL(TexParameteri)(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, wrap_mode(d.wrap[m] & 3));
        GL(TexParameteri)(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, wrap_mode((d.wrap[m] >> 2) & 3));
        GL(TexParameteri)(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, (d.filt[m] & 1) ? GL_LINEAR : GL_NEAREST);
        GL(TexParameteri)(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, (d.filt[m] & 2) ? GL_LINEAR : GL_NEAREST);
    }
}

// Anything that touches GL outside the batch (copies, clears, uploads) must
// first draw what's pending, and afterwards the full state is sent again.
void break_batch() { flush(); g_curValid = false; }


void bind_efb() {
    GL(BindFramebuffer)(GL_FRAMEBUFFER, g_efbFbo);
    GL(Viewport)(0, 0, EFB_W * g_scale, EFB_H * g_scale);
}

int pick_scale() {
    if (const char* e = std::getenv("G2_SCALE")) return std::clamp(std::atoi(e), 1, 8);
    const SDL_DisplayMode* dm = SDL_GetCurrentDisplayMode(SDL_GetPrimaryDisplay());
    int h = dm ? dm->h : 1080;
    return std::clamp((h + 240) / 480, 1, 6);   // 1080p -> 2, 1440p -> 3, 4K -> 5
}

bool setup() {
    if (!load_gl()) return false;
    std::fprintf(stderr, "[gpu] OpenGL: %s (%s)\n", (const char*)GL(GetString)(GL_RENDERER), (const char*)GL(GetString)(GL_VERSION));
    for (int pi = 0; pi < 4; pi++) {
        std::string src = kFS;
        if (pi & 1) src.insert(src.find('\n') + 1, "#define ZTEX 1\n");
        if (pi & 2) src.insert(src.find('\n') + 1, "#define IND 1\n");
        GLuint pr = link(kVS, src.c_str());
        if (!pr) return false;
        ProgLocs& L = g_progs[pi];
        L.prog = pr;
        L.stages = GL(GetUniformLocation)(pr, "uStages"); L.stage = GL(GetUniformLocation)(pr, "uStage");
        L.reg = GL(GetUniformLocation)(pr, "uReg"); L.konst = GL(GetUniformLocation)(pr, "uKonst");
        L.swap = GL(GetUniformLocation)(pr, "uSwap"); L.alpha = GL(GetUniformLocation)(pr, "uAlpha");
        L.constAlpha = GL(GetUniformLocation)(pr, "uConstAlpha");
        L.ztex = GL(GetUniformLocation)(pr, "uZtex"); L.zbias = GL(GetUniformLocation)(pr, "uZbias");
        L.numInd = GL(GetUniformLocation)(pr, "uNumInd"); L.iref = GL(GetUniformLocation)(pr, "uIref");
        L.indSS = GL(GetUniformLocation)(pr, "uIndSS"); L.indCmd = GL(GetUniformLocation)(pr, "uIndCmd");
        L.indMtx = GL(GetUniformLocation)(pr, "uIndMtx"); L.texSize = GL(GetUniformLocation)(pr, "uTexSize");
        GL(UseProgram)(pr);
        for (int i = 0; i < 8; i++) { char n[16]; std::snprintf(n, sizeof n, "uTex%d", i); GL(Uniform1i)(GL(GetUniformLocation)(pr, n), i); }
    }
    g_prog = g_progs[0].prog; g_progIdx = 0;
    g_presentProg = link(kQuadVS, kPresentFS);
    g_overlayProg = link(kQuadVS, kOverlayFS);
    g_copyProg = link(kQuadVS, kCopyFS);
    if (!g_prog || !g_presentProg || !g_copyProg) return false;
    u_stages = GL(GetUniformLocation)(g_prog, "uStages"); u_stage = GL(GetUniformLocation)(g_prog, "uStage");
    u_reg = GL(GetUniformLocation)(g_prog, "uReg"); u_konst = GL(GetUniformLocation)(g_prog, "uKonst");
    u_swap = GL(GetUniformLocation)(g_prog, "uSwap"); u_alpha = GL(GetUniformLocation)(g_prog, "uAlpha");
    u_constAlpha = GL(GetUniformLocation)(g_prog, "uConstAlpha");
    GL(UseProgram)(g_prog);
    for (int i = 0; i < 8; i++) { char n[16]; std::snprintf(n, sizeof n, "uTex%d", i); GL(Uniform1i)(GL(GetUniformLocation)(g_prog, n), i); }
    u_copyFmt = GL(GetUniformLocation)(g_copyProg, "uFmt"); u_copyDepth = GL(GetUniformLocation)(g_copyProg, "uDepth");
    u_copyIntensity = GL(GetUniformLocation)(g_copyProg, "uIntensity"); u_copyNoAlpha = GL(GetUniformLocation)(g_copyProg, "uNoAlpha"); u_copyRect = GL(GetUniformLocation)(g_copyProg, "uRect");
    u_presentRect = GL(GetUniformLocation)(g_presentProg, "uRect");
    u_overlayRect = g_overlayProg ? GL(GetUniformLocation)(g_overlayProg, "uRect") : -1;
    GL(UseProgram)(g_copyProg); GL(Uniform1i)(GL(GetUniformLocation)(g_copyProg, "uSrc"), 0);
    GL(UseProgram)(g_presentProg); GL(Uniform1i)(GL(GetUniformLocation)(g_presentProg, "uSrc"), 0);

    g_scale = pick_scale();
    g_efbColor = make_tex(EFB_W * g_scale, EFB_H * g_scale, GL_RGBA8, GL_RGBA, GL_UNSIGNED_BYTE, GL_LINEAR);
    g_efbDepth = make_tex(EFB_W * g_scale, EFB_H * g_scale, GL_DEPTH_COMPONENT24, GL_DEPTH_COMPONENT, GL_UNSIGNED_INT, GL_NEAREST);
    GL(GenFramebuffers)(1, &g_efbFbo);
    GL(BindFramebuffer)(GL_FRAMEBUFFER, g_efbFbo);
    GL(FramebufferTexture2D)(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, g_efbColor, 0);
    GL(FramebufferTexture2D)(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_TEXTURE_2D, g_efbDepth, 0);
    if (GL(CheckFramebufferStatus)(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) { std::fprintf(stderr, "[gpu] EFB render target failed\n"); return false; }
    GL(GenFramebuffers)(1, &g_copyFbo);
    GL(GenFramebuffers)(1, &g_readFbo);
    g_readTex = make_tex(EFB_W, EFB_H, GL_RGBA8, GL_RGBA, GL_UNSIGNED_BYTE, GL_NEAREST);
    GL(BindFramebuffer)(GL_FRAMEBUFFER, g_readFbo);
    GL(FramebufferTexture2D)(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, g_readTex, 0);

    uint32_t white = 0xFFFFFFFFu;
    g_white = make_tex(1, 1, GL_RGBA8, GL_RGBA, GL_UNSIGNED_BYTE, GL_NEAREST);
    GL(TexImage2D)(GL_TEXTURE_2D, 0, GL_RGBA8, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, &white);

    GL(GenVertexArrays)(1, &g_vao); GL(BindVertexArray)(g_vao);
    GL(GenBuffers)(1, &g_vbo); GL(BindBuffer)(GL_ARRAY_BUFFER, g_vbo);
    const GLsizei stride = sizeof(GpuVtx);
    GL(VertexAttribPointer)(0, 4, GL_FLOAT, GL_FALSE, stride, (void*)offsetof(GpuVtx, pos));
    GL(VertexAttribPointer)(1, 2, GL_FLOAT, GL_FALSE, stride, (void*)offsetof(GpuVtx, clip));
    GL(VertexAttribPointer)(2, 4, GL_UNSIGNED_BYTE, GL_FALSE, stride, (void*)offsetof(GpuVtx, c0));
    GL(VertexAttribPointer)(3, 4, GL_UNSIGNED_BYTE, GL_FALSE, stride, (void*)offsetof(GpuVtx, c1));
    for (int i = 0; i < 8; i++) GL(VertexAttribPointer)(4 + i, 3, GL_FLOAT, GL_FALSE, stride, (void*)(offsetof(GpuVtx, tc) + 12 * i));
    for (int i = 0; i < 12; i++) GL(EnableVertexAttribArray)(i);
    GL(GenBuffers)(1, &g_ibo); GL(BindBuffer)(GL_ELEMENT_ARRAY_BUFFER, g_ibo);   // remembered by the VAO
    GL(GenVertexArrays)(1, &g_quadVao);
    GL(Enable)(GL_CLIP_DISTANCE0); GL(Enable)(GL_CLIP_DISTANCE1);
    GL(Enable)(GL_DEPTH_CLAMP);   // the Wii's own near/far planes (clip distances) do the clipping

    bind_efb();
    GL(Disable)(GL_SCISSOR_TEST);
    GL(ClearColor)(0, 0, 0, 0); GL(ClearDepth)(1.0);
    GL(Clear)(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);

    g_dumpTextures = std::getenv("G2_DUMP_TEXTURES") != nullptr;
    if (g_dumpTextures) {
        const char* base = SDL_GetBasePath();
        g_dumpDir = fs::path(base ? base : "") / "textures_dump" / "SB4E01";
        std::error_code ec; fs::create_directories(g_dumpDir, ec);
        std::fprintf(stderr, "[gpu] saving the game's textures to %s\n", g_dumpDir.string().c_str());
    }
    scan_pack();
    if (GL(GetError)() != GL_NO_ERROR) std::fprintf(stderr, "[gpu] note: OpenGL reported an error during setup\n");
    std::fprintf(stderr, "[gpu] drawing on the graphics chip at %dx%d (%dx the Wii's resolution)\n", EFB_W * g_scale, EFB_H * g_scale, g_scale);
    {   char b[256]; std::snprintf(b, sizeof b, "%s, %dx%d (%dx)", (const char*)GL(GetString)(GL_RENDERER), EFB_W * g_scale, EFB_H * g_scale, g_scale); g_desc = b; }
    return true;
}
}  // namespace

// ---------------------------------------------------------------- public
bool gpu_active() { return g_active; }
int gpu_scale() { return g_scale; }
bool gpu_has_frame() { return g_haveFrame; }

bool gpu_init(const GxStateRefs& refs) {
    S = refs;
    if (std::getenv("G2_RENDERER") && std::string(std::getenv("G2_RENDERER")) == "software") return false;
    g_active = setup();
    if (!g_active) std::fprintf(stderr, "[gpu] graphics-chip renderer unavailable; using the CPU renderer\n");
    return g_active;
}

static SDL_Window* g_hiddenWin = nullptr;
static SDL_GLContext g_hiddenCtx = nullptr;
static void (*g_presentHook)() = nullptr;
void gpu_set_present_hook(void (*hook)()) { g_presentHook = hook; }
void gpu_headless_release() { if (g_hiddenWin) SDL_GL_MakeCurrent(g_hiddenWin, nullptr); }
void gpu_headless_bind() { if (g_hiddenWin) SDL_GL_MakeCurrent(g_hiddenWin, g_hiddenCtx); }

bool gpu_init_headless(const GxStateRefs& refs) {
    if (!SDL_Init(SDL_INIT_VIDEO)) return false;
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 3);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 3);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_CORE);
    SDL_Window* w = SDL_CreateWindow("galaxy2 (hidden)", 64, 64, SDL_WINDOW_OPENGL | SDL_WINDOW_HIDDEN);
    if (!w) return false;
    SDL_GLContext ctx = SDL_GL_CreateContext(w);
    if (!ctx) return false;
    SDL_GL_MakeCurrent(w, ctx);
    g_hiddenWin = w; g_hiddenCtx = ctx;
    return gpu_init(refs);
}

static bool g_stateDirty = true;
void gpu_state_dirty() { g_stateDirty = true; }

uint32_t g_skipBlend[8]; int g_skipBlendN = 0;
const uint32_t* bp_regs();
GpuVtx* gpu_begin_draw(int nv, int ni, uint32_t** idx, uint32_t* base) {
    if (g_skipBlendN) {   // debugging: "!skipblend XXXX" hides every draw with that blend-mode value
        uint32_t bm = bp_regs()[0x41] & 0xFFFF;
        for (int k = 0; k < g_skipBlendN; k++) if (g_skipBlend[k] == bm) return nullptr;
    }
    if (!g_active || ni < 3) return nullptr;
    g_statDraws++;
    if (g_stateDirty || !g_curValid) {
        static GxDrawState next;
        uint64_t t0 = now_ns();
        gather_state(next);                       // may upload textures (which ends the batch)
        g_nsGather += now_ns() - t0;
        g_stateDirty = false;
        if (!g_curValid || std::memcmp(&next, &g_cur, sizeof next) != 0) {
            flush();
            bind_efb_only();
            GL(Enable)(GL_DEPTH_TEST); GL(Enable)(GL_SCISSOR_TEST);
            set_gl_state(next, g_curValid ? &g_cur : nullptr);
            g_cur = next; g_curValid = true;
        }
    }
    *base = (uint32_t)g_pending.size();
    if (g_pending.size() + (size_t)nv > g_pending.capacity()) {   // the batch moves in memory: helpers first
        vtx_jobs_wait();
        g_pending.reserve(std::max(g_pending.capacity() * 2, g_pending.size() + (size_t)nv + 65536));
    }
    g_pending.resize(g_pending.size() + (size_t)nv);
    size_t at = g_pendingIdx.size();
    g_pendingIdx.resize(at + (size_t)ni);
    *idx = g_pendingIdx.data() + at;
    return g_pending.data() + *base;
}

void gpu_draw(const GpuVtx* v, int nv, const uint32_t* idx, int ni) {
    uint32_t* io; uint32_t base;
    GpuVtx* out = gpu_begin_draw(nv, ni, &io, &base);
    if (!out) return;
    std::memcpy(out, v, sizeof(GpuVtx) * (size_t)nv);
    for (int i = 0; i < ni; i++) io[i] = base + idx[i];
}

static bool g_readback = std::getenv("G2_SAVE_FRAMES") != nullptr;
static bool g_readbackOnce = false;   // one picture asked for (G2_LIVE_SHOT)
bool gpu_readback_wanted() { bool r = g_readback || g_readbackOnce; g_readbackOnce = false; return r; }
void gpu_request_readback() { g_readbackOnce = true; }
void gpu_set_readback(bool on) { g_readback = on; }

void gpu_read_efb(int x0, int y0, int w, int h, uint32_t* out) {
    break_batch();
    // scale down to 1x on the GPU, then read
    GL(Disable)(GL_SCISSOR_TEST);
    GL(BindFramebuffer)(GL_READ_FRAMEBUFFER, g_efbFbo);
    GL(BindFramebuffer)(GL_DRAW_FRAMEBUFFER, g_readFbo);
    GL(BlitFramebuffer)(x0 * g_scale, y0 * g_scale, (x0 + w) * g_scale, (y0 + h) * g_scale, 0, 0, w, h, GL_COLOR_BUFFER_BIT, GL_LINEAR);
    GL(BindFramebuffer)(GL_READ_FRAMEBUFFER, g_readFbo);
    GL(PixelStorei)(GL_PACK_ALIGNMENT, 4);
    GL(ReadPixels)(0, 0, w, h, GL_RGBA, GL_UNSIGNED_INT_8_8_8_8, out);
    GL(BindFramebuffer)(GL_FRAMEBUFFER, g_efbFbo);
}

uint32_t gpu_read_depth(int x, int y) {
    break_batch();
    GLuint v = 0xFFFFFFFFu;
    GL(BindFramebuffer)(GL_READ_FRAMEBUFFER, g_efbFbo);
    GL(PixelStorei)(GL_PACK_ALIGNMENT, 4);
    // the middle of the (scaled-up) pixel; EFB row y is render-target row y
    GL(ReadPixels)(x * g_scale + g_scale / 2, y * g_scale + g_scale / 2, 1, 1, GL_DEPTH_COMPONENT, GL_UNSIGNED_INT, &v);
    GL(BindFramebuffer)(GL_FRAMEBUFFER, g_efbFbo);
    return v >> 8;
}

// ---------------------------------------------------------------- full-resolution screenshots
// gpu_request_hires_shot(path): the next TV picture is read back from the graphics chip at the
// resolution it was drawn at (e.g. 1920 wide at 3x), stretched to the picture's shape on screen
// (16:9 or 4:3) and saved as PNG on a helper thread. No menu or read-outs are in it.
static std::mutex g_shotMx;
static std::vector<std::string> g_shotPaths;
void gpu_request_hires_shot(const std::string& path) { std::lock_guard<std::mutex> lk(g_shotMx); g_shotPaths.push_back(path); }
bool widescreen_enabled();   // nand.cpp (the console setting the game draws for)
static float gpu_display_aspect() { return widescreen_enabled() ? 16.0f / 9.0f : 4.0f / 3.0f; }
static void save_hires_shot_if_wanted(int tw, int th) {
    std::vector<std::string> paths;
    { std::lock_guard<std::mutex> lk(g_shotMx); if (g_shotPaths.empty()) return; paths.swap(g_shotPaths); }
    auto px = std::make_shared<std::vector<uint8_t>>((size_t)tw * th * 4);
    GL(BindFramebuffer)(GL_READ_FRAMEBUFFER, g_copyFbo);   // still has the new picture attached
    GL(PixelStorei)(GL_PACK_ALIGNMENT, 4);
    GL(ReadPixels)(0, 0, tw, th, GL_RGBA, GL_UNSIGNED_BYTE, px->data());
    float aspect = gpu_display_aspect();
    int outH = th, outW = (int)std::lround(th * aspect);
    std::thread([px, tw, th, outW, outH, paths] {
        for (size_t i = 3; i < px->size(); i += 4) (*px)[i] = 255;
        SDL_Surface* src = SDL_CreateSurfaceFrom(tw, th, SDL_PIXELFORMAT_RGBA32, px->data(), tw * 4);
        SDL_Surface* out = src ? SDL_CreateSurface(outW, outH, SDL_PIXELFORMAT_RGBA32) : nullptr;
        if (out && SDL_BlitSurfaceScaled(src, nullptr, out, nullptr, SDL_SCALEMODE_LINEAR)) {
            for (const std::string& p : paths) {
                std::error_code ec; std::filesystem::create_directories(std::filesystem::path(p).parent_path(), ec);
                bool ok = SDL_SavePNG(out, p.c_str());
                std::fprintf(stderr, "[gpu] screenshot %s: %s (%dx%d)\n", ok ? "saved" : "FAILED", p.c_str(), outW, outH);
            }
        }
        if (out) SDL_DestroySurface(out);
        if (src) SDL_DestroySurface(src);
    }).detach();
}

static void quad_pass(GLuint prog, GLint rectLoc, float x0, float y0, float x1, float y1) {
    GL(UseProgram)(prog);
    GL(Uniform4f)(rectLoc, x0, y0, x1, y1);
    GL(Disable)(GL_DEPTH_TEST); GL(Disable)(GL_BLEND); GL(Disable)(GL_CULL_FACE); GL(Disable)(GL_SCISSOR_TEST);
    GL(ColorMask)(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    GL(BindVertexArray)(g_quadVao);   // no vertex data: the shader makes the corners
    GL(DrawArrays)(GL_TRIANGLE_STRIP, 0, 4);
}

bool gpu_efb_copy(uint32_t ctrl) {
    break_batch();
    const uint32_t* bp = S.bp;
    int x0 = bp[0x49] & 0x3FF, y0 = (bp[0x49] >> 10) & 0x3FF;
    int w = (bp[0x4A] & 0x3FF) + 1, hgt = ((bp[0x4A] >> 10) & 0x3FF) + 1;
    uint32_t dst = ((bp[0x4B] & 0xFFFFFF) << 5) & 0x1FFFFFFF;
    bool toXfb = (ctrl >> 14) & 1, clear = (ctrl >> 11) & 1;
    w = std::min(w, EFB_W - x0); hgt = std::min(hgt, EFB_H - y0);
    if (toXfb && dst && w > 0 && hgt > 0) {
        float yscale = (bp[0x4E] & 0x1FF) ? 256.0f / (float)(bp[0x4E] & 0x1FF) : 1.0f;
        int outH = std::min(1024, (int)std::lround(hgt * yscale));
        int tw = w * g_scale, th = outH * g_scale;
        if (g_xfb.w != tw || g_xfb.h != th) {
            if (g_xfb.tex) GL(DeleteTextures)(1, &g_xfb.tex);
            g_xfb.tex = make_tex(tw, th, GL_RGBA8, GL_RGBA, GL_UNSIGNED_BYTE, GL_LINEAR);
            g_xfb.w = tw; g_xfb.h = th;
        }
        GL(Disable)(GL_SCISSOR_TEST);
        GL(BindFramebuffer)(GL_READ_FRAMEBUFFER, g_efbFbo);
        GL(BindFramebuffer)(GL_DRAW_FRAMEBUFFER, g_copyFbo);
        GL(FramebufferTexture2D)(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, g_xfb.tex, 0);
        GL(BlitFramebuffer)(x0 * g_scale, y0 * g_scale, (x0 + w) * g_scale, (y0 + hgt) * g_scale, 0, 0, tw, th, GL_COLOR_BUFFER_BIT, GL_LINEAR);
        g_haveFrame = true;
        save_hires_shot_if_wanted(tw, th);
    } else if (!toXfb && dst && w > 0 && hgt > 0) {
        // EFB -> texture: keep it on the GPU, under the address the game will read it from.
        bool half = (ctrl >> 9) & 1, intensity = (ctrl >> 15) & 1;
        bool depth = (bp[0x43] & 7) == 3;   // EFB holds depth (Z24) for this copy
        int ow = half ? std::max(1, w / 2) : w, oh = half ? std::max(1, hgt / 2) : hgt;
        EfbCopy& c = g_efbCopies[dst];
        if (c.w != ow * g_scale || c.h != oh * g_scale) {
            if (c.tex) GL(DeleteTextures)(1, &c.tex);
            c.tex = make_tex(ow * g_scale, oh * g_scale, GL_RGBA8, GL_RGBA, GL_UNSIGNED_BYTE, GL_LINEAR);
            c.w = ow * g_scale; c.h = oh * g_scale;
        }
        GL(BindFramebuffer)(GL_FRAMEBUFFER, g_copyFbo);
        GL(FramebufferTexture2D)(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, c.tex, 0);
        GL(Viewport)(0, 0, c.w, c.h);
        GL(ActiveTexture)(GL_TEXTURE0);
        GL(BindTexture)(GL_TEXTURE_2D, depth ? g_efbDepth : g_efbColor);
        GL(UseProgram)(g_copyProg);
        uint32_t pixfmt = bp[0x43] & 7;
        GL(Uniform1i)(u_copyFmt, (int)(((ctrl >> 4) & 7) | ((ctrl >> 3) & 1) << 3));
        GL(Uniform1i)(u_copyDepth, depth ? 1 : 0);
        GL(Uniform1i)(u_copyIntensity, intensity ? 1 : 0);
        GL(Uniform1i)(u_copyNoAlpha, (pixfmt == 0 || pixfmt == 2) ? 1 : 0);
        // EFB rows go top-down from texture row 0, and so do Wii textures: no flip.
        quad_pass(g_copyProg, u_copyRect, (float)x0 / EFB_W, (float)y0 / EFB_H, (float)(x0 + w) / EFB_W, (float)(y0 + hgt) / EFB_H);
        c.memHash = mem_probe(dst);
        bind_efb();
    }
    if (clear) {
        uint32_t ar = bp[0x4F], gb = bp[0x50];
        bind_efb();
        GL(Enable)(GL_SCISSOR_TEST);
        GL(Scissor)(x0 * g_scale, y0 * g_scale, std::max(0, w) * g_scale, std::max(0, hgt) * g_scale);
        GL(ColorMask)(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE); GL(DepthMask)(GL_TRUE);
        GL(ClearColor)((ar & 0xFF) / 255.0f, ((gb >> 8) & 0xFF) / 255.0f, (gb & 0xFF) / 255.0f, ((ar >> 8) & 0xFF) / 255.0f);
        GL(ClearDepth)((bp[0x51] & 0xFFFFFF) / 16777215.0);
        GL(Clear)(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
    }
    return toXfb;
}

// ---------------------------------------------------------------- showing pictures
// On a thread of its own with a second (shared) OpenGL context: waiting for the
// screen to refresh then never holds up drawing.
// ---- the PC menu laid over the picture (menu.cpp draws it; whichever thread shows pictures uploads it)
static std::mutex g_ovMx;
static std::vector<uint32_t> g_ovPx;
static int g_ovW = 0, g_ovH = 0;
static bool g_ovOn = false, g_ovDirty = false;
static GLuint g_ovTex = 0;
static std::atomic<int> g_wantVsync{-1};
void gpu_set_overlay(const uint32_t* px, int w, int h) {
    std::lock_guard<std::mutex> lk(g_ovMx);
    if (!px || w <= 0 || h <= 0) { g_ovOn = false; return; }
    g_ovPx.assign(px, px + (size_t)w * h); g_ovW = w; g_ovH = h; g_ovOn = true; g_ovDirty = true;
}
void gpu_set_vsync(bool on) { g_wantVsync = on ? 1 : 0; }
static void apply_vsync() {   // on the thread that swaps
    static int have = -2;
    int want = g_wantVsync;
    if (want >= 0 && want != have) { SDL_GL_SetSwapInterval(want); have = want; }
}
static void draw_overlay(GLuint vao, int winW, int winH) {
    std::lock_guard<std::mutex> lk(g_ovMx);
    if (!g_ovOn || !g_overlayProg) return;
    if (!g_ovTex) {
        GL(GenTextures)(1, &g_ovTex);
        GL(BindTexture)(GL_TEXTURE_2D, g_ovTex);
        GL(TexParameteri)(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        GL(TexParameteri)(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        GL(TexParameteri)(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        GL(TexParameteri)(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        g_ovDirty = true;
    }
    GL(ActiveTexture)(GL_TEXTURE0);
    GL(BindTexture)(GL_TEXTURE_2D, g_ovTex);
    if (g_ovDirty) {
        GL(PixelStorei)(GL_UNPACK_ALIGNMENT, 4);
        GL(TexImage2D)(GL_TEXTURE_2D, 0, GL_RGBA8, g_ovW, g_ovH, 0, GL_RGBA, GL_UNSIGNED_BYTE, g_ovPx.data());
        g_ovDirty = false;
    }
    GL(Viewport)(0, 0, winW, winH);
    GL(Enable)(GL_BLEND); GL(BlendEquation)(GL_FUNC_ADD); GL(BlendFunc)(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
    GL(UseProgram)(g_overlayProg);
    GL(Uniform4f)(u_overlayRect, 0, 0, 1, 1);
    if (vao) GL(BindVertexArray)(vao);
    GL(DrawArrays)(GL_TRIANGLE_STRIP, 0, 4);
    GL(Disable)(GL_BLEND);
}

static std::mutex g_presMx;
static std::condition_variable g_presCv;
static GLsync g_presFence = nullptr;
static bool g_presNew = false, g_presThreaded = false;

static void present_draw(GLuint vao, int winW, int winH, float aspect) {
    GL(BindFramebuffer)(GL_FRAMEBUFFER, 0);
    GL(Disable)(GL_SCISSOR_TEST); GL(Disable)(GL_BLEND); GL(Disable)(GL_DEPTH_TEST); GL(Disable)(GL_CULL_FACE);
    GL(ColorMask)(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    GL(Viewport)(0, 0, winW, winH);
    GL(ClearColor)(0, 0, 0, 1);
    GL(Clear)(GL_COLOR_BUFFER_BIT);
    if (!g_haveFrame || !g_xfb.tex) return;
    int vw = winW, vh = (int)std::lround(winW / aspect);
    if (vh > winH) { vh = winH; vw = (int)std::lround(winH * aspect); }
    GL(Viewport)((winW - vw) / 2, (winH - vh) / 2, vw, vh);
    GL(ActiveTexture)(GL_TEXTURE0);
    GL(BindTexture)(GL_TEXTURE_2D, g_xfb.tex);
    GL(UseProgram)(g_presentProg);
    GL(Uniform4f)(u_presentRect, 0, 0, 1, 1);
    GL(BindVertexArray)(vao);
    GL(DrawArrays)(GL_TRIANGLE_STRIP, 0, 4);
}

void gpu_present_thread_start(void (*bind)(), void (*swap)(), void (*size)(int*, int*, float*)) {
    g_presThreaded = true;
    std::thread([bind, swap, size] {
        bind();
        GLuint vao; GL(GenVertexArrays)(1, &vao);   // VAOs are not shared between contexts
        for (;;) {
            GLsync f;
            {
                std::unique_lock<std::mutex> lk(g_presMx);
                g_presCv.wait(lk, [] { return g_presNew; });
                g_presNew = false; f = g_presFence; g_presFence = nullptr;
            }
            if (f) { GL(ClientWaitSync)(f, GL_SYNC_FLUSH_COMMANDS_BIT, 100000000ull); GL(DeleteSync)(f); }
            int w = 1, h = 1; float a = 4.0f / 3.0f; size(&w, &h, &a);
            present_draw(vao, w, h, a);
            draw_overlay(vao, w, h);
            apply_vsync();
            swap();
        }
    }).detach();
}

void gpu_frame_done() {
    if (g_presThreaded) {
        GLsync f = GL(FenceSync)(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
        GL(Flush)();
        std::lock_guard<std::mutex> lk(g_presMx);
        if (g_presFence) GL(DeleteSync)(g_presFence);   // the shower skipped that one
        g_presFence = f; g_presNew = true;
        g_presCv.notify_one();
    }
    g_frame++;
    g_stateDirty = true;   // textures are checked again each frame
    if (g_presentHook) g_presentHook();
    extern uint64_t g_nsVerts, g_nsPack, g_nsSubmit, g_vertsDone;
    if (kGpuStats && g_frame % 300 == 0) {   // real speed: TV pictures per second over the last 300
        static uint64_t lastNs = 0;
        uint64_t t = SDL_GetTicksNS();
        if (lastNs) std::fprintf(stderr, "[gpu] speed: %.1f pictures per second\n", 300.0 * 1e9 / (double)(t - lastNs));
        lastNs = t;
    }
    if (std::getenv("G2_GPU_STATS") && g_frame % 300 == 0)
        std::fprintf(stderr, "[gpu] per frame: %.0f vertices, maths %.2f ms, packing %.2f ms, handing over %.2f ms\n",
                     g_vertsDone / 300.0, g_nsVerts / 300e6, g_nsPack / 300e6, g_nsSubmit / 300e6), g_nsVerts = g_nsPack = g_nsSubmit = g_vertsDone = 0;
    if (std::getenv("G2_GPU_STATS") && g_frame % 300 == 0)
        std::fprintf(stderr, "[gpu] per frame: %.0f draws in %.0f batches, %zu textures cached, state %.2f ms\n",
                     g_statDraws / 300.0, g_statBatches / 300.0, g_texCache.size(), g_nsGather / 300.0 / 1e6), g_statDraws = g_statBatches = g_nsGather = 0;
    if (g_texCache.size() > 6000) {   // forget textures that have not been used for a while
        for (auto it = g_texCache.begin(); it != g_texCache.end();) {
            if (g_frame - it->second.checkedFrame > 600) { GL(DeleteTextures)(1, &it->second.tex); it = g_texCache.erase(it); }
            else ++it;
        }
    }
}

void gpu_present(int winW, int winH, float aspect) {
    break_batch();
    GL(BindFramebuffer)(GL_FRAMEBUFFER, 0);
    GL(Disable)(GL_SCISSOR_TEST);
    GL(Viewport)(0, 0, winW, winH);
    GL(ClearColor)(0, 0, 0, 1);
    GL(Clear)(GL_COLOR_BUFFER_BIT);
    if (g_haveFrame && g_xfb.tex) {
        int vw = winW, vh = (int)std::lround(winW / aspect);
        if (vh > winH) { vh = winH; vw = (int)std::lround(winH * aspect); }
        GL(Viewport)((winW - vw) / 2, (winH - vh) / 2, vw, vh);
        GL(ActiveTexture)(GL_TEXTURE0);
        GL(BindTexture)(GL_TEXTURE_2D, g_xfb.tex);
        quad_pass(g_presentProg, u_presentRect, 0, 0, 1, 1);
    }
    draw_overlay(0, winW, winH);
    apply_vsync();
    g_stateDirty = true;
}
// Show the last picture again (with the current overlay): the game is paused under the menu.
void gpu_request_present() {
    if (g_presThreaded) {
        std::lock_guard<std::mutex> lk(g_presMx);
        g_presNew = true; g_presCv.notify_one();
    } else if (g_presentHook) {
        void gx_after_commands(std::function<void()> fn);
        gx_after_commands([] { g_presentHook(); });
    }
}
std::string gpu_describe() { return g_active ? g_desc : std::string("CPU renderer"); }
