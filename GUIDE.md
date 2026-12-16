# Galaxy 2 Recomp: the plain-English guide

This project turns **your own copy** of *Super Mario Galaxy 2* (Wii, USA, game ID **SB4E01**, revision 0) into a program that runs directly on Windows, with no emulator. You don't need to know how to code to follow this guide. Every command you type is shown in a grey box. Copy it exactly.

> **Where things stand (15 December 2026):** the game is **not playable yet, and shows no picture**. It boots the whole Wii operating system, runs 12 of its own threads, reads files from your extracted disc folder, and runs its main loop frame after frame. Drawing the picture is the current stage. See **ROADMAP.md**.

---

## 1. What is actually happening here? (The 2-minute version)

A Wii game is a list of instructions written for the Wii's processor, a **PowerPC** chip called *Broadway*. Your PC's chip (the AMD processor in the ROG Xbox Ally X) speaks a different language, **x86-64**, so it can't read those instructions.

There are two ways around that:

- **Emulation** (what Dolphin does): a program reads the Wii instructions *while you play* and acts them out. This works well, but the PC is always translating on the fly.
- **Static recompilation** (this project): a tool translates *all* of the game's instructions **once**, ahead of time, into ordinary C++ code. A normal compiler then turns that C++ into a real Windows program.

The translated game still expects a Wii around it: a Wii graphics chip, a Wii disc drive, a Wii Remote. The **runtime** (the `runtime/` folder) is where we build pretend versions of those. It translates "draw this triangle on the Wii's GPU" into "draw this triangle with your PC's graphics card." Most of the remaining work is in that part, and it's also where we can add **16:9 widescreen**, higher resolutions, and Ally X controls.

## 2. What's in this folder

| Folder / file | What it is |
|---|---|
| `tools/recomp.py` | **The translator.** Reads the game's code file and writes C++. |
| `config/SB4E01/` | A map of where each of the game's 50,345 functions begins and ends, with their names. It comes from the open-source *Garigari* project (public-domain CC0 license, see `SOURCE.txt`), and it's what makes this practical. |
| `runtime/` | The pretend Wii: CPU registers, memory, and (eventually) graphics, audio, and input. |
| `CMakeLists.txt` | Build instructions that tell the compiler how to assemble everything. |
| `generated/` | **Empty until you run the translator.** The translated game ends up here. |
| `ROADMAP.md` | What's done and what's next. |
| `config/SB4E01/hle.txt` | Game functions replaced with PC versions (in `runtime/`). |
| `tools/dev_run.py`, `tools/symbolize.py` | Developer helpers: run for a few seconds and show where each game thread is. |

**Important:** nothing from the game is included in this project. The `generated/` folder is made from *your* disc and stays on *your* PC. Never upload it or share it.

## 3. One-time setup on Windows 11 (ROG Xbox Ally X)

You need four free tools. The easiest way to install them is **winget**, the app installer built into Windows 11.

1. Press the **Windows key**, type `terminal`, and open **Terminal**.
2. Paste these lines one at a time, pressing **Enter** after each. Accept any prompts.

```
winget install Python.Python.3.12
winget install Kitware.CMake
winget install Ninja-build.Ninja
winget install Git.Git
```

3. **Install the compiler.** We use **llvm-mingw**, a free C++ compiler for Windows. Microsoft's own compiler chokes on the huge translated files.
   - Go to the llvm-mingw *Releases* page on GitHub (search "llvm-mingw releases").
   - Download the file whose name ends in **`-ucrt-x86_64.zip`**.
   - Unzip it to `C:\llvm-mingw` (rename the folder so the path is exactly that).
   - Add it to your PATH: press the **Windows key**, type `environment variables`, open **Edit the system environment variables** → **Environment Variables…** → under *User variables* select **Path** → **Edit** → **New** → type `C:\llvm-mingw\bin` → **OK** on every window.
4. **Close Terminal and open it again** so it notices the new tools. Check that everything is there:

```
python --version
cmake --version
ninja --version
clang++ --version
```

Each command should print a version number. If any says "not recognized", redo that tool's install step and reopen Terminal.

## 4. Translate your copy of the game

You already did the Dolphin part. Your extracted game is in `Documents\dolphin gmaes\smg2`, and the file the translator needs is `smg2\sys\main.dol`.

(If you ever need to redo it: in Dolphin, right-click the game → **Properties** → **Filesystem** → right-click the disc → **Extract System Data**.)

In Terminal, go into this project folder. If you saved it in Documents, type:

```
cd "$HOME\Documents\galaxy2-recomp"
```

Then run the translator:

```
python tools\recomp.py "$HOME\Documents\dolphin gmaes\smg2\sys\main.dol" generated\SB4E01
```

It takes about 10 seconds. You should see:

```
main.dol OK. 50417 functions in the map.
Translated 1565995 instructions in 50417 functions into 127 files.
Every instruction was recognised.
```

If it says *"This main.dol is not Super Mario Galaxy 2 USA (SB4E01) revision 0"*, the file is from a different version of the game. This project only supports the USA disc.

## 5. Build the program

```
cmake -S . -B build -G Ninja -DCMAKE_CXX_COMPILER=clang++
ninja -C build
```

The first time, CMake also downloads SDL3 (the library that makes the window), so you need internet. The second command compiles 127 big files. Expect **3 to 10 minutes** on the Ally X, and plug it in first. When it finishes, the program is `build\galaxy2.exe`.

## 6. Run it (developer test)

```
build\galaxy2.exe "$HOME\Documents\dolphin gmaes\smg2\sys\main.dol"
```

Keep the extracted folder exactly as Dolphin made it: the program finds `boot.bin`, `fst.bin` and the `files` folder next to `main.dol` and reads the game's data from there.

**What you'll see right now:** a window (16:9, press **F11** for fullscreen) showing what the game draws, drawn slowly by the CPU for now, plus text in Terminal. The Wii OS banner, messages from the game's threads and disc, then a status line about every 5 seconds:

```
[status] 300 video frames | GPU: ... bytes, ... draws, ...
```

If the frame count keeps going up, the game is running. Press **Ctrl + C** to stop it.

### Controls (Ally X / any Xbox-style controller)

The game thinks it has a Wii Remote with a Nunchuk plugged in.

| Ally X | Wii | What it does in the game |
|---|---|---|
| Left stick | Nunchuk stick | move Mario |
| A | A | jump, confirm |
| X or LB | B | back / Star Bit shot |
| B or RT | shake the remote | spin |
| LT | Z | crouch |
| RB | C | camera |
| Right stick | pointer | move the on-screen star pointer |
| Touch screen / mouse | pointer | point straight at something; tap/left-click = A |
| Start / Back | + / − | pause menu / − |
| D-pad | D-pad | camera, menus |
| Y / R3 | 1 / 2 | |

Keyboard: arrows = move, Space = jump, Shift = spin, X = B, Z, C, Enter = +, Backspace = −, I J K L = D-pad.

**Getting into the game:** on the title screen press **A and X together** (that's A+B on a Wii Remote). On the file screen, move the pointer (right stick or touch) onto a file and press A, answer the questions the same way (point at the button, press A), and the game starts with the opening level.

**Check the graphics code on its own** (no game needed). This draws a few coloured shapes and saves them as `gx_selftest.bmp`:

```
build\galaxy2.exe --gx-selftest
```

**Save pictures from the game:** set this before running, and the frame being sent to the TV is saved as `frame_00300.bmp`, `frame_00600.bmp`, ... in the folder you ran it from. `=1` saves about every 5 seconds; a bigger number is "every that many video frames" (60 = once a second).

```
$env:G2_SAVE_FRAMES=60
```

**The PC menu.** Press both sticks in together (L3 + R3), or F1 / Esc on a keyboard, to pause and open the PC menu. Move with the D-pad or left stick, A to choose, B to go back or close, LB / RB to change tab. It has:

- **Game**: resume, *Lift Mario up* and *Save / Return to saved position* (for when you are stuck), game speed, screenshot (a full-resolution PNG in `screenshots` next to `galaxy2.exe`), restart, quit.
- **Display**: full screen, stretch, widescreen, V-Sync, resolution, texture pack, frame-rate counter, pop-up messages.
- **Sound**: volume, mute, mute when in the background.
- **Controls**: pointer speed, invert pointer, stick dead zone, pause when in the background.
- **Cheats**: infinite health, infinite lives, moon jump, +100 Star Bits, +10 lives, and codes from a codes file (below).
- **Help**: controls, moves, the pointer, Yoshi, Launch Stars, health and lives, "I am stuck", and notes on this PC version.
- **Debug**: Mario's position, performance details, frame pacing, CPU renderer, saving the game's textures, renderer details.

Settings are kept in `galaxy2_settings.ini` next to `galaxy2.exe` (delete it to go back to the defaults). Settings marked RESTART take effect after *Game > Restart*.

**Cheat codes file.** Put Gecko codes for SB4E01 in `cheats\SB4E01.txt` next to `galaxy2.exe`: a `$Name` line, optional `*description` lines, then the code lines (`XXXXXXXX YYYYYYYY`). Then choose *Cheats > Reload codes*. Only codes that change game data can work. Codes that patch the game's program (C2 codes, or writes into 0x80004000-0x80643D20) are listed but greyed out, because the program has been translated to PC code. Two published codes were tested and work: *99 Lives* (`00E40E78 00000063`) and *999 Coins* (`04A75D00 000003E7`), both from GeckoCodes.org.

Live test commands (for developers): `!menu open|up|down|left|right|a|b|lb|rb` in the `G2_INPUT_LIVE` file presses menu keys. `!shot C:\path\name.png` saves the next picture at full resolution (e.g. 2432x1368 at 3x), with no menu or read-outs on it. They also work while the menu has the game paused. With `G2_LIVE_SHOT=shot.bmp`, the menu or read-outs are saved as `shot.bmp_menu.bmp` (1280x720). `$env:G2_GPU_STATS=1` now also prints pictures per second.

**Graphics settings.** The game is drawn on the graphics chip (OpenGL) at a multiple of the Wii's resolution, chosen from your screen (1080p: 2x, 1440p: 3x, 4K: 5x). Drawing runs on its own CPU core, like Dolphin's "dual core".

```
$env:G2_SCALE=5               # force the resolution multiple (1-8); 5 = about 4K
$env:G2_RENDERER="software"   # the old CPU renderer instead (slow; for comparing)
$env:G2_VSYNC=1               # wait for the screen's refresh when showing pictures
$env:G2_GX_THREAD=0           # draw on the game's own thread (for debugging)
```

**Texture packs** use Dolphin's file names (`tex1_WxH_<hash>_<fmt>.png`). Put the PNG files (sub-folders are fine) in a `textures` folder next to `galaxy2.exe`, or point at another folder with `$env:G2_TEXTURE_DIR="D:\packs\SB4E01"`. `$env:G2_DUMP_TEXTURES=1` saves the game's own textures to `textures_dump\SB4E01` with the same names, so you can make or check a pack. Only use packs you trust and are allowed to use.

**Sound** is on by default (the game's own music and effects, mixed on the PC and played through your speakers).

```
$env:G2_MUTE=1                  # silence
$env:G2_AUDIO_DUMP="sound.wav"  # also record everything you hear to a WAV file
```

**Extra messages for troubleshooting** (type before the run command, in the same Terminal window):

```
$env:G2_LOG_DISC=1     # list every file the game reads
$env:G2_LOG_MMIO=1     # list every hardware register the game touches
$env:G2_LOG_GX=1       # report unknown graphics commands
$env:G2_ASPECT="4:3"   # turn the game's widescreen mode off
$env:G2_NO_WINDOW=1    # run without a window
$env:G2_MEM2_EXTRA_MB=0 # give the game exactly a real Wii's memory (default: 16 MB extra)
$env:G2_NO_PACING=1    # turn off frame pacing (not recommended)
```

**Developer tools** (for testing without anyone holding the controller):

```
$env:G2_INPUT_SCRIPT="900-905:A+B;1300-1340:@0.3,0.6"   # press buttons / point at x,y on given game frames
$env:G2_DUMP_THREADS=1   # every 5 s, show what each game thread is waiting for
$env:G2_RENDER_THREADS=4 # how many CPU cores draw the picture (default: all but one)
$env:G2_TRACE_ONCE=1     # functions listed in config/SB4E01/trace.txt: print the first time each runs
$env:G2_TRACE_FAILS=1    # ... or print only calls that return 0
$env:G2_GX_LOG_FRAME=2625 # describe every draw and screen copy of TV picture number 2625
$env:G2_GPU_STATS=1      # graphics-chip renderer timings every 300 pictures
$env:G2_AUDIO_LOG=1      # which sound voices are playing, now and then
$env:G2_GX_DUMP_AT=0,30  # with G2_GX_LOG_FRAME: save the screen buffer before those draws of that picture
$env:G2_INPUT_LIVE="cmd.txt"   # steer a running game: add lines like "90:STICKRIGHT" or "20:A" ("60:-" waits)
$env:G2_LIVE_SHOT="shot.bmp"   # keep saving the current picture (every 15 frames), frame number in shot.bmp.txt
$env:G2_WATCH="81231340:4"     # print a memory value whenever it changes
$env:G2_INPUT_LIVE_STEP="1"    # with G2_INPUT_LIVE: pause whenever the commands run out, save the picture then
                               #   (shot.bmp.txt also gives Mario's position); extra command lines:
                               #   "!log" describes every draw of the next picture, "!mv 0 300 0" moves Mario,
                               #   "!peek 80001234 8" prints memory words, "!find 8066F918" lists where a word is,
                               #   "!skipblend 56F9" hides draws with that blend mode ("!skipblend" alone undoes it)
$env:G2_SHOT_RANGE="6800-6830,9000-9030"   # with G2_LIVE_SHOT: keep a numbered copy (rb_FRAME.bmp) in those game frames
$env:G2_LOG_AT=6813            # describe every draw of the picture made at game frame 6813
build\galaxy2.exe --interp-selftest main.dol   # compare the translated code with the built-in interpreter
```

If the game ever stops making new frames for 5 seconds, a `[watchdog]` line says where it is stuck.

Your save file lives in `%LOCALAPPDATA%\Galaxy2Recomp\nand\title\00010000\53423445\data`.

## 7. Glossary

- **main.dol**: the file on a Wii disc that holds the game's program code (about 7.5 MB). Everything else on the disc is levels, models, music, and so on.
- **Function**: one small routine in the game, like "make Mario jump" or "load a texture". Galaxy 2 has about 50,000 of them.
- **Runtime**: our pretend Wii that the translated code runs on.
- **Paired singles**: a special Wii math feature that does two calculations at once. The translator supports it.
- **MMIO / hardware registers**: special memory addresses the game reads and writes to control the Wii's chips. Next on the list.
- **Big-endian**: the Wii stores numbers "backwards" compared with a PC. The runtime flips them automatically.

## 8. Credits & legal

- Function map: [SMGCommunity/Garigari](https://github.com/SMGCommunity/Garigari), CC0-1.0. This project does **not** contribute to Garigari or use its decompiled source; we only use its public-domain address map.
- Approach inspired by N64Recomp and the Wii/3DS recompilation projects that came before.
- Not affiliated with Nintendo. You must own the game. No game code or assets are included, and none should ever be committed or shared.
