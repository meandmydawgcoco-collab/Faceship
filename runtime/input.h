// input.h - what the player is pressing, in Wii Remote + Nunchuk terms.
#pragma once
#include <cstdint>

// Wii Remote / Nunchuk button bits, as the game's KPAD library reports them.
enum : uint32_t {
    WB_LEFT = 0x0001, WB_RIGHT = 0x0002, WB_DOWN = 0x0004, WB_UP = 0x0008,
    WB_PLUS = 0x0010, WB_2 = 0x0100, WB_1 = 0x0200, WB_B = 0x0400, WB_A = 0x0800,
    WB_MINUS = 0x1000, WB_Z = 0x2000, WB_C = 0x4000, WB_HOME = 0x8000,
};

struct InputState {
    uint32_t buttons = 0;       // WB_* bits held
    float stickX = 0, stickY = 0;   // Nunchuk stick, -1..1, up = +1
    float ptrX = 0, ptrY = 0;       // pointer on screen, -1..1 (left/top = -1)
    bool  ptrValid = true;          // pointer is on the screen
    bool  shake = false;            // shake the Wii Remote (spin)
    bool  connected = true;         // controller connected
};

// window.cpp (or window_none.cpp) hands over the PC controls once per frame...
void input_set_live(const InputState& s);
void input_frame();
// Called once per game frame (wpad.cpp): mixes in G2_INPUT_SCRIPT, advances one frame.
void input_game_frame();
const InputState& input_state();
uint64_t input_frame_count();
// Testing aid: "!mv dx dy dz" lines in the G2_INPUT_LIVE file move Mario (wpad.cpp does it).
bool input_take_move(float d[3]);
// wpad.cpp notes Mario's position while live control is on; the live picture reports it.
void input_note_player_pos(float x, float y, float z);
bool input_player_pos(float p[3]);
// true once the G2_INPUT_SCRIPT presses are over and G2_INPUT_LIVE_STEP is on
bool input_live_stepping();
