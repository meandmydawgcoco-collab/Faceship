// audio.cpp - the Wii's sound chip (DSP), the PC way.
//
// Galaxy 2's sound library (JAudio2) runs on the main CPU and hands the DSP a
// list of "voices": blocks of 0x180 bytes in main memory that say which sound
// sample to play, how fast (pitch), how loud on each speaker, and whether it
// loops. The DSP program (a member of Nintendo's "Zelda" DSP family) reads
// those blocks, decodes and resamples the samples, mixes them and writes the
// finished stereo sound back to memory, 80 samples ("one sub-frame") at a time.
// The audio interface (AI) then streams that memory to the speakers and
// interrupts the CPU whenever it needs the next block.
//
// Here the DSP program is replaced by C++ (behaviour follows the description
// of this DSP program in the Dolphin emulator's DSP HLE) and the AI by a timer
// that plays each block on the PC's sound device through SDL.
//
//   G2_MUTE=1             no sound device (the game still runs its sound code)
//   G2_AUDIO_DUMP=x.wav   also write everything played to a WAV file
#include "ppc.h"
#include "events.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cmath>
#include <chrono>
#include <vector>
#include <algorithm>

#define HLE(name) void HLE_##name(Ctx* c)

void audio_out_push(const int16_t* stereoLR, int frames, int rate);   // audio_out.cpp

// ---------------------------------------------------------------- game addresses
static const uint32_t R13              = 0x807D7320;   // small-data base
static const uint32_t DSP_READY        = R13 - 0xDE8;  // byte: DSP accepts commands
static const uint32_t SUBFRAME_COUNT   = R13 - 0xE18;  // JASAudioThread::snIntCount
static const uint32_t AI_DMA_CALLBACK  = R13 - 0x928;  // set by AIRegisterDMACallback
static const uint32_t DAC_RATE         = 0x807D08D0;   // JASDriver::sDacRate (float)
static const uint32_t THREAD_INSTANCE  = 0x807D0E14;   // the JASAudioThread object
static const uint32_t FN_OSSendMessage    = 0x805BA220;
static const uint32_t FN_OSReceiveMessage = 0x805BA2F0;

static void gcall(Ctx* c, uint32_t fn, uint32_t a = 0, uint32_t b = 0, uint32_t d = 0) {
    c->r[3] = a; c->r[4] = b; c->r[5] = d; c->lr = 0;
    call_indirect(c, fn);
}

static inline int16_t clamp16(int64_t v) { return (int16_t)(v < -32768 ? -32768 : v > 32767 ? 32767 : v); }

// ---------------------------------------------------------------- DSP state
static uint32_t g_vpbBase = 0, g_tableAddr = 0, g_afcCoefAddr = 0, g_reverbBase = 0, g_aramBase = 0;
static uint32_t g_numVoices = 0;
static int16_t  g_resampleCoefs[0x100];
static int16_t  g_afcCoefs[32];
static int16_t  g_sine[0x80];
static bool     g_haveTables = false;

// The render command: `frames` sub-frames of 80 samples, written to two
// buffers (left, right), each sub-frame rendered once the CPU has finished
// updating the voices for it (its last "sync" mail).
static int      g_framesLeft = 0, g_frameIndex = 0;
static uint32_t g_outL = 0, g_outR = 0, g_outVolume = 0x1000;
static std::chrono::steady_clock::time_point g_renderRequested;

static void load_tables() {
    for (int i = 0; i < 0x100; i++) g_resampleCoefs[i] = (int16_t)ld16(g_tableAddr + 2 * i);
    for (int i = 0; i < 0x80; i++) g_sine[i] = (int16_t)ld16(g_tableAddr + 0x400 + 2 * i);
    for (int i = 0; i < 32; i++) g_afcCoefs[i] = (int16_t)ld16(g_afcCoefAddr + 2 * i);
    g_haveTables = true;
}

// ---------------------------------------------------------------- one voice
// The voice block as 0xC0 big-endian 16-bit words (see Dolphin's ZeldaAudioRenderer::VPB).
struct Vpb {
    uint16_t w[0xC0];
    uint32_t get32(int i) const { return (uint32_t)w[i] << 16 | w[i + 1]; }
    void set32(int i, uint32_t v) { w[i] = (uint16_t)(v >> 16); w[i + 1] = (uint16_t)v; }
};
enum {
    W_ENABLED = 0x00, W_DONE = 0x01, W_RATIO = 0x02, W_RESET = 0x04, W_END_REACHED = 0x05,
    W_USE_CONST = 0x06, W_CH = 0x08, W_DOLBY_POS = 0x28, W_DOLBY_REVERB = 0x29,
    W_DOLBY_CUR = 0x2A, W_DOLBY_TGT = 0x2B, W_USE_DOLBY = 0x2C, W_POS_FRAC = 0x30,
    W_AFC_LEFT = 0x32, W_CONST = 0x33, W_CUR_POS = 0x34, W_SAMPLES_BEFORE_LOOP = 0x36,
    W_ARAM_ADDR = 0x38, W_REMAINING = 0x3A, W_RESAMPLE_BUF = 0x3C, W_BQ_STATE = 0x54,
    W_AFC_CACHE = 0x58, W_AFC_YN2 = 0x66, W_AFC_YN1 = 0x67, W_LP_YN1 = 0x68, W_LP_XN1 = 0x69,
    W_TYPE = 0x80, W_LOOPING = 0x81, W_LOOP_YN1 = 0x82, W_LOOP_YN2 = 0x83, W_BITS = 0x84,
    W_END_REQUESTED = 0x85, W_LOOP_ADDR = 0x88, W_LOOP_START = 0x8A, W_BASE = 0x8C,
    W_BQ_COEF = 0xA4, W_LP_COEF = 0xA8,
};

static const int N = 0x50;   // samples per sub-frame

// Mixing buffers (Dolphin's names for the buffer ids the voices use).
static int32_t g_fl[N], g_fr[N], g_bl[N], g_br[N];
static int32_t g_flRev[N], g_frRev[N], g_blRev[N], g_brRev[N], g_u0Rev[N], g_u1Rev[N];
static int32_t g_scratch[N];
static int32_t* buffer_for(uint16_t id) {
    switch (id) {
        case 0x0D00: return g_fl;    case 0x0D60: return g_fr;
        case 0x0F40: return g_bl;    case 0x0CA0: return g_br;
        case 0x0E80: return g_flRev; case 0x0EE0: return g_frRev;
        case 0x0C00: return g_blRev; case 0x0C50: return g_brRev;
        case 0x0DC0: return g_u0Rev; case 0x0E20: return g_u1Rev;
        case 0x09A0: case 0x0FA0: case 0x0B00: return g_scratch;
    }
    return nullptr;
}

static inline uint32_t aram(uint32_t a) { return g_aramBase + a; }

// PCM8 / PCM16 sample data ("ARAM" is ordinary memory on the Wii).
static void download_pcm(Vpb& v, int16_t* dst, int requested, int bytes) {
    if (v.w[W_DONE]) { std::fill(dst, dst + requested, 0); return; }
    if (v.w[W_RESET]) {
        v.set32(W_REMAINING, v.get32(W_LOOP_START) - v.get32(W_CUR_POS));
        v.set32(W_ARAM_ADDR, v.get32(W_BASE) + v.get32(W_CUR_POS) * bytes);
    }
    // (end_reached is kept from the previous frame so an end on a frame boundary is seen now)
    while (requested > 0) {
        if (v.w[W_END_REACHED]) {
            v.w[W_END_REACHED] = 0;
            if (!v.w[W_LOOPING]) { std::fill(dst, dst + requested, 0); v.w[W_DONE] = 1; break; }
            v.set32(W_CUR_POS, v.get32(W_LOOP_ADDR));
            v.set32(W_REMAINING, v.get32(W_LOOP_START) - v.get32(W_CUR_POS));
            v.set32(W_ARAM_ADDR, v.get32(W_BASE) + v.get32(W_CUR_POS) * bytes);
        }
        uint32_t rem = v.get32(W_REMAINING);
        int n = (int)std::min<uint32_t>(rem, (uint32_t)requested);
        uint32_t a = aram(v.get32(W_ARAM_ADDR));
        if (bytes == 2) for (int i = 0; i < n; i++) dst[i] = (int16_t)ld16(a + 2 * i);
        else            for (int i = 0; i < n; i++) dst[i] = (int16_t)((int8_t)ld8(a + i) << 8);
        v.set32(W_REMAINING, rem - n);
        v.set32(W_ARAM_ADDR, v.get32(W_ARAM_ADDR) + n * bytes);
        dst += n; requested -= n;
        if (rem - n == 0) v.w[W_END_REACHED] = 1;
        if (n == 0 && !v.w[W_END_REACHED]) { std::fill(dst, dst + requested, 0); break; }
    }
}

// AFC: Nintendo's 4-bit (9-byte blocks) or 2-bit (5-byte blocks) ADPCM.
static void afc_decode_block(Vpb& v, uint32_t addr, int type, int16_t* out) {
    uint8_t h = ld8(addr);
    int32_t scale = 1 << (h >> 4);
    int idx = h & 0xF;
    int16_t c0 = g_afcCoefs[2 * idx], c1 = g_afcCoefs[2 * idx + 1];
    int32_t yn1 = (int16_t)v.w[W_AFC_YN1], yn2 = (int16_t)v.w[W_AFC_YN2];
    for (int i = 0; i < 16; i++) {
        int32_t x;
        if (type == 9) {
            uint8_t b = ld8(addr + 1 + i / 2);
            int n = (i & 1) ? (b & 0xF) : (b >> 4);
            x = (int16_t)(n << 12) >> 1;
        } else {
            uint8_t b = ld8(addr + 1 + i / 4);
            int n = (b >> (6 - 2 * (i & 3))) & 3;
            x = (int16_t)(n << 14) >> 1;
        }
        int64_t s = (int64_t)scale * x + (int64_t)yn1 * c0 + (int64_t)yn2 * c1;
        int16_t y = clamp16(s >> 11);
        out[i] = y; yn2 = yn1; yn1 = y;
    }
    v.w[W_AFC_YN1] = (uint16_t)yn1; v.w[W_AFC_YN2] = (uint16_t)yn2;
}

static void download_afc(Vpb& v, int16_t* dst, int requested, int type) {
    if (v.w[W_RESET]) {
        v.w[W_AFC_YN1] = v.w[W_AFC_YN2] = 0;
        v.w[W_AFC_LEFT] = 0;
        v.set32(W_REMAINING, v.get32(W_LOOP_START));
        v.set32(W_ARAM_ADDR, v.get32(W_BASE));
    }
    if (v.w[W_DONE]) { std::fill(dst, dst + requested, 0); return; }
    if (v.w[W_AFC_LEFT] > 16) v.w[W_AFC_LEFT] = 16;
    int16_t block[16];
    int guard = 0;
    for (;;) {
        if (++guard > 4096) { std::fill(dst, dst + requested, 0); return; }
        int left = v.w[W_AFC_LEFT];
        int k = std::min(left, requested);
        for (int i = 0; i < k; i++) dst[i] = (int16_t)v.w[W_AFC_CACHE + 16 - left + i];
        v.w[W_AFC_LEFT] = (uint16_t)(left - k);
        dst += k; requested -= k;
        if (requested == 0) return;
        uint32_t rem = v.get32(W_REMAINING);
        auto decode_blocks = [&](int blocks, int16_t* out, int keep) {
            // decode `blocks` blocks; the first `keep` samples go to out, the last block is cached
            int written = 0;
            for (int b = 0; b < blocks; b++) {
                afc_decode_block(v, aram(v.get32(W_ARAM_ADDR)), type, block);
                v.set32(W_ARAM_ADDR, v.get32(W_ARAM_ADDR) + type);
                for (int i = 0; i < 16; i++, written++) if (written < keep) out[written] = block[i];
            }
            for (int i = 0; i < 16; i++) v.w[W_AFC_CACHE + i] = (uint16_t)block[i];
        };
        if ((uint32_t)requested <= rem) {
            int blocks = (requested + 15) >> 4, dec = blocks * 16;
            int decodedLeft;
            if ((uint32_t)dec < rem) { decodedLeft = dec - requested; v.set32(W_REMAINING, rem - dec); }
            else { decodedLeft = (int)rem - requested; v.set32(W_REMAINING, 0); }
            decode_blocks(blocks, dst, requested);
            v.w[W_AFC_LEFT] = (uint16_t)decodedLeft;
            // the cache holds the last block; the unplayed samples are its last `decodedLeft`
            return;
        }
        if (rem) {
            decode_blocks((int)((rem + 15) >> 4), dst, (int)rem);
            requested -= (int)rem; dst += rem;
            v.set32(W_REMAINING, 0);
        }
        if (!v.w[W_LOOPING]) { v.w[W_DONE] = 1; std::fill(dst, dst + requested, 0); return; }
        uint32_t loopAddr = v.get32(W_LOOP_ADDR);
        v.set32(W_ARAM_ADDR, v.get32(W_BASE) + (loopAddr >> 4) * type);
        v.w[W_AFC_YN2] = v.w[W_LOOP_YN2]; v.w[W_AFC_YN1] = v.w[W_LOOP_YN1];
        afc_decode_block(v, aram(v.get32(W_ARAM_ADDR)), type, block);
        v.set32(W_ARAM_ADDR, v.get32(W_ARAM_ADDR) + type);
        for (int i = 0; i < 16; i++) v.w[W_AFC_CACHE + i] = (uint16_t)block[i];
        int dl = 16 - (int)(loopAddr & 0xF);
        v.w[W_AFC_LEFT] = (uint16_t)dl;
        v.set32(W_REMAINING, v.get32(W_LOOP_START) - dl - loopAddr);
    }
}

static void download_mram(Vpb& v, int16_t* dst, int requested) {
    uint32_t base = v.get32(W_BASE), pos = v.get32(W_CUR_POS), rem = v.get32(W_REMAINING);
    if ((uint32_t)requested > rem) {
        int16_t last = 0;
        for (uint32_t i = 0; i < rem; i++) dst[i] = last = (int16_t)ld16(base + 2 * (pos + i));
        std::fill(dst + rem, dst + requested, last);
        v.set32(W_CUR_POS, pos + rem); v.set32(W_REMAINING, 0); v.w[W_DONE] = 1;
        return;
    }
    v.set32(W_REMAINING, rem - requested);
    uint16_t before = (uint16_t)(v.get32(W_LOOP_START) - pos);
    v.w[W_SAMPLES_BEFORE_LOOP] = before;
    if ((uint32_t)requested <= before) {
        for (int i = 0; i < requested; i++) dst[i] = (int16_t)ld16(base + 2 * (pos + i));
        v.set32(W_CUR_POS, pos + requested);
    } else {
        for (int i = 0; i < before; i++) dst[i] = (int16_t)ld16(base + 2 * (pos + i));
        uint32_t loop = v.get32(W_LOOP_ADDR), after = requested - before;
        for (uint32_t i = 0; i < after; i++) dst[before + i] = (int16_t)ld16(loop + 2 * i);
        v.set32(W_CUR_POS, after);
    }
}

// Produce the voice's 80 input samples (decoded, then resampled to the output rate).
static void load_input(Vpb& v, int16_t* out) {
    if (v.w[W_USE_CONST]) { std::fill(out, out + N, (int16_t)v.w[W_CONST]); return; }
    uint16_t type = v.w[W_TYPE];
    uint32_t ratio = v.w[W_RATIO];
    switch (type) {
    case 0: case 1: case 3: {           // square / saw generators
        uint16_t ph = v.w[W_POS_FRAC];
        for (int i = 0; i < N; i++) {
            if (type == 1) out[i] = (int16_t)ph;
            else out[i] = (int16_t)(ph < (type == 0 ? 0x8000 : 0x4000) ? 0x4000 : 0xC000);
            ph = (uint16_t)(ph + ratio / 2);
        }
        v.w[W_POS_FRAC] = ph;
        return;
    }
    case 4: case 7: case 10: case 11: case 12: {   // waveforms from the uploaded pattern table
        int pat = type == 4 ? 1 : type == 11 ? 2 : type == 12 ? 3 : 0;
        uint16_t ph = v.w[W_POS_FRAC];
        for (int i = 0; i < N; i++) {
            out[i] = (int16_t)ld16(g_tableAddr + 0x200 + 2 * (pat * 0x40 + (ph >> 10)));
            ph = (uint16_t)(ph + ratio / 2);
        }
        v.w[W_POS_FRAC] = ph;
        return;
    }
    case 5: case 8: case 9: case 16: case 33: break;
    default: std::fill(out, out + N, 0); return;
    }
    uint32_t frac = v.w[W_POS_FRAC];
    int need = (int)((frac + N * ratio) >> 12);
    static int16_t src[0x500 + 4 + 32];
    for (int i = 0; i < 4; i++) src[i] = (int16_t)v.w[W_RESAMPLE_BUF + i];
    if (need > 0x500) need = 0x500;
    switch (type) {
        case 8:  download_pcm(v, src + 4, need, 1); break;
        case 16: download_pcm(v, src + 4, need, 2); break;
        case 5: case 9: download_afc(v, src + 4, need, type); break;
        case 33: download_mram(v, src + 4, need); break;
    }
    uint32_t pos = frac;
    if ((ratio >> 12) >= 4) {
        for (int i = 0; i < N; i++) { pos += ratio; out[i] = src[std::min<uint32_t>(pos >> 12, need + 3)]; }
    } else {
        for (int i = 0; i < N; i++) {
            const int16_t* cf = &g_resampleCoefs[((pos & 0xFFF) >> 6) * 4];
            const int16_t* s = &src[pos >> 12];
            int64_t sum = 0;
            for (int k = 0; k < 4; k++) sum += 2 * (int64_t)cf[k] * s[k];
            out[i] = clamp16(sum >> 16);
            pos += ratio;
        }
    }
    uint32_t ip = std::min<uint32_t>(pos >> 12, (uint32_t)need);
    for (int i = 0; i < 4; i++) v.w[W_RESAMPLE_BUF + i] = (uint16_t)src[ip + i];
    v.w[W_CONST] = (uint16_t)out[N - 1];
    v.w[W_POS_FRAC] = (uint16_t)(pos & 0xFFF);
}

static void mix_ramp(int32_t* dst, const int16_t* src, int16_t cur, int32_t step) {
    int32_t vol = (int32_t)cur << 16;
    for (int i = 0; i < N; i++) { dst[i] += (int32_t)(((int64_t)(vol >> 16) * src[i]) >> 16); vol += step; }
}

static void add_voice(uint32_t addr) {
    Vpb v;
    for (int i = 0; i < 0xC0; i++) v.w[i] = ld16(addr + 2 * i);
    if (!v.w[W_ENABLED] || v.w[W_DONE]) return;
    int16_t in[N];
    load_input(v, in);
    if (uint16_t lc = v.w[W_LP_COEF]) {                         // one-pole low-pass
        int32_t yn1 = v.w[W_RESET] ? 0 : (int16_t)v.w[W_LP_YN1], xn1 = v.w[W_RESET] ? 0 : (int16_t)v.w[W_LP_XN1];
        for (int i = 0; i < N; i++) {
            int64_t t = (((int64_t)in[i] - xn1) * lc >> 7) + yn1;
            int16_t y = clamp16(t);
            xn1 = in[i]; yn1 = y; in[i] = y;
        }
        v.w[W_LP_YN1] = (uint16_t)yn1; v.w[W_LP_XN1] = (uint16_t)xn1;
    }
    if (v.w[W_BITS] & 0x20) {                                   // biquad (as the DSP does it)
        int16_t bn1 = v.w[W_BQ_COEF], bn2 = v.w[W_BQ_COEF + 1], an1 = v.w[W_BQ_COEF + 2], an2 = v.w[W_BQ_COEF + 3];
        if (an2 || an1 || bn2 || bn1 != 0x7FFF) {
            int32_t xn1 = (int16_t)v.w[W_BQ_STATE], xn2 = (int16_t)v.w[W_BQ_STATE + 1];
            int32_t yn1 = (int16_t)v.w[W_BQ_STATE + 2], yn2 = (int16_t)v.w[W_BQ_STATE + 3];
            for (int i = 0; i < N; i++) {
                int64_t t = (int64_t)bn1 * xn1 + (int64_t)bn2 * xn2 + (int64_t)an1 * yn1 + (int64_t)an2 * yn2;
                int16_t y = clamp16(t >> 15);
                xn2 = xn1; xn1 = in[i]; yn2 = yn1; yn1 = y; in[i] = y;
            }
            v.w[W_BQ_STATE] = (uint16_t)xn1; v.w[W_BQ_STATE + 1] = (uint16_t)xn2;
            v.w[W_BQ_STATE + 2] = (uint16_t)yn1; v.w[W_BQ_STATE + 3] = (uint16_t)yn2;
        }
    }
    if (!v.w[W_USE_DOLBY]) {
        bool allZero = true;
        for (int ch = 0; ch < 6; ch++) {
            int w = W_CH + 4 * ch;
            uint16_t id = v.w[w];
            int16_t target = (int16_t)v.w[w + 1], cur = (int16_t)v.w[w + 2];
            if (v.w[W_END_REQUESTED]) { target = (int16_t)(cur / 2); v.w[w + 1] = (uint16_t)target; }
            if (target) allZero = false;
            if (!id) continue;
            int16_t delta = (int16_t)(target - cur);
            int32_t step = ((int32_t)delta << 16) / N;
            if (cur == 0 && step == 0) continue;
            if (int32_t* dst = buffer_for(id)) mix_ramp(dst, in, cur, step);
            v.w[w + 2] = (uint16_t)(int16_t)(((int32_t)cur << 16) + step * N >> 16);
        }
        if (v.w[W_END_REQUESTED] && allZero) v.w[W_DONE] = 1;
    } else {
        int16_t cur = (int16_t)v.w[W_DOLBY_CUR], target = (int16_t)v.w[W_DOLBY_TGT];
        if (v.w[W_END_REQUESTED]) { target = (int16_t)(cur / 2); v.w[W_DOLBY_TGT] = (uint16_t)target; if (!target) v.w[W_DONE] = 1; }
        uint16_t pos = v.w[W_DOLBY_POS];
        int x = (pos >> 8) & 0x7F, y = pos & 0x7F;
        int32_t right = g_sine[x], back = g_sine[y], left = g_sine[x ^ 0x7F], front = g_sine[y ^ 0x7F];
        const int sh = 15;
        int32_t q[4] = { (left * front) >> sh, (left * back) >> sh, (right * front) >> sh, (right * back) >> sh };
        int32_t* dsts[4] = { g_fl, g_bl, g_fr, g_br };
        int32_t* rdsts[4] = { g_flRev, g_blRev, g_frRev, g_brRev };
        int16_t delta = (int16_t)(target - cur);
        int16_t rf = (int16_t)v.w[W_DOLBY_REVERB];
        for (int i = 0; i < 4; i++) {
            int32_t vq = (q[i] * cur) >> sh;
            int32_t dq = ((int32_t)(uint16_t)q[i] * delta) >> sh;
            mix_ramp(dsts[i], in, (int16_t)vq, (dq << 16) / N);
            if (rf) {
                int32_t vr = (vq * rf) >> sh, dr = (dq * rf) >> sh;
                mix_ramp(rdsts[i], in, (int16_t)vr, (dr << 16) / N);
            }
        }
        v.w[W_DOLBY_CUR] = (uint16_t)target;
    }
    if (!v.w[W_USE_CONST]) v.w[W_RESET] = 0;
    for (int i = 0; i < 0x80; i++) st16(addr + 2 * i, v.w[i]);
}

// ---------------------------------------------------------------- reverb
static uint32_t g_reverbIndex[4];
static int16_t  g_reverbOut[4][N];          // what each reverb unit stores this frame
static int16_t  g_reverbHist[4][8];
static int32_t* reverb_input(int i) { static int32_t* b[4] = { g_flRev, g_frRev, g_blRev, g_brRev }; return b[i]; }

static void apply_reverb(bool upload) {
    if (!g_reverbBase) return;
    for (int r = 0; r < 4; r++) {
        uint32_t rpb = g_reverbBase + r * 0x20;
        uint16_t enabled = ld16(rpb);
        if (!enabled) continue;
        uint16_t size = ld16(rpb + 2);
        uint32_t base = (uint32_t)ld16(rpb + 4) << 16 | ld16(rpb + 6);
        if (!size) continue;
        uint32_t blockAddr = base + (g_reverbIndex[r] % size) * 0xA0;
        if (upload) {
            int32_t* in = reverb_input(r);
            for (int i = 0; i < N; i++) st16(blockAddr + 2 * i, (uint16_t)clamp16(in[i]));
            g_reverbIndex[r] = (g_reverbIndex[r] + 1) % size;
            continue;
        }
        int16_t buf[8 + N];
        std::memcpy(buf, g_reverbHist[r], sizeof(g_reverbHist[r]));
        for (int i = 0; i < N; i++) buf[8 + i] = (int16_t)ld16(blockAddr + 2 * i);
        std::memcpy(g_reverbHist[r], buf + N, sizeof(g_reverbHist[r]));
        int16_t filtered[N];
        int16_t coef[8];
        for (int k = 0; k < 8; k++) coef[k] = (int16_t)ld16(rpb + 0x10 + 2 * k);
        for (int i = 0; i < N; i++) {
            if (enabled & 1) {
                int64_t s = 0;
                for (int k = 0; k < 8; k++) s += (int64_t)coef[k] * buf[i + 1 + k];
                filtered[i] = clamp16(s >> 15);
            } else filtered[i] = buf[8 + i];
        }
        for (int d = 0; d < 2; d++) {
            uint16_t id = ld16(rpb + 8 + 4 * d), vol = ld16(rpb + 10 + 4 * d);
            if (!id) continue;
            if (int32_t* dst = buffer_for(id))
                for (int i = 0; i < N; i++) dst[i] += (int32_t)(((int64_t)filtered[i] * (int16_t)vol) >> 15);
        }
        std::memcpy(g_reverbOut[r], filtered, sizeof(filtered));
    }
}

// ---------------------------------------------------------------- one sub-frame
static void render_frame(uint32_t outL, uint32_t outR, uint32_t volume) {
    if (!g_haveTables && g_tableAddr) load_tables();
    std::memset(g_fl, 0, sizeof(g_fl)); std::memset(g_fr, 0, sizeof(g_fr));
    for (int i = 0; i < N; i++) { g_bl[i] = (int32_t)((int64_t)g_bl[i] * 0x6784 >> 15); g_br[i] = (int32_t)((int64_t)g_br[i] * 0x6784 >> 15); }
    std::memset(g_flRev, 0, sizeof(g_flRev)); std::memset(g_frRev, 0, sizeof(g_frRev));
    std::memset(g_u0Rev, 0, sizeof(g_u0Rev)); std::memset(g_u1Rev, 0, sizeof(g_u1Rev));
    apply_reverb(false);
    for (int i = 0; i < N; i++) {
        g_flRev[i] += g_blRev[i];
        g_frRev[i] += (int32_t)((int64_t)g_blRev[i] * (int16_t)0xB820 >> 15);
    }
    for (int i = 0; i < N / 2; i++) {
        g_flRev[i] += (int32_t)((int64_t)g_brRev[N / 2 + i] * (int16_t)0xB820 >> 15);
        g_frRev[i] += g_brRev[N / 2 + i];
    }
    std::memset(g_blRev, 0, sizeof(g_blRev)); std::memset(g_brRev, 0, sizeof(g_brRev));
    std::memset(g_scratch, 0, sizeof(g_scratch));
    static int logCount = 0;
    static const bool logOn = std::getenv("G2_AUDIO_LOG") != nullptr;
    if (logOn && ++logCount % 800 == 0) {        // about every 2 seconds
        std::fprintf(stderr, "[audio] voices:");
        for (uint32_t v = 0; v < g_numVoices; v++) {
            uint32_t a = g_vpbBase + v * 0x180;
            if (!ld16(a)) continue;
            std::fprintf(stderr, " #%u{t%u r%04X done%u loop%u base%08X pos%08X rem%08X ls%08X aa%08X vol%d,%d}", v,
                ld16(a + 0x100), ld16(a + 4), ld16(a + 2), ld16(a + 0x102), ld32(a + 0x118), ld32(a + 0x68),
                ld32(a + 0x74), ld32(a + 0x114), ld32(a + 0x70), (int16_t)ld16(a + 0x14), (int16_t)ld16(a + 0x1C));
        }
        std::fprintf(stderr, "\n");
    }
    for (uint32_t v = 0; v < g_numVoices; v++) add_voice(g_vpbBase + v * 0x180);
    apply_reverb(true);
    for (int i = 0; i < N; i++) {
        st16(outL + 2 * i, (uint16_t)clamp16((int64_t)g_fl[i] * volume >> 12));
        st16(outR + 2 * i, (uint16_t)clamp16((int64_t)g_fr[i] * volume >> 12));
    }
}

// The DSP tells the sound thread "sub-frame done" (mail 0xF355FF0x); the
// thread's DSPCallback would turn that into message 1 on its queue.
static void post_subframe_done() {
    events_post([](Ctx* c) {
        uint32_t self = ld32(THREAD_INSTANCE);
        if (self) gcall(c, FN_OSSendMessage, self + 0x30, 1, 0);
    });
}

static void render_next() {
    if (g_framesLeft <= 0) return;
    render_frame(g_outL + g_frameIndex * 0xA0, g_outR + g_frameIndex * 0xA0, g_outVolume);
    g_frameIndex++; g_framesLeft--;
    g_renderRequested = std::chrono::steady_clock::now();
    post_subframe_done();
}

// ---------------------------------------------------------------- the game's DSP interface
// JASDsp::boot: on a Wii this loads the DSP program and waits for it to say
// hello. Ours is always ready.
HLE(boot__6JASDspFPFPv_v) {
    st8(DSP_READY, 1);
    if (ld8(R13 - 0x6A44)) {                   // first boot: tell the DSP where sample memory is
        gcall(c, 0x80501910);                   // the sound heap's base address
        gcall(c, 0x80592B40, c->r[3]);          // DSP command 0x0E
        st8(R13 - 0x6A44, 0);
    }
    std::fprintf(stderr, "[audio] DSP ready (PC sound mixer)\n");
}

// DSPSendCommands(words, count, callback): commands for the DSP program.
HLE(fn_80592D00) {
    uint32_t words = c->r[3], count = c->r[4], callback = c->r[5];
    uint32_t w0 = ld32(words);
    if (count <= 1) {
        // A "sync" mail: which voices of block (w0 >> 16) may play. The DSP renders the
        // next sub-frame once the last block's mail arrives.
        uint32_t lastBlock = g_numVoices ? (g_numVoices - 1) >> 4 : 3;
        if ((w0 >> 16) == lastBlock) render_next();
        c->r[3] = 0;
        return;
    }
    switch ((w0 >> 24) & 0x7F) {
    case 0x01:      // set up: voices, tables, ADPCM coefficients, reverb
        g_numVoices = w0 & 0xFFFF;
        g_vpbBase = ld32(words + 4); g_tableAddr = ld32(words + 8);
        g_afcCoefAddr = ld32(words + 12); g_reverbBase = ld32(words + 16);
        g_haveTables = false;
        std::fprintf(stderr, "[audio] DSP setup: %u voices at %08X, tables %08X, ADPCM %08X, reverb %08X\n",
                     g_numVoices, g_vpbBase, g_tableAddr, g_afcCoefAddr, g_reverbBase);
        break;
    case 0x02:      // render N sub-frames into two buffers
        g_framesLeft = (w0 >> 16) & 0xFF; g_frameIndex = 0;
        g_outVolume = w0 & 0xFFFF;
        g_outL = ld32(words + 4); g_outR = ld32(words + 8);
        g_renderRequested = std::chrono::steady_clock::now();
        break;
    case 0x0E:      // where "ARAM" (sample memory) starts
        g_aramBase = ld32(words + 4);
        std::fprintf(stderr, "[audio] sample memory at %08X\n", g_aramBase);
        break;
    default:
        std::fprintf(stderr, "[audio] DSP command %08X ignored\n", w0);
        break;
    }
    if (callback) gcall(c, callback, 0);
    c->r[3] = 0;
}

// JASAudioThread::run, written out in C++ (the same steps as the game's code).
HLE(run__14JASAudioThreadFv) {
    uint32_t self = c->r[3];
    c->gqr[2] = 0x00040004; c->gqr[3] = 0x00050005; c->gqr[4] = 0x00060006; c->gqr[5] = 0x00070007;
    c->r[1] -= 0x20;
    uint32_t msg = c->r[1] + 8;
    gcall(c, 0x80590A20, 0x805914F0);         // JASDriver::initAI(DMACallback)
    gcall(c, 0x80591F70, 0x80591540);         // JASDsp::boot(DSPCallback)
    gcall(c, 0x80592050);                     // JASDsp::initBuffer
    gcall(c, 0x805919A0);                     // JASDSPChannel::initAll
    gcall(c, 0x805B99D0);                     // OSDisableInterrupts
    uint32_t level = c->r[3];
    gcall(c, 0x80584870, 0x807288E0, 0x10C, 0x48);
    gcall(c, 0x805B9A10, level);              // OSRestoreInterrupts
    gcall(c, 0x80590B80);                     // JASDriver::startDMA
    std::fprintf(stderr, "[audio] sound thread running\n");
    for (;;) {
        gcall(c, FN_OSReceiveMessage, self + 0x30, msg, 1);
        uint32_t m = ld32(msg);
        if (m == 0) {                         // the speakers want the next block
            if (ld8(self + 0x84)) { gcall(c, 0x80590B90); gcall(c, 0x805BD950, self + 0x7C); }
            gcall(c, 0x80590BE0);             // JASDriver::updateDac
            gcall(c, 0x805927E0);             // JASDriver::updateDacCallback
        } else if (m == 1) {                  // the DSP finished a sub-frame
            uint32_t n = ld32(SUBFRAME_COUNT) - 1;
            st32(SUBFRAME_COUNT, n);
            if (n == 0) { gcall(c, 0x80584E90, 7); gcall(c, 0x80590F40); }   // finishDSPFrame
            else { gcall(c, 0x80584E60, 2, 0x80709DB8); gcall(c, 0x80590D20); gcall(c, 0x80584E90, 2); }   // updateDSP
        } else if (m == 2) {
            gcall(c, 0x80590B90);
            gcall(c, 0x805BD060, 0);
        }
    }
}

// ---------------------------------------------------------------- audio interface (speakers)
// AIInitDMA puts the next block's address and length in 0xCC005030/32/36; bit 15
// of 0xCC005036 means "playing". Each time a block starts the AI interrupts and
// the game queues the following one.
static std::chrono::steady_clock::time_point g_nextDma;
static bool g_dmaRunning = false;
static volatile bool g_dmaEventPending = false;
static std::vector<int16_t> g_pcm;

static void dma_event(Ctx* c) {
    g_dmaEventPending = false;
    uint32_t addr = ((uint32_t)ld16(0xCC005030) << 16 | ld16(0xCC005032)) & 0x1FFFFFE0u;
    uint32_t len = (ld16(0xCC005036) & 0x7FFF) * 32;
    float rateF; uint32_t rb = ld32(DAC_RATE); std::memcpy(&rateF, &rb, 4);
    int rate = (rateF > 8000 && rateF < 96000) ? (int)(rateF + 0.5f) : 32000;
    if (len && len < 0x10000) {
        int frames = (int)(len / 4);
        g_pcm.resize(frames * 2);
        for (int i = 0; i < frames; i++) {               // memory order is (right, left)
            g_pcm[2 * i]     = (int16_t)ld16(0x80000000u | (addr + 4 * i + 2));
            g_pcm[2 * i + 1] = (int16_t)ld16(0x80000000u | (addr + 4 * i));
        }
        audio_out_push(g_pcm.data(), frames, rate);
    }
    uint32_t cb = ld32(AI_DMA_CALLBACK);
    if (cb) call_guest(c, cb, 0, 0);
}

void audio_tick() {
    uint16_t ctl = ld16(0xCC005036);
    if (!(ctl & 0x8000) || !ld32(AI_DMA_CALLBACK)) { g_dmaRunning = false; return; }
    auto now = std::chrono::steady_clock::now();
    if (!g_dmaRunning) { g_dmaRunning = true; g_nextDma = now; }
    // A DSP that never got its last sync mail still finishes the frame.
    if (g_framesLeft > 0 && now - g_renderRequested > std::chrono::milliseconds(4)) render_next();
    if (now < g_nextDma || g_dmaEventPending) return;
    uint32_t len = (ctl & 0x7FFF) * 32;
    float rateF; uint32_t rb = ld32(DAC_RATE); std::memcpy(&rateF, &rb, 4);
    double rate = (rateF > 8000 && rateF < 96000) ? rateF : 32000.0;
    double secs = len ? (len / 4) / rate : 0.005;
    g_nextDma += std::chrono::nanoseconds((int64_t)(secs * 1e9));
    if (now > g_nextDma + std::chrono::milliseconds(100)) g_nextDma = now;   // fell far behind: catch up
    g_dmaEventPending = true;
    events_post(dma_event);
}
