// hle.cpp - hand-written replacements for game functions listed in
// config/SB4E01/hle.txt ("HLE" = high-level emulation).
//
// Calling convention: arguments arrive in c->r[3], c->r[4], ... (and c->f[1]..
// for floats); results go back in c->r[3] (or c->f[1]).
#include "ppc.h"
#include <cstdio>
#include <string>

#define HLE(name) void HLE_##name(Ctx* c)

// The real function uploads a tiny program to the audio DSP and waits for it to
// report back. Our audio will be mixed on the PC, so there is nothing to boot.
HLE(__OSInitAudioSystem) { (void)c; }

// __write_console(handle, buffer, &count, ref): where printf/OSReport text ends up.
HLE(__write_console) {
    uint32_t buf = c->r[4], countPtr = c->r[5];
    uint32_t n = ld32(countPtr);
    std::string s; s.reserve(n);
    for (uint32_t i = 0; i < n; i++) s += (char)ld8(buf + i);
    std::fputs(s.c_str(), stderr);
    c->r[3] = 0;
}

// ---------------------------------------------------------------- Wii Remote (temporary)
// Until milestone 6 maps the Ally X controls in, the game sees "no Wii Remote
// connected" and the Bluetooth driver is never started.
HLE(WPADInit)      { (void)c; }
HLE(WPADGetStatus) { c->r[3] = 3; }                  // WPAD_STATE_SETUP: library ready
HLE(WPADProbe) {                                     // WPADProbe(chan, &type)
    if (c->r[4]) st32(c->r[4], 0xFD);                 // WPAD_DEV_NOT_FOUND
    c->r[3] = (uint32_t)-1;                           // WPAD_ERR_NO_CONTROLLER
}
HLE(KPADReadEx) {                                    // KPADReadEx(chan, samples, count, &err)
    if (c->r[6]) st32(c->r[6], (uint32_t)-1);
    c->r[3] = 0;                                      // no new samples
}

// ---------------------------------------------------------------- audio DSP (temporary)
// Pretend the game's DSP program booted. No sound is produced yet.
HLE(boot__6JASDspFPFPv_v) { (void)c; }
HLE(fn_80592D00) { c->r[3] = 0; }   // "command sent"

// The game's audio thread drives the DSP every audio frame. Until sound is
// mixed on the PC, the thread suspends itself and never wakes, like a muted game.
#include "game_symbols.h"
HLE(run__14JASAudioThreadFv) {
    std::fprintf(stderr, "[audio] audio thread parked (no sound yet)\n");
    for (;;) {
        c->r[3] = ld32(0x800000E4);              // OSGetCurrentThread()
        c->lr = 0;
        call_indirect(c, SYM_OSSuspendThread);
    }
}

