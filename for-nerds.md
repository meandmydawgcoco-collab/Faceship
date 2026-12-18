# For nerds: how Faceship and the Galaxy 2 recompilation actually work

This is the long version. [README.md](README.md) tells you how to use it. This file explains what happens inside, why it was built this way, what is approximate, and where the bodies are buried. It assumes you know roughly what a CPU register, a compiler and a shader are, and nothing about the Wii.

> Ground rule that shapes everything below: **no game content is ever in this repository.** Everything derived from the disc (translated code, the built exe, textures, saves, frames) is made on the user's machine by the user's own copy. The design choices that look odd ("why is the translator in the repo but not its output?") mostly come from that.

## Contents

1. [The big picture](#1-the-big-picture)
2. [Numbers](#2-numbers)
3. [The translator (`tools/recomp.py`)](#3-the-translator-toolsrecomppy)
4. [The pretend CPU (`runtime/ppc.h`)](#4-the-pretend-cpu-runtimeppch)
5. [Calls, jumps and code nobody translated](#5-calls-jumps-and-code-nobody-translated)
6. [HLE: functions we replace by hand](#6-hle-functions-we-replace-by-hand)
7. [Threads as fibers](#7-threads-as-fibers)
8. [Interrupts, timers and time itself](#8-interrupts-timers-and-time-itself)
9. [Hardware registers (MMIO)](#9-hardware-registers-mmio)
10. [IOS, the disc and saves](#10-ios-the-disc-and-saves)
11. [Graphics part 1: the command stream](#11-graphics-part-1-the-command-stream)
12. [Graphics part 2: the software renderer](#12-graphics-part-2-the-software-renderer)
13. [Graphics part 3: the OpenGL renderer](#13-graphics-part-3-the-opengl-renderer)
14. [Texture packs and dumping](#14-texture-packs-and-dumping)
15. [Sound: replacing the DSP](#15-sound-replacing-the-dsp)
16. [Controls: faking a Wii Remote at the KPAD level](#16-controls-faking-a-wii-remote-at-the-kpad-level)
17. [The PC menu, overlay and cheats](#17-the-pc-menu-overlay-and-cheats)
18. [Faceship, the builder](#18-faceship-the-builder)
19. [Keeping game content out of the repo](#19-keeping-game-content-out-of-the-repo)
20. [Testing and debugging tools](#20-testing-and-debugging-tools)
21. [Known inaccuracies and open problems](#21-known-inaccuracies-and-open-problems)
22. [Performance notes](#22-performance-notes)
23. [File-by-file map](#23-file-by-file-map)
24. [FAQ](#24-faq)

---

## 1. The big picture

```
 your disc (extracted by Dolphin)
 ├── sys/main.dol ───────► tools/recomp.py ──► generated/SB4E01/*.cpp   (≈128 files, ~85 MB of C++)
 │                          (+ symbol map from Garigari, CC0)             │
 │                                                                         ▼
 │                       runtime/*.cpp  (pretend Wii) ─────────► clang ──► galaxy2.exe
 │                                                                         │
 └── files/… (levels, textures, sound, text) ◄──── read at run time ──────┘
```

There are three families of approach to running console software elsewhere:

| Approach | What happens | Example |
|---|---|---|
| Emulation (interpreter / JIT) | Machine code is decoded **while the game runs**, every time (JIT: translated on the fly, cached). | Dolphin |
| Decompilation | People rewrite the game into human-readable source that compiles to a byte-identical binary. Years of work, matching-by-hand. | SMGCommunity's Petari (Galaxy 1) / Garigari (Galaxy 2) |
| **Static recompilation** (this) | A tool mechanically turns every instruction into equivalent C/C++ **once, ahead of time**. The output is unreadable but correct, and it is compiled by an ordinary compiler. | N64Recomp, XenonRecomp, this project |

Static recompilation gives you a native exe without reverse-engineering every function's meaning. The catch: the translated code still *thinks it is on a Wii*. It pokes Wii hardware registers, waits for Wii interrupts, sends commands to a Wii GPU, and talks to IOS. Most of the real work is the **runtime** that answers all of that convincingly.

We use the decompilation project only for its **symbol map** (where each function starts/ends, and its mangled name), released under CC0. No decompiled source is used. The map makes the translator's job (finding function boundaries) trivial and gives readable names in logs.

## 2. Numbers

| | |
|---|---|
| Target | *Super Mario Galaxy 2*, USA, SB4E01, revision 0 |
| `main.dol` | 7,546,080 bytes, SHA-1 `7d79810889824edd01c4ff02624713060a69818c` |
| Functions in the map | 50,417 |
| Instructions translated | 1,565,995 (0 unknown opcodes) |
| Generated C++ | 128 source files (400 functions each) + tables, ~85 MB |
| Hand-replaced functions (HLE) | 32 (`config/SB4E01/hle.txt`) |
| Runtime | ~9,300 lines of C++ in `runtime/` (+ translator ~600 lines of Python, Faceship ~300 lines) |
| Build | ~425 compile steps, ~280 MB build folder, 10–30 min first time |
| Output | one ~68 MB `galaxy2.exe` (static C++ runtime, SDL3 linked in) |
| Disc files mapped | 3,940 |

## 3. The translator (`tools/recomp.py`)

Plain Python, standard library only (that is deliberate, so Faceship only needs `python.exe`).

### 3.1 Loading
- **DOL parsing.** A DOL is the GameCube/Wii executable format: a 0x100-byte header with 7 text + 11 data section offsets/addresses/sizes, the BSS range and the entry point. No relocations: everything is loaded at fixed addresses (code here lives at 0x80004000–0x80643D20).
- **Version check.** The SHA-1 must match exactly. A different revision would mean every address in the symbol map is wrong, so there is no "close enough".
- **Function list** from `config/SB4E01/symbols.txt` / `splits.txt` (Garigari format): start address and size of every function.

### 3.2 One C++ function per game function
Each game function `0x8001ABCD` becomes `void f_8001ABCD(Ctx* c)`. Every instruction becomes one or a few C++ statements on the context `c`. Example (illustrative, not real game code):

```cpp
// lwz r3, 0x10(r31)
c->r[3] = R32((uint32_t)(c->r[31] + 0x00000010u));
// addi r4, r3, 1
c->r[4] = c->r[3] + 0x00000001u;
// cmpwi r4, 10 ; blt L_...
cmp_s(c, 0, (int32_t)c->r[4], 10);
if (c->cr & 0x80000000u) goto L_8001ABE0;
```

clang then optimises this. Constants fold, mask computations disappear, and short sequences on the same register are combined. Guest registers still live in the `Ctx` struct in memory, so it isn't as fast as hand-written code, but it is far faster than interpreting.

### 3.3 Control flow
- **Labels.** The translator pre-scans each function for branch targets and emits `L_xxxxxxxx:` labels only where needed.
- **Branches inside the function** become `goto`. **Backward branches** (loops) also check `g_irqPending` and call `irq_poll(c)`, so a busy-wait loop in the game can be interrupted like on real hardware. Without this the game spins forever waiting for a flag an interrupt handler would set.
- **Branches to another function** become a tail call: `{ f_target(c); return; }`.
- **`bl` (call)** sets `c->lr` and calls the target's C++ function directly. Return addresses are therefore not used for returning: `blr` is just `return;`. The C++ stack mirrors the guest call stack.
- **`bctr` / `bctrl` / `blrl`** (jumps through registers) go to `call_indirect`, see §5.
- **Jump tables.** For a function containing `bctr`, every word in the DOL's data sections that points into that function is treated as a possible `switch` target. The translator emits `switch (c->ctr) { case 0x...: goto L_...; ... default: call_indirect(...) }`. Collecting "every data word pointing into code" is crude but exhaustive: vtables and jump tables both show up, and false positives only cost an unused `case`.

### 3.4 The awkward bits
- **Condition register.** CR is kept as one 32-bit word with 8 four-bit fields, like the hardware. `cmp`, record-form (`.`) instructions and `crxor`/`cror` operate on it with masks. Separate bools would be faster, but this is simple and clang folds most of it.
- **XER** carry/overflow/summary-overflow live in separate fields (`xer_ca`, `xer_ov`, `xer_so`) because carry-chained arithmetic (`addc`/`adde`/`subfe`) is common in 64-bit math helpers.
- **Rotate-and-mask** (`rlwinm`, `rlwimi`, `rlwnm`) compute their masks at translation time (`mask32(mb, me)`), so they become a rotate plus a constant AND.
- **Paired singles.** The Wii's Broadway CPU can treat each FPR as two 32-bit floats (`ps0`, `ps1`) and do SIMD-ish math on both. Every `ps_*` op is translated. Floats are kept as `double` in `PS { double ps0, ps1; }` and rounded to single where the hardware would.
- **Quantised loads/stores** (`psq_l`, `psq_st`, `psq_lx`, ...). These load 8/16-bit integers (or floats), scale by 2^-n according to one of eight GQR registers, and produce one or two floats. They're used all over for compressed vertex/animation data. The GQR is read at run time, since the game changes them, and `psq_load` / `psq_store` helpers do the conversion.
- **Multi-entry compiler helpers.** `_savegpr_14` … `_savegpr_31` (and `restgpr`, `savefpr`, `restfpr`) are one routine with 18 entry points that fall through to each other. The translator emits **one C++ function per entry point** so each `bl _savegpr_25` has a real target.
- **Cache and sync instructions** (`dcbf`, `dcbst`, `icbi`, `sync`, `isync`, `eieio`) are no-ops or near-no-ops. `dcbz` / `dcbz_l` really zero a 32-byte block, because the game uses them as a fast memset (`dcbz_l` on the locked cache).
- **`mftb`** (time base) calls into the runtime, which derives it from the host clock minus time spent paused (§8).
- **`sc`** is only used as a barrier here, so it's a no-op. **`rfi`** is handled by the interrupt layer.

### 3.5 Output
- `generated/SB4E01/recomp_NNN.cpp`: 400 functions per file. Small enough for parallel builds and for clang's optimiser to not choke, large enough to keep link time sane.
- `func_table.cpp`: a sorted `{addr, fn}` array of every function (binary-searched by `call_indirect`).
- `hle_glue.cpp`: wires the functions named in `hle.txt` to the hand-written versions, and records their addresses in `g_hleAddrs[]`.

The output is deterministic for a given `main.dol`, so a rebuild with unchanged inputs recompiles nothing.

## 4. The pretend CPU (`runtime/ppc.h`)

```cpp
struct Ctx {
    uint32_t r[32];      // GPRs
    PS       f[32];      // FPRs / paired singles (two doubles each)
    uint32_t cr, lr, ctr;
    uint32_t xer_so, xer_ov, xer_ca, xer_bc;
    uint32_t fpscr, msr;
    uint32_t gqr[8];     // quantisation registers
    uint32_t sr[16];
    uint32_t spr[1024];  // everything else (HID0, WPAR, DMA ...)
};
```

### Memory
- **One 512 MB host block (`g_phys`) indexed by physical address.** The Wii's MEM1 (24 MB at physical 0) and MEM2 (64 MB at physical 0x10000000) both fit in it.
- **Virtual-to-physical is a mask.** The game uses the cached mirror 0x80000000 / 0x90000000 and the uncached mirror 0xC0000000 / 0xD0000000. All four map to physical via `ea & 0x1FFFFFFF`. No page tables: the game's BATs are set up once at boot and never change in a way that matters.
- **The locked L1 cache at 0xE0000000** (16 KB scratchpad, used with `dcbz_l` and the locked-cache DMA) has its own array.
- **Byte order.** Every load/store byte-swaps, because the Wii is big-endian and x86 is little-endian. `R32(ea)` is `bswap32(*(uint32_t*)M(ea))`. This is the single most-executed piece of code in the program. It is one `movbe` or `mov`+`bswap` on x86, so it is cheap.
- **Hardware registers.** Accesses to 0xCC000000–0xCDFFFFFF are redirected to `mmio.cpp`. The check is an `UNLIKELY` branch on the top address bits, so normal memory accesses pay almost nothing.

### Floating point
- Single-precision ops are computed in double and rounded with `(double)(float)x`. That matches the hardware for basic arithmetic.
- **Fused multiply-add rounding may not be bit-exact.** The Broadway CPU has its own rounding quirks for single-precision `fmadds` and friends; we compute in double and round to single. Results can differ in the last bit. So far nothing visible depends on it.
- **FPSCR rounding mode is stored but not applied** to host math. The game seems to always use round-to-nearest.
- **`frsqrte` / `fres`** (estimate instructions) return the exact `1/sqrt(x)` and `1/x` instead of the hardware's lower-precision lookup-table estimate. If something ever depends on the exact estimate bits, this is the first place to look.

## 5. Calls, jumps and code nobody translated

`call_indirect(c, target)`:
1. Binary-search `g_funcTable` for `target`. If found, call it. This covers virtual calls, function pointers, callbacks and `bctr` jumps that left the function.
2. Otherwise hand it to the **interpreter** (`runtime/interp.cpp`).

**Why an interpreter at all?** Some code doesn't exist in `main.dol`. The game loads **relocatable modules** (`.rso`) at run time, most importantly the HOME-button menu (`HomeButtonMenuWrapperRSO.rso`). The game's own RSO linker copies it into a heap and patches its relocations, then calls into it through pointers. That code lands at an address that only exists while the game runs, so it can't be translated ahead of time without hard-coding where the heap puts it.

The interpreter is a straightforward decode-and-execute loop. Each instruction uses **the same helpers from `ppc.h`** that the translated C++ uses, so both paths behave identically:
- a `bl` to a translated function calls the C++;
- a `bl` to something unknown recurses into the interpreter;
- `blr` returns.

**Checking the two agree:** `galaxy2.exe --interp-selftest main.dol` runs 10,385 translated functions both ways on synthetic inputs and compares registers and memory. HLE'd functions are skipped (they are *supposed* to differ). One known mismatch, `MarioAccess::addVelocity` at 0x803EF2C0, predates the recent work and hasn't been chased down yet.

## 6. HLE: functions we replace by hand

"High-level emulation" means: instead of emulating the hardware a function talks to, replace **the function itself** with a PC version. Listed in `config/SB4E01/hle.txt`, implemented in `runtime/*.cpp` with the `HLE(name)` macro.

| Group | Functions | Why |
|---|---|---|
| IOS IPC | `IOS_Open/Close/Read/Write/Seek/Ioctl/Ioctlv` (+ `Async`), `IOS_IoctlvReboot` | Emulating the ARM coprocessor and its mailbox would be a whole second emulator. Answering at the API is simple and exact (§10). |
| Thread context | `OSSaveContext`, `OSLoadContext`, `OSInitContext` | These save/restore CPU registers *and the stack pointer* in assembly. With fibers we have to switch host stacks too (§7). |
| Interrupts | `OSDisableInterrupts`, `OSEnableInterrupts`, `OSRestoreInterrupts` | The points where pending events get delivered (§8). |
| Controllers | `WPADInit`, `WPADGetStatus`, `WPADProbe`, `WPADGetInfoAsync`, `KPADReadEx` | Faking the Wii Remote at the library level instead of emulating Bluetooth HID (§16). |
| Sound | `__OSInitAudioSystem`, `JASDsp::boot`, the DSP command function, `JASAudioThread::run` | The DSP program is replaced by C++ (§15). |
| Misc | `__write_console` (OSReport output → stderr), `GXPeekZ` | Debug text; reading the depth buffer back from the GPU. |

The calling convention follows the PowerPC EABI: arguments in `r3`–`r10` and `f1`–`f8`, the result in `r3`/`f1`.

## 7. Threads as fibers

The Wii OS has preemptive-looking threads, but there is only one CPU core. Switching happens:
- when a thread blocks (waits on a message queue or mutex, or sleeps);
- or from an interrupt handler (`OSLoadContext` into another thread's saved context).

The game's **own scheduler** (translated code) still makes every scheduling decision. We only change *how* a switch happens:
- Each game thread gets a **host fiber** (`CreateFiberEx` on Windows, `ucontext` elsewhere) with its own big C++ stack.
- When the scheduler calls `OSLoadContext(ctx)` for a thread, we save the current registers into the outgoing context, look up the fiber owning `ctx`, and `SwitchToFiber`. The incoming fiber resumes inside *its* call to `OSLoadContext` and returns as if the hardware had restored it.
- `OSSaveContext` just records which fiber a context belongs to and returns 0 ("saved"). A later `OSLoadContext` of that context resumes the fiber exactly where it switched away, which the game's scheduler treats as equivalent to restoring the registers.

Why fibers and not OS threads? Determinism and no locking. Only one game thread runs at a time on one host thread, exactly like on the Wii, so the translated code needs no atomics and there are no races in game state. 12 game threads run in a typical session.

Things that do run on real host threads: the GPU renderer's draw and present threads, the audio device callback, the software renderer's raster helpers, the hang watchdog. None of them touch game memory except through explicit hand-offs (the FIFO copy, the audio buffer).

## 8. Interrupts, timers and time itself

`runtime/events.cpp` + `runtime/timers.cpp`.

### Delivering interrupts
- Hardware events (video retrace, decrementer/alarm, disc transfer done, audio DMA needs data, GPU token / draw-done) are **queued** with a flag `g_irqPending`.
- They are delivered at the moments a real CPU could take them: when the game re-enables interrupts (`OSEnableInterrupts` / `OSRestoreInterrupts`), and at **loop back-edges** in translated code (§3.3).
- **Delivery.** Each queued event is a C++ callback that does what the game's interrupt handler for that device would see: it sets the cause bits and calls the game's registered handler (for example the retrace or alarm callbacks). It runs with interrupts marked off (`MSR.EE` cleared), on a saved copy of the interrupted registers, which are restored afterwards.
- **No thread switch mid-handler.** While handlers run, the game's own reschedule-disable counter is raised, so threads woken by the interrupt only take over once it has finished, exactly as on the Wii.

### Clocks
- **Time base / decrementer** run at the Wii's bus clock / 4 (60.75 MHz), derived from the host's steady clock.
- **The video interrupt** fires every 1/60 s (NTSC 60 Hz). Its period is `frame_len()`, which takes the *Game speed* setting (50–200 %) into account.
- **Pausing** (PC menu, window in background):
  - the deadlines for the next retrace and decrementer are shifted forward;
  - the paused time is added to `g_pausedNs`;
  - `mftb` subtracts `g_pausedNs`.

  So from the game's point of view time simply stopped: no catch-up burst, no timer storm, no watchdog trip when you close the menu.

### Frame pacing
On a Wii the main thread finishes a frame early and then waits for the retrace. Lower-priority threads (resource loading, sound streaming) run in that gap. On a fast PC the frame may finish *very* early, so it waits a long time, which is fine. But if the main thread is runnable when the retrace fires, the loaders can starve.

`pacing_hold()` keeps the main thread from running ahead of the retrace, so background threads get their slice like on hardware. You can toggle it in *Debug → Frame pacing* or with `G2_NO_PACING=1`; turning it off makes level loads noticeably slower.

### Watchdog
If no video frame has completed for 5 seconds, a host thread prints which game thread is running and where every thread is blocked. It's the single most useful hang-debugging tool. It is suspended while the game is paused.

## 9. Hardware registers (MMIO)

`runtime/mmio.cpp`. By default each register is a plain memory cell that remembers the last write. Specific blocks get behaviour (the table is a summary; see the file for exact registers):

| Block | Address | What we fake |
|---|---|---|
| VI (video) | 0xCC002000 | Beam position that moves with time, retrace interrupt enables, framebuffer address (that's how we know which XFB to show) |
| PI (processor interface) | 0xCC003000 | Interrupt cause/mask, the GX FIFO base/end/write pointer, reset |
| MI (memory) | 0xCC004000 | Protection registers (ignored) |
| DSP | 0xCC005000 | Control/status bits the game polls (mailbox traffic itself is HLE'd, §15) |
| EXI | 0xCD006800 | Three channels (memory card slots, RTC/SRAM): transfers complete at once and raise their status bits. The very first boot test sat forever in `EXISync` until this was answered. |
| AI (audio) | 0xCD006C00 | Sample counter, DMA start/length; drives §15 |
| Write-gather pipe | 0xCC008000 | Every write is a GPU command byte (§11) |

## 10. IOS, the disc and saves

### IOS (`runtime/ios.cpp`)
The Wii's ARM coprocessor runs an OS called IOS that owns the disc drive, NAND flash, USB/Bluetooth and so on. Games talk to it with file-like calls on device paths. With IPC HLE'd, each open path maps to a C++ device handler:
- the disc drive;
- `/dev/fs` and NAND file paths, including `/shared2/…` (system settings);
- `/dev/stm/immediate` and `/dev/stm/eventhook` (power/reset button);
- `/dev/usb/oh1/57e/305` (the Bluetooth dongle, just enough for the game's Bluetooth stack to start; the Remote itself is faked higher up, §16);
- `/dev/es` (title/ticket queries).

Async variants complete immediately and queue the completion interrupt, so the game's callback/message-queue path still runs normally.

### Disc (`runtime/disc.cpp`)
- The game reads the disc **by byte offset** ("read 0x8000 bytes at 0x1234_5600"), not by name.
- `sys/fst.bin` (the disc's file system table) lists every file's offset and size, so we build an interval map of the 3,940 files. A read is served from the matching file in `files/`, plus `sys/` for the boot area, `main.dol`, `apploader.img` and `bi2.bin`.
- No disc image is ever rebuilt, so Dolphin's "Extract Entire Disc" output works as is.
- Reads are instant. The game was written for a slow drive, so it never complains about data arriving too fast. Some of its loading code assumes completion happens *later* than the request, which is why completion is still delivered as an interrupt instead of inline.

### Saves (`runtime/nand.cpp`)
- **Where:** NAND paths map to `%LOCALAPPDATA%\Galaxy2Recomp\nand\…` (override with `G2_NAND_DIR`). The save is `/title/00010000/53423445/data/…` (`53423445` = "SB4E").
- **What works:** create, read, write, rename, delete, folder listing and file stats are implemented.
- **SYSCONF** (system settings) is rewritten at every start: 16:9 on (or off with `G2_ASPECT=4:3`), English, 60 Hz, progressive scan, stereo. The game's widescreen mode is real. It changes the projection and HUD layout itself, which is why widescreen looks right without any hacks.
- **Known issue: the save date shows 01/01/2000.** The clock value the game uses for the save timestamp doesn't yet reflect the PC's date; the cause hasn't been tracked down.

## 11. Graphics part 1: the command stream

The Wii GPU ("Flipper"/"Hollywood", the GX API) is fed a byte stream through the write-gather pipe at 0xCC008000. `runtime/gx_fifo.cpp` parses it:

| Opcode | Meaning |
|---|---|
| `0x08` | CP register load (vertex formats and array pointers) |
| `0x10` | XF load (transform unit: matrices, lights, texgen) |
| `0x20`–`0x38` | Indexed XF loads (matrices from main memory) |
| `0x40` | Call display list (a pre-built command buffer in memory) |
| `0x61` | BP load (pixel pipeline: TEV, textures, blending, Z, EFB copies) |
| `0x80`–`0xBF` | Draw (quads/triangles/strips/fans/lines/points) with a vertex count |

To know where each draw ends, you must know the vertex size. That comes from the current vertex descriptor (VCD) and attribute format (VAT), so the parser tracks that state.

**Tokens and draw-done** (BP `0x45`/`0x48`) raise the GPU interrupts the game waits on. Getting the timing of these right matters: the game's frame loop blocks on "draw done" before it swaps buffers.

**Recorded display lists ("not linked" mode).** The game sometimes points the FIFO at a memory buffer *without* the GPU attached, to record a display list for later. The bytes must be stored, not drawn. Drawing them caused garbage geometry early on.

## 12. Graphics part 2: the software renderer

`runtime/gx_render.cpp` (+ `gx_texture.cpp`, `raster_pool.cpp`). This was written first because it is easy to check against expectations, and it still does **all vertex work** for the GPU path too.

| Stage | What's implemented |
|---|---|
| Vertex decode | Direct and indexed (from arrays) attributes; 8/16-bit/float formats with fractional bits |
| Transform | Position/normal matrices from XF memory, indexed matrices, projection (perspective and ortho) |
| Lighting | 8 lights, ambient/material from register or vertex colour, diffuse modes, spot and distance attenuation |
| Texgen | Texture coordinate generation with texture matrices, plus "post" (dual) texture transforms; normal/binormal sources |
| Raster | Edge functions, perspective-correct interpolation, top-left fill rule, scissor, culling (with the Wii's front-face convention) |
| Textures | All 11 formats (I4, I8, IA4, IA8, RGB565, RGB5A3, RGBA8, C4, C8, C14X2, CMPR/DXT1), palettes (TLUT), wrap/mirror/clamp, LOD bias |
| TEV | Up to 16 stages, constant colours, swap tables, bias/scale/clamp, compare modes, alpha test, Z-textures |
| Output | Z buffer with the game's compare modes, blending, logic ops, EFB → XFB copy in Y'CbCr 4:2:2, copy filters and gamma |

Big triangles are split into horizontal bands and rasterised by helper threads (`G2_RENDER_THREADS`). It's correct but slow, roughly 30–60 fps at 1× on the menus. `galaxy2.exe --gx-selftest` renders 14 synthetic scenes and checks them.

## 13. Graphics part 3: the OpenGL renderer

`runtime/gx_gpu.cpp`, OpenGL 3.3 core, the default.

### The split
The CPU still decodes, transforms and lights vertices exactly like the software renderer. That keeps both renderers' geometry identical, and the Wii's lighting model maps awkwardly onto a fixed vertex shader. The GPU does what's expensive: filling pixels.

### The TEV as one shader
Rather than generating a shader per TEV configuration (Dolphin's classic approach, with a shader cache), one **über-shader** reads the TEV state from uniforms (`uStage[16]`, `uReg`, `uKonst`, `uSwap` …) and loops over stages. Branches are uniform per draw, so modern GPUs handle it well, and there is **zero shader compilation stutter**. The cost is somewhat higher per-pixel ALU, which is irrelevant at these resolutions on any recent GPU. TEV compare modes, constant alpha, swap tables and the 11-bit signed intermediate clamping (`-1024..1023`) are all in the shader.

### EFB and XFB
- **EFB:** the Wii's "embedded framebuffer" is 640×528. We render into an FBO that is 640×528 × *scale*. The automatic scale comes from your screen: 1080p → 2×, 1440p → 3×, 4K → 5×; the menu and `G2_SCALE` go up to 8×.
- **EFB copies:** the game copies the EFB to textures for effects (bloom, the storybook page reveal, reflections) and to the XFB for display. Copies **stay on the GPU** in the format the game asked for (RGBA8, RGB565, I8, Z24 …). A texture lookup at the copy's address finds the GPU copy instead of reading main memory.
- **XFB copies** to the TV buffer are shown directly; there is no YUV round-trip on the GPU path.

### Z-textures and front faces
The game resets the depth buffer every frame by drawing a full-screen quad with a **Z-texture** (TEV writes depth from a texture). Until that was implemented on the GPU path, 3D worlds didn't appear at all, only HUD and menus.

The Wii's front-face winding is opposite to OpenGL's default, and getting it wrong culled every level's geometry.

### Batching
A Galaxy frame issues ~23,000 GX draws, many tiny. Consecutive draws with identical state are merged, which gives about **130 OpenGL draw calls per frame**.

### Threads
- The **game thread** produces batches.
- A **draw thread** owns the GL context and executes them ("dual core", like Dolphin).
- A **present thread** shows finished pictures with V-Sync independent of the game.
- **Vertex helper threads** (3 by default, `G2_VTX_THREADS=<n>`, 0 = off) do the per-vertex maths. The game waits for "draw done" every frame, so all of the draw thread's work adds to the frame time; on the Faceship hub that was ~90,000 vertices in ~14,000 tiny draws, about 9 ms of one core. Each draw now becomes a job: its vertex bytes, its vertex-format and transform plans (worked out once per draw, not per vertex) and a copy of the XF state (shared until the game changes it) go to the helpers, which write straight into the draw's place in the batch. A batch waits for its jobs before it goes to OpenGL. `G2_VTX_CHECK=1` works every vertex out the old way too and reports any difference (none: bit-identical). Faceship hub: ~45–55 fps → 60.

The PC menu overlay is composited by the present thread, so it stays responsive while the game is paused.

### Not implemented yet
- Fog.
- Indirect textures (the Wii's "bump"/distortion stage: heat haze, water ripples, some portal effects). Those surfaces currently look flat.
- A few known glitches: Peach's eyes in one cutscene, one see-through crystal drawn white, and storybook brush-reveal smears on some pages.

## 14. Texture packs and dumping

- **Hash.** Textures are hashed with XXH64 (the hash Dolphin uses) and named in Dolphin's style, `tex1_<w>x<h>_<hash>_<fmt>.png`, aiming for Dolphin-pack compatibility. Full compatibility with every existing Dolphin SB4E01 pack (paletted textures in particular) hasn't been verified against a real pack, since we don't download packs.
- **Loading.** At start, `textures/` (or `G2_TEXTURE_DIR`) is scanned recursively for `.png` files into a name → path map. A matching texture is loaded with SDL's PNG loader on first use and uploaded at its own resolution, so a 4× pack texture is drawn at 4× detail. Separate mip-level files are not used.
- **Turning a pack off.** `G2_NO_TEXTURE_PACK=1` or the menu toggle skips the scan.
- **Dumping.** `G2_DUMP_TEXTURES=1` writes every distinct texture the game decodes to `textures_dump/SB4E01/` with the matching names. These are the game's own art, so they must never be shared.

## 15. Sound: replacing the DSP

`runtime/audio.cpp`, `runtime/audio_out.cpp`.

### How Galaxy 2 makes sound on a Wii
- The game's audio engine (**JAudio2**, translated code on the CPU) handles sequencing, the music engine and sound-effect logic. Each audio frame it writes a list of **voice blocks** (0x180 bytes each) into main memory: sample address, format, pitch, per-speaker volumes, loop points, filter and reverb sends.
- The **DSP** (a separate audio processor running a small Nintendo microcode, one of the "Zelda-family" ucodes) reads the voice blocks, decodes the samples (4-bit ADPCM with per-block predictor/scale, PCM8, PCM16, plus streamed music), resamples them to the output rate with pitch, applies volume ramps and filters, mixes in reverb, and writes stereo output 80 samples (one "sub-frame") at a time.
- The **AI** (audio interface) DMA-streams that buffer to the DAC at ~32 kHz, and interrupts the CPU when it needs the next block.

### What we do
- **The DSP microcode is rewritten in C++.** The behaviour follows the public description of this ucode family in Dolphin's DSP HLE. All voice types the game uses are covered: ADPCM, PCM8/16, streamed music, resampling, ramps, filters, reverb.
- **The DSP boot and mailbox handshakes are HLE'd.** `JASDsp::boot` and the command function return what the game expects.
- **The AI is a host-timed producer.** On every AI DMA, the mixed block goes to an SDL3 audio stream and the AI interrupt fires on schedule. Rate: **32,028 Hz** (the Wii's actual "32 kHz" is slightly off nominal).
- **Queue control.** `audio_out_push` keeps at most ~120 ms queued; blocks beyond that are dropped instead of building latency. With `G2_AUDIO_DEBUG=1` the log reports the queue level and drops every 200 blocks.
- **Device fallback.** If the default playback device fails to open, every other device is tried. The chosen one is logged (`[audio] speakers: …`), and after 5 s of real output the log confirms it.
- **The override.** `--audio` / `G2_FORCE_AUDIO=1` / *Sound → Always play sound* ignores `G2_MUTE`, the menu mute and the volume slider, and forces gain 1.0. It exists because "I hear nothing" has many possible causes, and this removes all of ours from the list.
- **Recording.** `G2_AUDIO_DUMP=x.wav` writes the exact mixed output; the header is rewritten about once a second so a killed process still leaves a valid file. `G2_MUTE=1` keeps the whole audio path running but opens no device, which is useful in headless tests.

## 16. Controls: faking a Wii Remote at the KPAD level

`runtime/wpad.cpp`, `input.cpp`, `window.cpp`.

- **The layer we fake.** Emulating Bluetooth HID plus the Wii Remote's IR camera/accelerometer reports would be huge. The game reads controllers through Nintendo's **KPAD** library, which delivers a processed `KPADStatus` (0xF0 bytes): buttons, pointer position (−1..1), accelerometer in g, and the Nunchuk stick/accelerometer. `KPADReadEx` is HLE'd to fill that struct from the PC controls. `WPADProbe` / `WPADGetStatus` say "Remote on channel 0, Nunchuk attached, battery full".
- **Pointer.** The right stick moves a persistent pointer. It stays where you leave it, unlike a real IR pointer that follows your hand. Touch and mouse set it absolutely. `dpd_valid_fg` reports "pointing at the screen" so the game shows the cursor. (Gyro aiming is on the roadmap, not implemented.)
- **Shake / spin.** Each press produces a 10-frame burst of large, alternating Remote accelerations (about ±2.6 g), and holding the button repeats a burst every ~half second, like shaking repeatedly. At rest the Remote reports −1 g on Y: held still, pointing at the TV.
- **Mapping.** SDL3 gamepad API, so any XInput/DirectInput pad works; the Ally X is just an Xbox pad here. Keyboard mappings are in `window.cpp`.
- **Scripted and live input** (`G2_INPUT_SCRIPT`, `G2_INPUT_LIVE`, `G2_INPUT_LIVE_STEP`) inject the same struct for automated tests (§20).

## 17. The PC menu, overlay and cheats

`runtime/menu.cpp` (~1,100 lines), plus hooks in `window.cpp`, `gx_gpu.cpp`, `timers.cpp`, `wpad.cpp`.

### Opening and pausing
- The combo is **L3 + R3** because the game doesn't use the sticks' clicks: R3 is Wii "2" on our map, but it is masked from the game while L3 is held. F1/Esc work too.
- While the menu is open:
  - game input is blanked;
  - `timers_pause(true)` freezes game time (§8);
  - the game thread sits in `pause_loop`, which keeps pumping window events, menu input, live test commands and the overlay, and asks the present thread to redraw.

### Drawing
- **The canvas.** The UI is drawn on the CPU into a premultiplied-RGBA canvas: rounded rectangles, gradients, circles, badges. Text uses GDI (Segoe UI), so there are no font files.
- **The upload.** The canvas becomes a GL texture, blended over the game picture with `ONE, ONE_MINUS_SRC_ALPHA`.
- **Cost.** It's only redrawn when something changes, so the overlay is effectively free when idle.
- **No game art.** Everything is our own drawing, so the menu contains no game content.

### Settings
- **Where they live:** `galaxy2_settings.ini` next to the exe.
- **Start-up settings:** these are applied by setting `G2_*` environment variables before the rest of the runtime starts, but only if you didn't set them yourself. Environment variables win over the file.
- **RESTART settings:** `restart_program()` clears the environment variables that came from the settings file (so the new values are read fresh), then re-launches the exe with `CreateProcessW(GetCommandLineW())`.

### Built-in cheats
These call the game's own functions with the game's own calling convention, from the game thread at a safe point each frame (`menu_game_tick`, called from the KPAD read):

| Cheat | How |
|---|---|
| Infinite health | `getPlayerLife`; if below max, `incPlayerLife(max − life)` |
| Infinite lives | `getPlayerLeft` → `addPlayerLeft(99 − n)` |
| Moon jump | while A is held and `isOnGroundPlayer` is false: read `MarioAccess::getVelocity`, project it on Mario's up vector (`getPlayerUpVec`; gravity in Galaxy points anywhere) and `addVelocity` whatever is missing to keep 14 units/frame away from the planet |
| +100 Star Bits / +10 lives | `addStarPiece(100)` / `addPlayerLeft(10)` |
| Lift Mario / save & return position | `getPlayerPos` / `setPlayerPos` (+ up vector) |

Calling game functions rather than poking memory means the game's own bookkeeping (HUD counters, sounds) stays consistent.

### Gecko codes
- **Where:** `cheats/SB4E01.txt` (or `.ini` `[Gecko]` sections, the Dolphin format).
- **Supported:**

  | Type | What it does |
  |---|---|
  | `00`/`02`/`04` | 8/16/32-bit writes |
  | `06` | string write |
  | `20`–`2E` | conditionals (`if equal`, `not equal`, `greater`, `less`, masked) |
  | `40`/`42`/`48`/`4A` | base address / pointer |
  | `E0`/`E2` | end-if / terminator |

  They run once per frame.
- **Refused:** codes that write into the code range 0x80004000–0x80643D20, or use `C2` (insert assembly). The instructions they'd patch no longer exist as PowerPC: they are compiled x86. Such codes are listed greyed out with the reason.
- **Supporting them later:** it's possible in principle, by routing patched functions to the interpreter, but it isn't done.

## 18. Faceship, the builder

`faceship/faceship.cpp`, about 300 lines, Win32 only. Built with `clang++ -O2 -static … -lole32 -lshell32 -lbcrypt -luuid -ladvapi32`, so `Faceship.exe` has no DLL dependencies beyond Windows.

1. **Self-check.** Refuses to run unless `tools/recomp.py` and `CMakeLists.txt` sit next to it. Faceship is a driver for the source tree it ships with, not a self-contained compiler.
2. **Folder picker.** `IFileOpenDialog` with `FOS_PICKFOLDERS`, the modern Explorer picker, or a path on the command line. It finds `main.dol` under several layouts: `sys/`, the root, `DATA/sys/` (some extractors), or one folder down.
3. **Verification.** Reads the game ID from `boot.bin` and hashes `main.dol` with BCrypt SHA-1. The ID gives a friendly message for PAL/JP discs; the hash is authoritative.
4. **Tools.**
   - **Finding them:** it re-reads `PATH` from the registry (HKLM + HKCU), so tools installed seconds ago are found without restarting. It adds winget's `Links` and `Packages\*` folders, since winget's portable installs like llvm-mingw and Ninja often aren't on PATH, plus common install locations.
   - **The python.exe trap:** it skips `WindowsApps`, because Windows has a fake `python.exe` there that opens the Microsoft Store.
   - **Installing:** missing tools are installed with `winget install --id … -e --source winget --accept-package-agreements --accept-source-agreements`, after asking. Saying Y is accepting those licences.
5. **Translate:** `python tools/recomp.py <dol> generated/SB4E01`.
6. **Configure:**

   ```
   cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
         -DCMAKE_CXX_COMPILER=<clang++> -DCMAKE_C_COMPILER=<clang>
         -DCMAKE_MAKE_PROGRAM=<ninja>
   ```

   CMake's FetchContent clones **SDL3** from GitHub during this step, which is why Git and the internet are needed.
7. **Build:** `ninja -C build galaxy2`. The generated files are compiled at `-O1`, because they're huge and simple and `-O2` costs a lot more time for little gain. The runtime is compiled at `-O2`.
8. **Install:** copies `galaxy2.exe` next to `main.dol` and writes `Play Galaxy 2.bat` (`galaxy2.exe --audio 2> galaxy2.log`).
9. **Log:** everything is mirrored to `faceship.log`. Errors stop with a plain-English "Problem:" line.

**Options:** `--yes` (answer yes to everything, for unattended runs), `--no-start`.

**Why not ship a pre-built `galaxy2.exe`?** Because it would contain the translated game, which is the game's code in another form. Building locally from the user's own disc is the only clean way.

**Why not make Faceship compile everything itself (no CMake/clang)?** Shipping a C++ compiler inside Faceship would mean a ~300 MB download and licence bookkeeping. Using winget keeps the download at 1.8 MB, and the tools stay updatable.

## 19. Keeping game content out of the repo

- `.gitignore` excludes `generated/`, `build/`, `dist/`, logs, textures, dumps, screenshots and cheats.
- `tools/make_faceship_zip.py` builds the release zip **only from `git ls-files`**, plus `Faceship.exe`. It refuses to build if any tracked file has a game-data extension (`.dol .bin .iso .wbfs .rvz .arc .szs .brstm .bcsv .bmd .bdl .tpl .bti .bmp .png .wav .sav`) or lives under a build-output folder.
- **Self-test images.** `--gx-selftest` writes reference BMPs (`gx_selftest*.bmp`) that are synthetic test patterns generated by our own code. They contain no game data, but are now also kept out of the zip by the extension rule.
- **Symbol map.** The map in `config/` is Garigari's CC0 data: names and addresses, no code.
- **History scrub.** Before the first push, the history was rewritten to remove a build log that contained a local user path.

## 20. Testing and debugging tools

| Tool | What it does |
|---|---|
| `--gx-selftest` | 14 synthetic render checks (formats, TEV, lighting, blending) |
| `--interp-selftest main.dol` | Translated vs interpreted, 10,385 functions |
| `G2_INPUT_SCRIPT` | Frame-indexed button presses / pointer positions |
| `G2_INPUT_LIVE=file` + `G2_INPUT_LIVE_STEP=1` | Steer a running game by appending lines; the game pauses when commands run out, so a script (or an AI agent) can look at the picture and decide the next move |
| `!menu open/up/down/a/b/lb/rb…` | The same for the PC menu, even while paused |
| `G2_LIVE_SHOT=shot.bmp` | Keeps saving the current picture (+ `shot.bmp_menu.bmp` with the overlay) |
| `G2_SHOT_RANGE=a-b,…` | Numbered frame dumps in ranges |
| `G2_GX_LOG_FRAME=n`, `G2_GX_DUMP_AT=…`, `G2_LOG_AT=n` | Describe every draw / EFB copy of one picture, dump the EFB between draws |
| `G2_WATCH=addr:size` | Print a memory value whenever it changes |
| `G2_TRACE_ONCE` / `G2_TRACE_FAILS` | Trace functions listed in `config/SB4E01/trace.txt` |
| `G2_DUMP_THREADS=1` | Every 5 s, what each game thread is blocked on |
| `G2_LOG_DISC`, `G2_LOG_MMIO`, `G2_LOG_GX` | File reads, register accesses, unknown GPU commands |
| `G2_GPU_STATS=1` | FIFO/draw/copy timings and pictures per second |
| `G2_AUDIO_LOG`, `G2_AUDIO_DEBUG`, `G2_AUDIO_DUMP` | Voices, queue health, WAV capture |
| `G2_NO_WINDOW=1`, `G2_MUTE=1` | Headless runs |
| `G2_MEM2_EXTRA_MB=n` | Extra MEM2 (default 16) |

The playtesting during development was done headless: an agent appended inputs to the live file, read `shot.bmp` and logs, and iterated. Hence the slightly unusual "pause when out of commands" feature.

## 21. Known inaccuracies and open problems

| Area | Issue | Notes |
|---|---|---|
| Memory | Needs **16 MB extra MEM2** | With the exact 64 MB, a heap ran ~1.4 MB short when the world map loaded. Likely cause: something we allocate or report differently (an IOS/heap size value in low memory, or a pool sized from a register we answer wrongly). Not understood yet. |
| CPU | `fmadds` single-rounding, `fres`/`frsqrte` estimates, FPSCR rounding mode | Last-bit differences; nothing visible yet |
| CPU | `stwcx.` always succeeds | Fine on one core |
| Interp | One mismatch in `MarioAccess::addVelocity` | Pre-existing; to investigate |
| Boot | Low-memory globals are best-known approximations of what the system menu/apploader leave | |
| GPU | No fog, no indirect textures | Visible on some water/heat/portal effects |
| GPU | Peach's eyes in a cutscene, one white crystal, storybook brush smears | |
| Saves | Date shows 01/01/2000 | RTC hand-off |
| Coverage | Only the first galaxies are tested | Later worlds may hit unimplemented paths: new GPU state, new IOS calls, new DSP voice features |
| Cheats | Code-patching Gecko codes (`C2`, writes into text) can't work | Would need routing patched functions to the interpreter |
| Version | Only USA rev 0 | Other versions need their own symbol map and fixes |

## 22. Performance notes

Measured on a ROG Xbox Ally X (Ryzen Z2 Extreme, Radeon 890M iGPU):

| Scene | 2× (≈1080p) | 5× (≈4K) |
|---|---|---|
| Menus / title | 60 | 60 |
| Starship hub | ~56 | ~28–30 |

- **Where time goes.** At high scale the iGPU's fill rate is the limit (the EFB is 3200×2640 at 5×, plus EFB copies at the same scale). At low scale it's the CPU-side vertex transform on the game thread.
- **Ideas not done yet:**
  - move vertex transform and lighting into a vertex shader, now that the TEV is on the GPU;
  - scale EFB copies used only for blur/bloom at a lower resolution than the main EFB;
  - persistent mapped buffers for the batch upload.

## 23. File-by-file map

| File | Role |
|---|---|
| `tools/recomp.py` | PowerPC → C++ translator |
| `tools/symbolize.py` | Turns addresses in logs into function names |
| `tools/dev_run.py` | Developer run helper |
| `tools/make_faceship_zip.py` | Builds `Faceship.exe` and the release zip, with the game-data guard |
| `tools/mingw-cross.cmake` | Cross-compiling from Linux with mingw |
| `faceship/faceship.cpp` | The one-click builder |
| `config/SB4E01/symbols.txt`, `splits.txt` | Garigari's symbol map (CC0) |
| `config/SB4E01/hle.txt` | Which functions are replaced |
| `config/SB4E01/runtime_symbols.txt`, `trace.txt` | Names the runtime needs, trace list |
| `runtime/ppc.h` | CPU context, memory helpers, instruction helpers |
| `runtime/runtime.cpp` | `call_indirect`, `mftb`, misc CPU-side helpers |
| `runtime/interp.cpp`, `interp_selftest.cpp` | Interpreter for run-time-loaded code, and its cross-check |
| `runtime/boot.cpp` | Low-memory globals, start-up |
| `runtime/main.cpp` | Argument parsing, finding `main.dol`, `--audio`, self-tests |
| `runtime/hle.cpp` | Misc HLE functions |
| `runtime/threads.cpp`, `fiber.cpp` | Game threads on fibers |
| `runtime/events.cpp`, `timers.cpp` | Interrupts, clocks, pacing, pause, watchdog, screenshots |
| `runtime/mmio.cpp` | Hardware registers |
| `runtime/ios.cpp`, `disc.cpp`, `nand.cpp` | IOS devices, virtual disc, saves |
| `runtime/gx_fifo.cpp` | GPU command stream |
| `runtime/gx_render.cpp`, `gx_texture.cpp`, `raster_pool.cpp` | Software renderer, texture decoding |
| `runtime/gx_gpu.cpp` | OpenGL renderer, texture packs, overlay compositing |
| `runtime/audio.cpp`, `audio_out.cpp` | DSP replacement, SDL output |
| `runtime/wpad.cpp`, `input.cpp` | KPAD fake, scripted/live input |
| `runtime/window.cpp` | SDL window, gamepad/keyboard/mouse/touch, menu input, pause loop |
| `runtime/menu.cpp` | PC menu, settings, cheats, Gecko engine, HUD |
| `runtime/*_none.cpp` | Stubs for headless / no-SDL builds |
| `runtime/selftest.cpp` | `--gx-selftest` |

## 24. FAQ

**Is this an emulator?**
No CPU emulation happens for the main program: it's native x86-64 code produced by a compiler. The *hardware around* the CPU (GPU command format, DSP, IOS) is reimplemented, which is emulation in a loose sense. Only the run-time-loaded HOME-menu module is interpreted.

**Why is it slower than Dolphin at 4K on some scenes?**
Dolphin has a decade of GPU-side optimisation: vertex shaders, a shader cache, EFB copy tricks. Our renderer is weeks old and does vertex work on the CPU. The CPU side (game logic) is already very cheap.

**Can I use this for other games?**
The translator is generic PowerPC → C++ plus a symbol map. The runtime is generic-ish Wii (GX, IOS, DSP), but the HLE list, memory quirks and DSP voice handling are tuned for this game. Another game would need its own map and a lot of testing.

**Does it support PAL / Japanese discs?**
No. Different binaries mean different addresses everywhere. Faceship refuses them.

**Mods?**
- **Data mods** (replaced files in `files/`) should work, since files are read from your folder.
- **Texture packs** work.
- **Code mods** in the form of Gecko `C2` codes don't. Code mods made in C++ against the translated functions would be possible, but there's no API for it.

**Is it legal?**
This repo contains only original code and a CC0 symbol map. You need your own disc. The output of the build is derived from that disc, which is why it is never distributed. This isn't legal advice.

**Why "Faceship"?**
A nod to the series' hub ship. The project is unofficial and unaffiliated.
