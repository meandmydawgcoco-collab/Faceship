// wpad.cpp - the Wii Remote, as far as the game can tell.
//
// The game reads its controllers through Nintendo's KPAD library. Instead of
// emulating Bluetooth, we answer at that level: channel 0 is a Wii Remote with
// a Nunchuk plugged in, and each frame KPADReadEx fills in one KPADStatus
// sample from the PC controls (input.cpp / window.cpp).
//
// KPADStatus in this SDK is 0xF0 (240) bytes; the game copies samples of that
// size (WPadReadDataInfo::getKPadStatus multiplies by 240). Fields used here:
//   0x00 hold, 0x04 trig (newly pressed), 0x08 release      (u32 button bits)
//   0x0C acc x/y/z, 0x18 acc_value, 0x1C acc_speed            (floats, in g)
//   0x20 pos x/y (pointer, -1..1), 0x28 vec x/y, 0x30 speed
//   0x34 horizon x/y, 0x3C hori_vec, 0x44 hori_speed
//   0x48 dist, 0x4C dist_vec, 0x50 dist_speed, 0x54 acc_vertical x/y
//   0x5C dev_type (1 = Nunchuk), 0x5D wpad_err (0 = ok), 0x5E dpd_valid_fg,
//   0x5F data_format
//   0x60 Nunchuk: stick x/y, 0x68 acc x/y/z, 0x74 acc_value, 0x78 acc_speed
// (the game's own code reads 0x5C/0x5D in MR::isDeviceFreeStyle and
//  WPadButton::update, which is how these offsets were checked)
#include "ppc.h"
#include "input.h"
#include "game_symbols.h"
#include "menu.h"
#include <cmath>
#include <cstdio>
#include <cstring>

#define HLE(name) void HLE_##name(Ctx* c)

namespace {
bool g_announced = false;      // the game has been told the remote is connected
uint32_t g_prevHold = 0;
float g_prevAcc[3] = {0, -1, 0};
float g_prevPos[2] = {0, 0};
int g_shakeFrames = 0;
bool g_prevShake = false;
uint32_t g_hold = 0, g_trig = 0, g_release = 0;
float g_acc[3] = {0, -1, 0};

void stf(uint32_t a, float v) { st32(a, f2u(v)); }
float ldf(uint32_t a) { uint32_t u = ld32(a); float f; std::memcpy(&f, &u, 4); return f; }

// Call a game function from here without disturbing the registers of the
// game code that called us.
void call_game(Ctx* c, uint32_t fn, uint32_t a0, uint32_t a1) {
    Ctx saved = *c;
    c->r[3] = a0; c->r[4] = a1;
    c->lr = 0;
    call_indirect(c, fn);
    *c = saved;
}

// Testing aid for live play (G2_INPUT_LIVE_STEP): note Mario's position for the live picture
// and apply "!mv dx dy dz" offsets with the game's own MR::getPlayerPos / MR::setPlayerPos.
void debug_player(Ctx* c) {
    if (!input_live_stepping()) return;
    Ctx probe = *c;
    probe.r[3] = 0; probe.lr = 0;
    call_indirect(&probe, 0x8004F0F0);              // MR::getPlayerPos() -> const TVec3f*
    uint32_t p = probe.r[3];
    if (p < 0x80000000u || p >= 0x81800000u) return;
    float pos[3] = { ldf(p), ldf(p + 4), ldf(p + 8) };
    input_note_player_pos(pos[0], pos[1], pos[2]);
    float d[3];
    if (!input_take_move(d)) return;
    Ctx call = *c;
    call.r[1] -= 0x200;                             // room on the stack for the new position
    uint32_t v = call.r[1] + 0x100;
    stf(v, pos[0] + d[0]); stf(v + 4, pos[1] + d[1]); stf(v + 8, pos[2] + d[2]);
    call.r[3] = v; call.lr = 0;
    call_indirect(&call, 0x8004F180);               // MR::setPlayerPos(const TVec3f&)
    std::fprintf(stderr, "[input] moved Mario by %.0f %.0f %.0f to %.0f %.0f %.0f\n", d[0], d[1], d[2], pos[0] + d[0], pos[1] + d[1], pos[2] + d[2]);
}

// Work out this frame's state (the game reads channel 0 once per game frame).
void update_frame() {
    input_game_frame();
    const InputState& in = input_state();
    g_trig = in.buttons & ~g_prevHold;
    g_release = g_prevHold & ~in.buttons;
    g_hold = in.buttons;
    g_prevHold = in.buttons;
    // Spinning is a shake of the Wii Remote: a short burst of big, alternating
    // accelerations each time the spin button goes down (and while it is held,
    // a new burst every half second, like shaking repeatedly).
    if (in.shake && (!g_prevShake || g_shakeFrames <= -20)) g_shakeFrames = 10;
    g_prevShake = in.shake;
    if (g_shakeFrames > 0) {
        bool ph = g_shakeFrames & 1;
        g_acc[0] = ph ? 2.6f : -2.6f;
        g_acc[1] = -1.0f + (ph ? 1.8f : -1.8f);
        g_acc[2] = ph ? 1.4f : -1.4f;
    } else {
        g_acc[0] = 0; g_acc[1] = -1; g_acc[2] = 0;   // held still, pointing at the TV
    }
    g_shakeFrames--;
    if (g_shakeFrames < -1000) g_shakeFrames = -1000;
}
}

// WPADProbe(chan, &type): is a controller connected, and what kind?
HLE(WPADProbe) {
    int32_t chan = (int32_t)c->r[3];
    bool here = chan == 0 && input_state().connected;
    if (c->r[4]) st32(c->r[4], here ? 1u : 0xFDu);   // 1 = Wii Remote + Nunchuk, 0xFD = nothing
    c->r[3] = here ? 0u : (uint32_t)-1;               // WPAD_ERR_NONE / WPAD_ERR_NO_CONTROLLER
}

HLE(WPADInit)      { (void)c; }
HLE(WPADGetStatus) { c->r[3] = 3; }                  // WPAD_STATE_SETUP: library ready

// WPADGetInfoAsync(chan, WPADInfo* info, callback): battery and status.
// WPADInfo: dpd, speaker, attach, lowBat, nearempty (BOOLs), then u8 battery, led...
HLE(WPADGetInfoAsync) {
    int32_t chan = (int32_t)c->r[3];
    uint32_t info = c->r[4], cb = c->r[5];
    bool here = chan == 0;
    if (info && here) {
        for (int i = 0; i < 0x18; i += 4) st32(info + i, 0);
        st32(info + 0x00, 1);       // pointer camera on
        st32(info + 0x08, 1);       // something attached (the Nunchuk)
        st8(info + 0x14, 4);        // battery: full
        st8(info + 0x15, 1);        // player 1 light
    }
    int32_t result = here ? 0 : -1;
    if (cb) call_game(c, cb, (uint32_t)chan, (uint32_t)result);
    c->r[3] = (uint32_t)result;
}

// KPADReadEx(chan, KPADStatus* samples, count, s32* err) -> number of samples
HLE(KPADReadEx) {
    int32_t chan = (int32_t)c->r[3];
    uint32_t buf = c->r[4], count = c->r[5], errp = c->r[6];
    const InputState& in = input_state();
    if (chan != 0 || !in.connected || !count || !buf) {
        if (errp) st32(errp, (uint32_t)-1);           // WPAD_ERR_NO_CONTROLLER
        c->r[3] = 0;
        return;
    }
    // First read: tell the game a Wii Remote connected and has a Nunchuk.
    if (!g_announced && ld32(0x800000E4) != 0) {
        Ctx probe = *c;
        probe.r[3] = 0; probe.lr = 0;
        call_indirect(&probe, SYM_getWPad__2MRFl);
        if (probe.r[3]) {
            g_announced = true;
            std::fprintf(stderr, "[input] Wii Remote + Nunchuk connected on channel 1 (PC controls)\n");
            call_game(c, SYM_connectCallback__4WPadFll, 0, 0);     // WPAD_ERR_NONE = connected
            call_game(c, SYM_extensionCallback__4WPadFll, 0, 1);   // WPAD_DEV_FREESTYLE = Nunchuk
        }
    }
    menu_game_tick(c);
    debug_player(c);
    update_frame();
    for (uint32_t i = 0; i < 0xF0; i += 4) st32(buf + i, 0);
    st32(buf + 0x00, g_hold);
    st32(buf + 0x04, g_trig);
    st32(buf + 0x08, g_release);
    float mag = std::sqrt(g_acc[0] * g_acc[0] + g_acc[1] * g_acc[1] + g_acc[2] * g_acc[2]);
    float dx = g_acc[0] - g_prevAcc[0], dy = g_acc[1] - g_prevAcc[1], dz = g_acc[2] - g_prevAcc[2];
    stf(buf + 0x0C, g_acc[0]); stf(buf + 0x10, g_acc[1]); stf(buf + 0x14, g_acc[2]);
    stf(buf + 0x18, mag);
    stf(buf + 0x1C, std::sqrt(dx * dx + dy * dy + dz * dz));
    float px = in.ptrX, py = in.ptrY;
    stf(buf + 0x20, px); stf(buf + 0x24, py);
    stf(buf + 0x28, px - g_prevPos[0]); stf(buf + 0x2C, py - g_prevPos[1]);
    stf(buf + 0x30, std::hypot(px - g_prevPos[0], py - g_prevPos[1]));
    stf(buf + 0x34, 1.0f); stf(buf + 0x38, 0.0f);    // remote held level
    stf(buf + 0x48, 2.0f);                           // about 2 m from the TV
    stf(buf + 0x54, 1.0f); stf(buf + 0x58, 0.0f);
    st8(buf + 0x5C, 1);                              // Wii Remote + Nunchuk
    st8(buf + 0x5D, 0);                              // no error
    st8(buf + 0x5E, in.ptrValid ? 2 : 0);            // both sensor bar lights seen
    st8(buf + 0x5F, 5);                              // Nunchuk + acceleration + pointer
    {   // A Nunchuk stick can't leave its round gate: keep the value inside the unit circle.
        // (A gamepad or the arrow keys give about (1, 1) on diagonals; the game ignores
        // values that long, so Mario stood still when steered diagonally.)
        float sx = in.stickX, sy = in.stickY, len = std::hypot(sx, sy);
        if (len > 1.0f) { sx /= len; sy /= len; }
        stf(buf + 0x60, sx); stf(buf + 0x64, sy);
    }
    stf(buf + 0x68, 0.0f); stf(buf + 0x6C, -1.0f); stf(buf + 0x70, 0.0f);   // Nunchuk held still
    stf(buf + 0x74, 1.0f);
    g_prevAcc[0] = g_acc[0]; g_prevAcc[1] = g_acc[1]; g_prevAcc[2] = g_acc[2];
    g_prevPos[0] = px; g_prevPos[1] = py;
    if (errp) st32(errp, 0);
    c->r[3] = 1;
}
