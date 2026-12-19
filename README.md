# Faceship

> [!WARNING]
> **NEVER run random, untrusted PowerShell scripts from strangers.** Not from issues, comments, Discord or videos.
> A command like `iex (irm ...)` downloads and runs a program from someone else's site, and can take over your PC.
> This project never asks you to paste one: the only PowerShell it uses is in its own files and releases.
> If a comment tells you to run one, don't, and report it.

**Build a native Windows version of *Super Mario Galaxy 2* from your own disc.**

> **Bring your own game.** This repository contains **no game files**: no code, art, sound, text or levels from the game. Faceship turns the disc *you own* into a PC program on *your* PC, and everything it makes from your disc stays there.
>
> Unofficial fan project. Not made, endorsed or supported by Nintendo.

- [What is this?](#what-is-this)
- [What to expect right now (honest status)](#what-to-expect-right-now-honest-status)
- [What you need](#what-you-need)
- [Step by step](#step-by-step)
- [Playing](#playing)
- [The PC menu](#the-pc-menu)
- [Settings, texture packs and cheat codes](#settings-texture-packs-and-cheat-codes)
- [Troubleshooting](#troubleshooting)
- [What stays on your PC, and what never to share](#what-stays-on-your-pc-and-what-never-to-share)
- [More reading](#more-reading)
- [Credits and legal](#credits-and-legal)

---

## What is this?

*Super Mario Galaxy 2* was written for the Wii's PowerPC processor. An emulator such as Dolphin pretends to be a whole Wii while the game runs. This project does something different: a **static recompilation**.

1. **Translate.** A translator (`tools/recomp.py`) reads the game's program (`main.dol`) from your disc. It rewrites every one of its 1.5 million processor instructions as C++ code, *once, ahead of time*.
2. **Compile.** That C++ is compiled together with a hand-written "pretend Wii" (`runtime/`), which provides graphics, sound, controls, files and saves, into one ordinary Windows program, `galaxy2.exe`.
3. **Play.** `galaxy2.exe` runs natively and reads the game's levels, art and music from your extracted disc folder, like the Wii reads them from the disc.

**Faceship** is the one-click part. It checks your disc, gets the free build tools, and runs steps 1 and 2 for you.

Because the translated code is made from your disc, it can never be shared. That's why everyone builds their own copy, and why Faceship exists.

---

## What to expect right now (honest status)

This is a **work in progress**. It runs the game, but it is not finished and you will meet bugs.

**Works**
- **Start to play:** boots from power-on through the title screen, file select, saving, the opening storybook and the castle cutscene, into the first galaxies.
- **Played through:**
  - **Sky Station Galaxy:** played to the end.
  - **Yoshi Star Galaxy:** mostly played (riding Yoshi, his tongue, Launch Stars), but not yet to its Power Star.
- **Graphics:** drawn on your graphics chip (OpenGL 3.3) at up to 8× the Wii's resolution, with 16:9 widescreen (the game's own widescreen mode), and Dolphin-style texture packs.
- **Sound:** the game's own music and sound effects, mixed on the PC.
- **Controls:** an Xbox-style controller (built for the ROG Xbox Ally X), plus keyboard, mouse and touch screen. The Star Pointer works, including aiming and locking on with Yoshi.
- **Saves:** they work, and are kept in `%LOCALAPPDATA%\Galaxy2Recomp\nand`.
- **Using a save from Dolphin or the internet:** in Dolphin, choose *Tools > Import Wii Save...* and pick the save file (a `data.bin`-style file from a Wii SD card or a save website). Then in this game open the PC menu (L3 + R3 or F1) and choose *Game > Copy save from Dolphin*. Your current save is backed up first, and the game restarts with the copied save. USA, European, Japanese and Korean saves all work.
- **PC menu:** pause, settings, cheats, help for stuck players, and debug options (see below).

**Not there yet / known issues**
- **Speed:** depends on your graphics chip and the resolution. Measured on a ROG Xbox Ally X (Radeon 890M):
  - menus: 60 frames per second;
  - inside the Starship: about 56 at 2× resolution and about 28–30 at 5× (≈4K).

  If it stutters, lower *Resolution* in the PC menu.
- **Only the first galaxies are tested.** Later worlds may crash, hang, or draw things wrong.
- **Missing graphics effects:** fog and "indirect textures" (heat-haze / distortion effects) are not done yet. A few known glitches remain in the opening storybook.
- **Save date:** the save file's date shows 01/01/2000.
- **Extra memory:** the PC version gives the game 16 MB more memory than a real Wii. With the exact amount, one memory pool ran short, and we don't yet know why.
- **Only one version is supported:** the USA disc, SB4E01, first release (revision 0). Faceship checks this and tells you if your disc is different.

---

## What you need

| | |
|---|---|
| **Your game** | Your own *Super Mario Galaxy 2* disc, **USA version (SB4E01)**, extracted with Dolphin (below). |
| **PC** | Windows 10 or 11, 64-bit. A graphics chip with OpenGL 3.3 (any from the last ~10 years). |
| **Disk space** | About **2 GB** free for the build (translated code ~85 MB, compiled files ~280 MB, plus the tools), on top of your extracted disc (~4 GB). |
| **Internet** | For the first build only: free tools and the SDL3 library are downloaded. |
| **Time** | 10–30 minutes for the first build; later rebuilds are much quicker. |

**Free build tools.** Faceship finds these, or offers to install them with **winget** (Windows' own app installer):

| Tool | What it's for | winget id |
|---|---|---|
| Python 3 | runs the translator | `Python.Python.3.13` |
| CMake | sets up the build | `Kitware.CMake` |
| Ninja | runs the build quickly | `Ninja-build.Ninja` |
| llvm-mingw | the C++ compiler (clang) | `MartinStorsjo.LLVM-MinGW.UCRT` |
| Git | fetches the SDL3 library during the first build | `Git.Git` |

---

## Step by step

### 1. Extract your disc with Dolphin
1. In Dolphin, right-click *Super Mario Galaxy 2* → **Properties** → **Filesystem** tab.
2. Right-click the disc entry at the top → **Extract Entire Disc…** and choose an empty folder, e.g. `D:\SMG2`.
3. When it finishes, that folder holds `sys\main.dol`, `sys\boot.bin`, and a `files` folder with the game's data.

### 2. Get Faceship
Download **`Faceship.zip`** from the [Releases](../../releases) page and unzip the *whole* folder somewhere, for example `Documents\Faceship`. Keep `Faceship.exe` in that folder: it builds from the source code next to it.

### 3. Run Faceship
Double-click **`Faceship.exe`**. A window opens and walks you through six steps:

| Step | What happens |
|---|---|
| 1. Find your extracted disc | A folder picker opens; choose the folder from step 1 (the one with `sys` in it). |
| 2. Check the game version | Faceship compares `main.dol`'s SHA-1 fingerprint with the USA revision 0 (`7d798108…`). A different version is refused with a clear message. |
| 3. Check the build tools | Lists each tool as *found* or *missing*. For missing ones it asks **"Install the missing tools now? [Y/n]"**. Answering Y lets winget install them; winget shows each tool's licence, and Y accepts it. |
| 4. Translate | `tools/recomp.py` writes about 128 C++ files into `generated\SB4E01` (about a minute). |
| 5. Compile | CMake and Ninja compile about 425 files. **This is the long part.** The first time it also downloads SDL3. |
| 6. Install | Copies `galaxy2.exe` into your disc's `sys` folder and writes **`Play Galaxy 2.bat`** next to it. |

At the end Faceship offers to start the game. Everything it printed is also saved in `faceship.log` next to `Faceship.exe`.

**Command-line options** (optional): `Faceship.exe "D:\SMG2"` skips the folder picker. `--yes` answers yes to every question. `--no-start` doesn't start the game at the end.

### 4. Rebuilding after an update
Download the new `Faceship.zip`, unzip it over the old folder (or to a new one), and run `Faceship.exe` again. If you reuse the same folder, only what changed is recompiled.

---

## Playing

Start the game with **`Play Galaxy 2.bat`** in your disc's `sys` folder. It starts `galaxy2.exe --audio`, with sound forced on, and writes messages to `galaxy2.log`. You can also double-click `galaxy2.exe`: it finds `main.dol` next to itself.

The first screens (the Wii Remote strap warning) are silent, as on a Wii. The music starts at the title screen.

### Controls

| Controller (Xbox layout / ROG Ally X) | Wii | What it does | Keyboard |
|---|---|---|---|
| Left stick | Nunchuk stick | move Mario | Arrow keys |
| A | A | jump, confirm | Space |
| X or LB | B | back, shoot Star Bits | X |
| B or RT | shake the Remote | spin | Shift |
| LT | Z | crouch | Z |
| RB | C | camera | C |
| Right stick | pointer | move the Star Pointer (it stays where you leave it) | |
| Touch screen / mouse | pointer | point straight at something; tap / left-click = A | Mouse |
| Start / Back | + / − | pause menu / − | Enter / Backspace |
| D-pad | D-pad | camera, menus | I J K L |
| Y / R3 | 1 / 2 | | |
| **L3 + R3 (both sticks in)** | | **PC menu** | **F1 or Esc** |
| | | full screen | F11 |

**Getting past the title screen:** press **A and X together** (A+B on a Wii Remote).

---

## The PC menu

Press **L3 + R3** (both sticks in) or **F1 / Esc** at any time. The game **pauses**, and when you close the menu it carries on exactly where it was. Move with the D-pad or left stick, **A** to choose, **B** to go back / close, **LB / RB** to change tab.

| Tab | What's in it |
|---|---|
| **Game** | Resume · **Lift Mario up** (unsticks him from walls/floors) · **Save Mario's position / Return to saved position** · Game speed 50–200% · Take a screenshot (full-resolution PNG in `screenshots`) · Restart · Quit |
| **Display** | Full screen · Stretch to fill · Widescreen 16:9 · V-Sync · Resolution (Automatic, 1×–8×) · Texture pack on/off · Frame-rate counter · Pop-up messages |
| **Sound** | Volume · Mute · Mute in background · **Always play sound (override)** |
| **Controls** | Pointer speed · Invert pointer · Stick dead zone · Pause when in background |
| **Cheats** | Infinite health · Infinite lives · Moon jump · +100 Star Bits · +10 lives · codes from your cheat-codes file |
| **Help** | Controls · Basic moves · Star Pointer · Riding Yoshi · Launch Stars · Health and lives · **"I am stuck – what can I do?"** · About this PC version |
| **Debug** | Mario's position read-out · Performance details · Frame pacing · CPU renderer · Save the game's textures · Renderer info |

Settings marked **RESTART** apply after *Game → Restart*. The menu is drawn by this project's own code; none of it is the game's art.

---

## Settings, texture packs and cheat codes

**Settings file.** Everything you change in the menu is saved in `galaxy2_settings.ini` next to `galaxy2.exe`. Delete the file to go back to the defaults.

**Texture packs.** These use Dolphin's file names (`tex1_WxH_<hash>_<fmt>.png`). Put the PNGs (sub-folders are fine) in a `textures` folder next to `galaxy2.exe`. *Debug → Save the game's textures* writes the game's own textures to `textures_dump\SB4E01`, for making packs. Only use packs you trust and are allowed to use.

**Cheat codes.** Put Gecko codes for SB4E01 in `cheats\SB4E01.txt` next to `galaxy2.exe`, then choose *Cheats → Reload codes*:
```
$Code name
*Optional description
XXXXXXXX YYYYYYYY
```
Only codes that change the game's **data** can work. Codes that patch the game's **program** (C2 "insert assembly" codes, or writes into 0x80004000–0x80643D20) can't, because the program has been translated to PC code. Those codes are listed but greyed out, with the reason. Two published codes were tested and work: *99 Lives* and *999 Coins*.

**Switches for the command line** (advanced; most are also in the menu):

| | |
|---|---|
| `galaxy2.exe --audio` | Sound on at full volume, overriding every mute |
| `G2_SCALE=1..8` | Resolution multiple |
| `G2_ASPECT=4:3` | Original 4:3 picture |
| `G2_RENDERER=software` | CPU renderer (slow; for comparisons) |
| `G2_VSYNC=1` | Wait for the screen |
| `G2_TEXTURE_DIR=...` | Texture pack folder |
| `G2_GPU_STATS=1` | Speed and renderer statistics in the log |
| `G2_AUDIO_DUMP=sound.wav` | Record everything you hear |

The full list is in [GUIDE.md](GUIDE.md).

---

## Troubleshooting

| Problem | What to do |
|---|---|
| Faceship: *"There is no sys\main.dol"* | Choose the folder Dolphin extracted to (the one containing `sys` and `files`), not the `.iso`/`.wbfs` file. |
| Faceship: *"not the USA SB4E01 revision 0"* | Only that version is supported. PAL (SB4P01) and Japanese (SB4J01) discs are different programs. |
| Faceship: a tool *"still cannot be found"* after installing | Close Faceship and open it again (Windows sometimes needs a moment), or install it by hand (GUIDE.md section 3). |
| Faceship: *"Setting up the build failed"* | The first build downloads SDL3 from GitHub: check your internet connection, then run Faceship again. |
| `galaxy2.exe` opens and closes at once | Keep it in the `sys` folder next to `main.dol`, or start it as `galaxy2.exe "D:\SMG2\sys\main.dol"`. |
| No sound | Start with `Play Galaxy 2.bat` (or `galaxy2.exe --audio`). `galaxy2.log` names the speakers used ("[audio] speakers: …") and confirms "5 seconds of sound sent". Check Windows' volume mixer. |
| Stutters / slow | PC menu → Display → Resolution: pick 2× or 3×. Turn on the frame-rate counter to see the effect. |
| Mario stuck in a wall | PC menu → Game → Lift Mario up. |
| Game froze (picture and sound stop) | Close it and start again. Your progress is saved wherever the game itself saved. Please report where it happened. |
| Menu won't open on a controller | Press both sticks *all the way in* at the same moment. F1 / Esc also work. |

---

## What stays on your PC, and what never to share

Made from your disc, so **never upload, share or zip** these:
- the extracted disc folder;
- `generated\` (the translated code);
- `build\`;
- `galaxy2.exe`;
- `textures_dump\`;
- saved screenshots of the game;
- your save files.

This repository and `Faceship.zip` contain only this project's own source code, documents and the Faceship program. The release script refuses to build the zip if anything that looks like game data gets in.

---

## More reading

- **[GUIDE.md](GUIDE.md)**: beginner's guide: setup by hand, every switch, developer tools.
- **[for-nerds.md](for-nerds.md)**: the long technical deep dive: how the translator, the pretend Wii, the renderer, the sound mixer, the menu and Faceship work, and why.
- **[ROADMAP.md](ROADMAP.md)**: what's done and what's next.

---

## Credits and legal

- **Symbol map:** function names and addresses come from the [Garigari](https://github.com/SMGCommunity/Garigari) project, released under **CC0** (see `config/SB4E01/LICENSE-Garigari-CC0.txt`).
- **SDL3:** windows, controllers and sound, under the zlib licence (downloaded during the build).
- **Cheat codes:** the two codes tested above were published by GeckoCodes.org. They are not included here.
- *Super Mario Galaxy 2* and its characters are trademarks of Nintendo. This project is not affiliated with Nintendo, contains none of its game content, and requires a legally owned copy of the game.

## Request a feature

Is there something you'd like to see? [Open an issue](https://github.com/meandmydawgcoco-collab/Faceship/issues/new) and describe it. Feature requests are shared across all of these game ports, and we'll try to add them to every game, not just this one.
