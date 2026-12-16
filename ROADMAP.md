# Roadmap

## ✅ Milestone 1: Translate and compile (done, 15 Dec 2026)
- Translator covers every instruction in SB4E01 rev 0: 1,565,995 instructions across 50,417 functions, 0 unknown. That includes all integer, floating-point, and **paired-single** instructions and quantized loads/stores (`psq_l`/`psq_st`).
- Jump tables (`switch` statements) are recovered from the data sections.
- The compiler routines with many entry points (`_savegpr_*`, `_restfpr_*`) get one function per entry.
- Output compiles with clang in about 3 minutes on 2 cores and links into one 47 MB program.
- **First boot test:** the program loads main.dol, runs `__start` → `OSInit` → `EXIInit`, then waits on EXI hardware in `EXISync`.

## ✅ Milestone 2: Make the Wii's insides work (done, 15 Dec 2026)
The game now boots through the whole Wii OS, starts its own engine, and runs its main frame loop.
- **Hardware registers** (`runtime/mmio.cpp`): memory card bus, video, audio and GPU registers answer the way the game expects.
- **Function replacements** (`config/SB4E01/hle.txt` → `runtime/*.cpp`): 30 game functions are swapped for PC versions.
- **IOS** (`runtime/ios.cpp`), the Wii's second processor: disc drive, system settings, power button and Bluetooth devices.
- **Threads** (`runtime/threads.cpp`, `fiber.cpp`): every game thread runs on its own PC fiber. The game's own scheduler still decides who runs; 12 threads are running.
- **Interrupts** (`runtime/events.cpp`, `timers.cpp`): 60 Hz video interrupt, OS alarms (decrementer), disc completion and GPU "done" signals. Interrupts can cut into busy loops, like on the real console.
- **Temporary stand-ins:** Wii Remote reports "not connected"; the audio thread is parked (no sound); the audio DSP boot is skipped.

## ✅ Milestone 3: Disc and files (mostly done)
- `runtime/disc.cpp` builds a **virtual disc** from Dolphin's extracted folder using the disc's own file table: no repacking. 3,940 files are mapped.
- The game reads its sound tables, fonts, layouts, every level's resource list, effects and lighting, and gets as far as Mario's animations.
- ✅ **Saves** (`runtime/nand.cpp`): the Wii's internal storage is a folder, `%LOCALAPPDATA%\Galaxy2Recomp\nand`. Files and folders can be created, read, written, renamed and deleted.
- ✅ **System settings**: a SYSCONF is written at every start with **16:9 widescreen on** (the game's own widescreen mode), English, 60 Hz, progressive, stereo. `G2_ASPECT=4:3` turns widescreen off.

## ⏭ Milestone 4: Graphics (the big one), started
- ✅ Read the game's GX command stream (write-gather pipe at `0xCC008000`): commands, display lists, draw calls and vertex sizes (`runtime/gx_fifo.cpp`). GPU tokens and "draw done" interrupts work.
- ✅ **Software renderer, first version** (`runtime/gx_render.cpp`): vertex decoding (direct and from arrays), the game's position matrices, projection and viewport, depth buffer, culling, scissor, alpha blending, screen clears, and the copy to the TV buffer in the Wii's YUV format. Checked by `galaxy2 --gx-selftest`.
- ✅ **Textures**: all 11 Wii formats (I4, I8, IA4, IA8, RGB565, RGB5A3, RGBA8, C4, C8, C14X2, CMPR), palettes, repeat/mirror/clamp (`runtime/gx_texture.cpp`).
- ✅ **TEV colour combiner**: up to 16 stages, constant colours, swap tables, bias/scale/clamp, alpha test. Texture coordinate generation with texture matrices, perspective-correct.
- ✅ **Lighting**: per-vertex, 8 lights, ambient/material from register or vertex, diffuse and spot/distance attenuation.
- All checked by `galaxy2 --gx-selftest` (14 checks).
- ✅ **Live window** (SDL3, `runtime/window.cpp`): 16:9 (or 4:3), resizable, F11 for fullscreen.
- ✅ **Graphics-chip renderer** (`runtime/gx_gpu.cpp`, OpenGL 3.3): the TEV as a shader (incl. compare mode, constant alpha), upscaling (G2_SCALE, auto 2x-5x), Dolphin-named texture packs and dumping, screen-to-texture copies kept on the GPU in the format the game asked for, batching (~23,000 game draws -> ~130 OpenGL draws per frame), drawing on its own thread, pictures shown from another. 60 fps on menus and the opening story in a window on the dev PC.
- ✅ Post texture matrices ("dual texture transform").
- **Known graphics bugs (from screenshots, 15 Dec 2026):** the storybook "brush reveal" in the opening story doesn't show its pictures (pink stripes / smears, previous page's text stays); the title screen's background is near black; the A-button prompt is sometimes a grey ball; odd stacks of digit sprites on file select. Not yet done: fog, indirect textures (distortion effects), z-textures.
- **16:9 widescreen:** widen the projection matrix, and anchor the HUD to the screen edges instead of stretching it.
- Higher internal resolution and 60 fps vsync on the Ally X's 1080p / 120 Hz screen.
- ✅ Title screen, file select and the opening level run in a window (CPU drawing, spread over all cores). Speed on the dev PC: ~45-60 frames/s on menus, ~30 in the opening level.
- ✅ Display lists the game records into memory (CPU FIFO "not linked" mode) are stored, not drawn.

## ⏭ Milestone 5: Audio (now the blocker)
- The opening story starts a streamed song (JASAramStream) and times its pages to it. The audio thread is parked (`run__14JASAudioThreadFv` in hle.cpp), so the song never advances and the story stops on "The Star Festival had just begun". Next step: run the audio thread with DSP/AI interrupts and channel positions that advance (silent at first), then real mixing to SDL3 audio.

## ⏭ Milestone 5½: From power-on to the first level (blocked by audio)
- Code the game loads at run time (the HOME-menu module) runs through a built-in PowerPC interpreter (`runtime/interp.cpp`), checked against the translated code on 10,385 functions.
- Title → file select → new save (Mii/character icon, confirm) → the opening storybook. (Earlier notes said "opening level": screenshots showed it is the storybook intro, which then stalls waiting for its music; see Milestone 5.)
- Saves: `/dev/es` tells the game its save folder; `/tmp` exists like on a Wii.
- **MEM2 gets 16 MB more than a real Wii** (`G2_MEM2_EXTRA_MB`). With the exact amount, one memory pool ran 1.4 MB short when the world-map data loaded. Why it needs more here than on a console is not understood yet; worth checking against Dolphin one day.
- Threads now start with interrupts on, and the video frame waits for the main thread (frame pacing), so loading threads always get CPU time.

## Milestone 6: Controls for the ROG Xbox Ally X (done, see GUIDE.md for the button map)
- The Wii Remote + Nunchuk turn into the Xbox-style gamepad through SDL3:
  - Left stick → Nunchuk stick (move Mario)
  - A → jump, B / RT → spin, LT → crouch (Z)
  - Right stick → on-screen pointer (collect Star Bits), RB → recenter
  - Shake → X button
  - Optional: the Ally X's built-in gyro moves the pointer
- Goal: playable from the start of World 1.

## Milestone 7: Polish
- Launcher with settings (resolution, aspect ratio, controls), Windows installer, and fixes as you play through each world.

---
### Known simplifications (to revisit later)
- Low-memory boot values are best-known approximations of what a real Wii leaves.
- Floating-point rounding mode (FPSCR) is stored but not applied to host math.
- `stwcx.` always succeeds, which is fine for a single core.
- `sc` and `rfi` are stubs until the interrupt work in milestone 2.
