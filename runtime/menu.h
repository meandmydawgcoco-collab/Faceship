// menu.h - the PC menu that sits on top of the game: pause, settings, cheats,
// help for stuck players and debug options, plus the small on-screen displays
// (frame-rate counter, position read-out, short messages).
//
// Everything here is drawn by our own code on the PC; none of it is the game's art.
// Open it with both sticks pressed in (L3 + R3) on a controller, or F1 / Esc on a keyboard.
#pragma once
#include <cstdint>
#include <string>

struct Ctx;

enum MenuKey { MK_UP, MK_DOWN, MK_LEFT, MK_RIGHT, MK_ACCEPT, MK_BACK, MK_TAB_PREV, MK_TAB_NEXT, MK_TOGGLE };

// Saved in galaxy2_settings.ini next to galaxy2.exe.
struct MenuSettings {
    // display
    bool fullscreen = false;
    bool vsync = false;
    int  scale = 0;            // 0 = pick from the screen, else 1-8 x the Wii's resolution (restart)
    bool widescreen = true;    // 16:9 (restart)
    bool stretch = false;      // fill the window instead of keeping the picture's shape
    bool showFps = false;
    bool texturePack = true;   // use a texture pack if one is installed (restart)
    bool software = false;     // CPU renderer instead of the graphics chip (restart)
    // sound
    int  volume = 100;         // percent
    bool mute = false;
    bool muteInBackground = false;
    bool forceAudio = false;   // override every mute: sound always on at full volume
    // controls
    int  pointerSpeed = 100;   // percent
    int  deadzone = 18;        // percent of stick travel ignored
    bool invertPointerY = false;
    // gameplay / comfort
    int  gameSpeed = 100;      // percent
    bool pauseInBackground = true;
    bool messages = true;      // short pop-up messages
    // debug
    bool showPos = false;
    bool showStats = false;
    bool pacing = true;
    bool dumpTextures = false; // restart
    // cheats
    bool infHealth = false, infLives = false, moonJump = false;
};

// main(): read the settings file; settings that only apply at start-up are handed on
// as the G2_* switches (a switch the user set themselves wins).
void settings_load_and_apply_env();
const MenuSettings& settings();

bool menu_is_open();
void menu_set_open(bool open);
void menu_key(MenuKey k);
// The picture to lay over the game (RGBA, w x h), or nullptr when there is nothing to show.
// *changed tells whether it differs from the last one handed out.
const uint32_t* menu_overlay(int w, int h, bool* changed);

// Called once per game frame from game code (wpad.cpp): cheats, teleports, codes.
void menu_game_tick(Ctx* c);
// Called once per video frame (timers.cpp) with the number of pictures the game has finished.
void menu_video_frame(uint64_t gameFrames);

void menu_message(const std::string& text);   // a short pop-up message
bool menu_take_screenshot_request();
std::string menu_screenshot_dir();            // ".../screenshots/" next to galaxy2.exe
void settings_clear_env();
std::string menu_exe_dir();                   // the folder galaxy2.exe is in, ending in a slash                    // undo settings_load_and_apply_env (before restarting)
bool menu_quit_requested();
bool menu_restart_requested();

// Implemented by window.cpp / window_none.cpp: apply display / sound settings now.
void window_apply_settings();
// audio_out.cpp: 0..1
void audio_out_set_volume(float v);
// gx_gpu.cpp: a short description of the renderer for the debug page
std::string gpu_describe();
