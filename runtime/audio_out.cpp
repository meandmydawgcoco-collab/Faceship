// audio_out.cpp - plays the game's finished sound on the PC's speakers (SDL3).
#include <SDL3/SDL.h>
#include <cstdio>
#include <cstdlib>
#include <cstdint>
#include <mutex>

static SDL_AudioStream* g_stream = nullptr;
static int g_rate = 0;
static bool g_failed = false, g_muted = false;
static float g_volume = 1.0f;   // the PC menu's volume
// G2_FORCE_AUDIO=1 (or "galaxy2.exe --audio", or the menu's "Always play sound"): sound on at
// full volume whatever G2_MUTE or the menu's mute / volume say.
static bool forced() { const char* f = std::getenv("G2_FORCE_AUDIO"); return f && *f && *f != '0'; }
void audio_out_set_volume(float v) {
    if (forced()) v = 1.0f;
    g_volume = v; if (g_stream) SDL_SetAudioStreamGain(g_stream, v);
}
static uint64_t g_sentFrames = 0;
static FILE* g_wav = nullptr;
static uint32_t g_wavBytes = 0;
static std::mutex g_lock;

static void wav_header(FILE* f, int rate, uint32_t bytes) {
    auto w32 = [&](uint32_t v) { std::fwrite(&v, 4, 1, f); };
    auto w16 = [&](uint16_t v) { std::fwrite(&v, 2, 1, f); };
    std::fwrite("RIFF", 1, 4, f); w32(36 + bytes); std::fwrite("WAVEfmt ", 1, 8, f);
    w32(16); w16(1); w16(2); w32(rate); w32(rate * 4); w16(4); w16(16);
    std::fwrite("data", 1, 4, f); w32(bytes);
}

static void wav_close() {
    std::lock_guard<std::mutex> lk(g_lock);
    if (!g_wav) return;
    std::fseek(g_wav, 0, SEEK_SET);
    wav_header(g_wav, g_rate, g_wavBytes);
    std::fclose(g_wav); g_wav = nullptr;
}

static bool open_device(int rate) {
    g_rate = rate;
    if (const char* d = std::getenv("G2_AUDIO_DUMP")) {
        g_wav = std::fopen(d, "wb");
        if (g_wav) { wav_header(g_wav, rate, 0); std::atexit(wav_close); }
    }
    const char* m = std::getenv("G2_MUTE");
    g_muted = m && *m && *m != '0' && !forced();
    if (forced()) { g_volume = 1.0f; std::fprintf(stderr, "[audio] sound forced on at full volume\n"); }
    if (g_muted) { std::fprintf(stderr, "[audio] muted (G2_MUTE)\n"); return true; }
    if (!SDL_InitSubSystem(SDL_INIT_AUDIO)) { std::fprintf(stderr, "[audio] no sound device: %s\n", SDL_GetError()); return false; }
    SDL_AudioSpec spec{ SDL_AUDIO_S16, 2, rate };
    g_stream = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &spec, nullptr, nullptr);
    if (!g_stream) {   // the default device would not open: try each speaker device in turn
        std::fprintf(stderr, "[audio] default sound device failed (%s); trying the others\n", SDL_GetError());
        int n = 0; SDL_AudioDeviceID* ids = SDL_GetAudioPlaybackDevices(&n);
        for (int i = 0; ids && i < n && !g_stream; i++) g_stream = SDL_OpenAudioDeviceStream(ids[i], &spec, nullptr, nullptr);
        SDL_free(ids);
    }
    if (!g_stream) { std::fprintf(stderr, "[audio] could not open any sound device: %s\n", SDL_GetError()); return false; }
    {   const char* name = SDL_GetAudioDeviceName(SDL_GetAudioStreamDevice(g_stream));
        std::fprintf(stderr, "[audio] speakers: %s\n", name ? name : "(default)"); }
    SDL_SetAudioStreamGain(g_stream, g_volume);
    SDL_ResumeAudioStreamDevice(g_stream);
    std::fprintf(stderr, "[audio] playing at %d Hz\n", rate);
    return true;
}

void audio_out_push(const int16_t* lr, int frames, int rate) {
    if (g_failed) return;
    if (!g_rate && !open_device(rate)) { g_failed = true; return; }
    if (g_wav) {
        std::lock_guard<std::mutex> lk(g_lock);
        if (g_wav) {
            std::fwrite(lr, 4, frames, g_wav);
            uint32_t before = g_wavBytes; g_wavBytes += frames * 4;
            // about once a second, fix the sizes in the header so the file plays even if the game is closed abruptly
            if (before / (uint32_t)(rate * 4) != g_wavBytes / (uint32_t)(rate * 4)) {
                long at = std::ftell(g_wav);
                std::fseek(g_wav, 0, SEEK_SET); wav_header(g_wav, rate, g_wavBytes);
                std::fseek(g_wav, at, SEEK_SET); std::fflush(g_wav);
            }
        }
    }
    if (!g_stream) return;
    // Keep the delay short: if more than ~120 ms is waiting, drop this block.
    {   static uint64_t calls = 0, dropped = 0; calls++;
        int q = SDL_GetAudioStreamQueued(g_stream);
        if (std::getenv("G2_AUDIO_DEBUG") && calls % 200 == 0)
            std::fprintf(stderr, "[audio] block %llu: %d bytes waiting, %llu dropped, sent %llu frames\n", (unsigned long long)calls, q, (unsigned long long)dropped, (unsigned long long)g_sentFrames);
        if (q > g_rate * 4 * 120 / 1000) { dropped++; return; }
    }
    SDL_PutAudioStreamData(g_stream, lr, frames * 4);
    uint64_t before = g_sentFrames; g_sentFrames += frames;
    if (before < (uint64_t)rate * 5 && g_sentFrames >= (uint64_t)rate * 5)   // proof that sound is flowing
        std::fprintf(stderr, "[audio] 5 seconds of sound sent to the speakers (volume %.0f%%)\n", g_volume * 100);
}
