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

// Audio (the DSP and the sound thread) lives in runtime/audio.cpp.


// GXPeekZ(x, y, &z): reads depth straight out of the EFB (the Wii maps it at
// 0xC8000000, which we don't emulate). The Wii Remote pointer uses it to tell
// how far away the thing under it is; with no answer it could hit nothing.
#include "gx.h"
HLE(GXPeekZ) { st32(c->r[5], gx_peek_z(c->r[3] & 0xFFFF, c->r[4] & 0xFFFF)); }
