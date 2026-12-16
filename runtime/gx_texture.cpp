// gx_texture.cpp - turns Wii textures in game memory into plain RGBA pixels.
//
// Wii textures are stored in small tiles (blocks of 4x4 or 8x8 or 8x4 pixels)
// in one of 11 formats. Palette ("TLUT") textures look their colours up in a
// table the game has loaded into the GPU's texture memory (TMEM).
#include "ppc.h"
#include "gx_texture.h"
#include <unordered_map>
#include <vector>
#include <cstring>

namespace {
uint8_t tmem[1 << 20];          // GPU texture memory; palettes live in the upper half

struct CacheKey {
    uint32_t addr, fmt, w, h, tlutAddr, tlutFmt;
    bool operator==(const CacheKey& o) const { return std::memcmp(this, &o, sizeof *this) == 0; }
};
struct KeyHash { size_t operator()(const CacheKey& k) const {
    return (size_t)k.addr * 31 + k.fmt * 7 + k.w * 131 + k.h * 1009 + k.tlutAddr * 17 + k.tlutFmt; } };
std::unordered_map<CacheKey, DecodedTexture, KeyHash> g_cache;

inline uint32_t rgba(uint32_t r, uint32_t g, uint32_t b, uint32_t a) { return r << 24 | g << 16 | b << 8 | a; }
inline uint32_t from565(uint16_t v) {
    uint32_t r = (v >> 11) & 31, g = (v >> 5) & 63, b = v & 31;
    return rgba(r << 3 | r >> 2, g << 2 | g >> 4, b << 3 | b >> 2, 255);
}
inline uint32_t from5a3(uint16_t v) {
    if (v & 0x8000) {   // opaque RGB555
        uint32_t r = (v >> 10) & 31, g = (v >> 5) & 31, b = v & 31;
        return rgba(r << 3 | r >> 2, g << 3 | g >> 2, b << 3 | b >> 2, 255);
    }
    uint32_t a = (v >> 12) & 7, r = (v >> 8) & 15, g = (v >> 4) & 15, b = v & 15;  // RGB4 + 3-bit alpha
    return rgba(r * 17, g * 17, b * 17, a << 5 | a << 2 | a >> 1);
}
inline uint32_t fromIA8(uint16_t v) { uint32_t i = v & 255, a = v >> 8; return rgba(i, i, i, a); }

uint32_t palette(uint32_t tlutAddr, uint32_t tlutFmt, uint32_t index) {
    uint32_t o = (tlutAddr + index * 2) & ((1 << 20) - 2);
    uint16_t v = (uint16_t)(tmem[o] << 8 | tmem[o + 1]);
    return tlutFmt == 0 ? fromIA8(v) : tlutFmt == 1 ? from565(v) : from5a3(v);
}

// Block size of each format, in pixels.
void block_size(uint32_t fmt, int& bw, int& bh) {
    switch (fmt) {
        case 0: case 8: case 14: bw = 8; bh = 8; break;   // I4, C4, CMPR
        case 1: case 2: case 9:  bw = 8; bh = 4; break;   // I8, IA4, C8
        default:                 bw = 4; bh = 4; break;   // IA8, RGB565, RGB5A3, RGBA8, C14X2
    }
}

void decode_dxt1_block(uint32_t a, uint32_t* out, int stride) {
    uint16_t c0 = ld16(a), c1 = ld16(a + 2);
    uint32_t pal[4] = { from565(c0), from565(c1), 0, 0 };
    auto mix = [&](int n0, int n1, int d) {
        uint32_t r = 0;
        for (int sh = 8; sh < 32; sh += 8) r |= ((((pal[0] >> sh) & 255) * n0 + ((pal[1] >> sh) & 255) * n1) / d) << sh;
        return r | 255;
    };
    if (c0 > c1) { pal[2] = mix(2, 1, 3); pal[3] = mix(1, 2, 3); }
    else { pal[2] = mix(1, 1, 2); pal[3] = 0; }   // transparent black
    for (int y = 0; y < 4; y++) {
        uint8_t bits = ld8(a + 4 + y);
        for (int x = 0; x < 4; x++) out[y * stride + x] = pal[(bits >> (6 - 2 * x)) & 3];
    }
}
}  // namespace

void tex_load_tlut(uint32_t srcAddr, uint32_t tmemAddr, uint32_t bytes) {
    for (uint32_t i = 0; i < bytes; i++) tmem[(tmemAddr + i) & ((1 << 20) - 1)] = ld8(srcAddr + i);
    g_cache.clear();   // a new palette can change how cached textures look
}

void tex_invalidate_all() { g_cache.clear(); }
const uint8_t* tex_tmem_ptr(uint32_t tmemAddr) { return tmem + (tmemAddr & ((1 << 20) - 1) & ~1u); }

const DecodedTexture& tex_decode(uint32_t addr, uint32_t fmt, uint32_t w, uint32_t h, uint32_t tlutAddr, uint32_t tlutFmt) {
    CacheKey key{addr, fmt, w, h, tlutAddr, tlutFmt};
    auto it = g_cache.find(key);
    if (it != g_cache.end()) return it->second;
    DecodedTexture& t = g_cache[key];
    t.width = w; t.height = h;
    t.pixels.assign((size_t)w * h, 0);
    int bw, bh; block_size(fmt, bw, bh);
    uint32_t blocksX = (w + bw - 1) / bw, blocksY = (h + bh - 1) / bh;
    uint32_t a = addr;
    std::vector<uint32_t> blk(64);
    for (uint32_t by = 0; by < blocksY; by++)
        for (uint32_t bx = 0; bx < blocksX; bx++) {
            // decode one block into blk (bw x bh)
            switch (fmt) {
                case 0:  for (int i = 0; i < 32; i++) { uint8_t v = ld8(a + i); uint32_t hi = (v >> 4) * 17, lo = (v & 15) * 17;
                         blk[2 * i] = rgba(hi, hi, hi, hi); blk[2 * i + 1] = rgba(lo, lo, lo, lo); } a += 32; break;
                case 1:  for (int i = 0; i < 32; i++) { uint32_t v = ld8(a + i); blk[i] = rgba(v, v, v, v); } a += 32; break;
                case 2:  for (int i = 0; i < 32; i++) { uint8_t v = ld8(a + i); uint32_t al = (v >> 4) * 17, in = (v & 15) * 17;
                         blk[i] = rgba(in, in, in, al); } a += 32; break;
                case 3:  for (int i = 0; i < 16; i++) blk[i] = fromIA8(ld16(a + 2 * i)); a += 32; break;
                case 4:  for (int i = 0; i < 16; i++) blk[i] = from565(ld16(a + 2 * i)); a += 32; break;
                case 5:  for (int i = 0; i < 16; i++) blk[i] = from5a3(ld16(a + 2 * i)); a += 32; break;
                case 6:  for (int i = 0; i < 16; i++) {   // RGBA8: 32 bytes of AR pairs, then 32 bytes of GB pairs
                             uint32_t al = ld8(a + 2 * i), r = ld8(a + 2 * i + 1), g = ld8(a + 32 + 2 * i), b = ld8(a + 33 + 2 * i);
                             blk[i] = rgba(r, g, b, al); }
                         a += 64; break;
                case 8:  for (int i = 0; i < 32; i++) { uint8_t v = ld8(a + i);
                         blk[2 * i] = palette(tlutAddr, tlutFmt, v >> 4); blk[2 * i + 1] = palette(tlutAddr, tlutFmt, v & 15); } a += 32; break;
                case 9:  for (int i = 0; i < 32; i++) blk[i] = palette(tlutAddr, tlutFmt, ld8(a + i)); a += 32; break;
                case 10: for (int i = 0; i < 16; i++) blk[i] = palette(tlutAddr, tlutFmt, ld16(a + 2 * i) & 0x3FFF); a += 32; break;
                case 14: for (int s = 0; s < 4; s++) decode_dxt1_block(a + 8 * s, &blk[(s >> 1) * 4 * 8 + (s & 1) * 4], 8); a += 32; break;
                default: for (auto& p : blk) p = rgba(255, 0, 255, 255); a += 32; break;   // unknown: magenta
            }
            for (int y = 0; y < bh; y++)
                for (int x = 0; x < bw; x++) {
                    uint32_t px = bx * bw + x, py = by * bh + y;
                    if (px < w && py < h) t.pixels[py * w + px] = blk[y * bw + x];
                }
        }
    return t;
}
