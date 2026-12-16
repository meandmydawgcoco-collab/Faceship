// boot.cpp - fills in the "low memory" values that the Wii's system menu and
// the disc's apploader normally leave behind before a game starts.
//
// Games read these to learn the clock speeds, how much memory there is, where
// free memory starts, and which game disc is inserted.
#include <cstdlib>
#include "ppc.h"
#include "boot.h"
#include <cstdio>

static void w32(uint32_t a, uint32_t v) { st32(a, v); }

void setup_low_memory(const uint8_t* discHeader32) {
    // 0x80000000: first 32 bytes of the disc header (game ID "SB4E01", disc, version...)
    if (discHeader32) std::memcpy(M(0x80000000), discHeader32, 0x20);

    w32(0x80000020, 0x0D15EA5E);   // "booted normally" magic
    w32(0x80000024, 0x00000001);   // boot version
    w32(0x80000028, 0x01800000);   // MEM1 size: 24 MB
    w32(0x8000002C, 0x00000023);   // console type: retail Wii
    w32(0x80000030, 0x00000000);   // arena low (game works it out)
    w32(0x80000034, 0x817FEC60);   // arena high (top of free MEM1)
    w32(0x800000CC, 0x00000000);   // video mode: NTSC
    w32(0x800000EC, 0x81800000);   // top of MEM1
    w32(0x800000F0, 0x01800000);   // simulated MEM1 size
    w32(0x800000F8, 243000000);    // bus clock: 243 MHz
    w32(0x800000FC, 729000000);    // CPU clock: 729 MHz

    // Wii-specific block at 0x80003100
    w32(0x80003100, 0x01800000);   // physical MEM1 size
    w32(0x80003104, 0x01800000);   // simulated MEM1 size
    w32(0x8000310C, 0x00000000);
    w32(0x80003110, 0x00000000);
    w32(0x80003118, 0x04000000);   // physical MEM2 size: 64 MB
    w32(0x8000311C, 0x04000000);   // simulated MEM2 size
    // A real Wii gives the game about 52 MB of MEM2. Our PC version gives it
    // 16 MB more by default: with exactly the real amount one of the game's
    // memory pools runs out when the world map loads (see ROADMAP). The game
    // sizes its pools from these numbers, so extra room is harmless.
    // G2_MEM2_EXTRA_MB=0 restores the real amount.
    uint32_t extra = 16;
    if (const char* e = std::getenv("G2_MEM2_EXTRA_MB")) extra = (uint32_t)std::atoi(e);
    if (extra > 64) extra = 64;
    uint32_t top = 0x93400000u + extra * 0x100000u;
    w32(0x80003120, top);            // end of MEM2 usable by the PPC
    w32(0x80003124, 0x90000800);     // start of free MEM2
    w32(0x80003128, top - 0x20000);  // end of free MEM2
    w32(0x80003130, top - 0x20000);  // IOS IPC buffer start
    w32(0x80003134, top);            // IOS IPC buffer end
    w32(0x80003138, 0x00000011);   // Hollywood chip revision
    w32(0x80003140, 0x00380000 | 0x1F); // IOS version the game asked for (IOS56-style value)
    w32(0x80003144, 0x00062507);   // IOS build date
    w32(0x80003158, 0x0000FF16);   // GDDR vendor code
    w32(0x80003180, 0x53423445);   // "SB4E": game ID again, read by OS checks
    w32(0x80003188, 0x00380000 | 0x1F); // requested IOS (copy)
}
