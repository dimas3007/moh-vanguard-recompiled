# Status (2026-12-24: level 1_1 renders and is controllable)

## What runs

Boot, EA logo and title movies, "PRESS ANY BUTTON", profile creation and loading on the
emulated memory card, the main menu, difficulty select, the level 1_1 loading screens (clean
story text), and level 1_1 itself: the "July 10, 1943 / Somewhere off the coast of Sicily"
captions, then in-game tutorial prompts ("Press .. to Flare Chute", "Press .. to Change
Weapons") and the pause menu (MISSION OBJECTIVES). The old level-entry crash (null call at
`ra=0x004173EC`, a Lua error thrown without a setjmp frame) is fixed by the setjmp/longjmp bridge;
a 10-minute in-level run ends cleanly. Music and UI/level sound render through the emulated
SNDDRV (check with `MOH_AUDIO_WAV=<file>`).

Reproduce headless with a script (see `src/main.c`, `--script`), for example
`tools/test/tolevel_mc_new.txt` with an empty `MOH_MEMCARD_DIR` (see "Memory card" below).
Script commands: `wait`, `frames`, `press`, `hold`, `release`, `stick`, `pad`, `peek`, `dump`,
`dumpfb`, `memdump`, `state`, `perf`, `prof`, `live`, `exit`.

## Fixed

- `0x00358750` "unmapped indirect call target" when starting the campaign. The analyzer split
  functions one instruction late when GCC scheduled an instruction (here `lui`) before
  `addiu $sp,$sp,-N`. `tools/analyze_elf.py` step 5 now starts a function at the first non-nop
  instruction after `jr $ra` + delay slot, unless a branch spans it (+1,223 functions, 20,948 in
  all). Splitting is safe: a function that runs off its end tail-calls the next one.
- `tools/extra_entries.txt`: hex addresses of entries found at runtime, added by the analyzer.
- The dispatcher's FATAL now prints all GPRs and 128 bytes at a0/s0-s7, and writes `crash.log`.

## Memory card

`hle/memcard.c` emulates MCSERV (SIF RPC server `0x80000400`) for the game's libmc
(`0x004AE2A0`..`0x004AF550`): init (`0xFE`), getInfo, open/mkdir, close, seek, read, write,
flush, chdir, getDir, setFileInfo, delete and format. Slot 1 holds a formatted 8 MB PS2 card
stored as plain files in `<exe dir>/memcard/slot0/` (override the parent folder with
`MOH_MEMCARD_DIR`); slot 2 is empty. A profile save writes
`BASLUS-21597<name>/{iconlist.ico, icon.sys, BASLUS-21597<name>}`.

In the profile dialogs ("Do you want to save your profile?") the highlighted option is confirmed
with CROSS; the CIRCLE=Yes rule only holds for dialogs that show button icons. When the host is
loaded, hold buttons longer (`press cross 1000`): a 200 ms press can fall between game frames.

The boot flow depends on the card folder, so the old `tomenuF.txt` / `tolevel.txt` no longer fit.
Use the memcard scripts with a per-run `MOH_MEMCARD_DIR`:

- `tools/test/tomenu_mc_new.txt` / `tolevel_mc_new.txt`: empty card folder. Creates the default
  profile ("Keegan"), saves it, then main menu (and Single Player, Veteran, level 1_1).
- `tools/test/tomenu_mc_load.txt` / `tolevel_mc_load.txt`: card that already holds that profile.
  Loads it, then main menu (and level 1_1).

They dump `build/mc_*.ppm` at the main menu and after 3 minutes in the level.

## Open blockers

1. (Fixed) No 3D world in level 1_1. The game's "set identity matrix" helper `0x004B0EB0` (about
   270 call sites) reads a constant matrix from VU0 data memory with `vlqi`; the recompiler's
   COP2 code ignored VU0 memory, so every such matrix held stale registers and all geometry was
   far off screen. See "VU0" below. The same fix removes the stale captions and overlapping story
   paragraphs, because the world now overwrites the back buffer.
2. (Fixed) Pause menu overlay staying on screen, missing prompt glyphs, overlapping loading
   paragraphs: all were the uncleared back buffer of blocker 1.
3. Speed. VIF1/VU1 and the GS run on their own threads (`gs/gs_async.c`), the rasterizer uses bands, and
   VU1 programs are recompiled (see "VU1 recompiler"). CPU time of the VU1 thread per frame in level 1_1,
   interpreter -> recompiler: plane 56 -> 5 ms, standing on the ground 124 -> 10 ms, walking 136 -> 13 ms.
   The game thread is no longer the slowest stage; see "Speed and frame rate" below.
   Movies are on by default (`MOH_FMV=0` skips them) and play at 30 fps with sound. The old
   coloured speckle was a bit-reversed coded block pattern in the IPU's BDEC (residual blocks
   landed in the wrong place). Check with `MOH_IPU_DUMP=<file>.rgb` and `tools/moviecmp.py`:
   logo, title, attract loop and husIntro match ffmpeg within rounding (max difference 5 of 255).
4. Level audio clips (peaks at 32765) and has gaps under heavy host load. In an idle level run
   (no input) the music stream stops after about 335 s of audio time, only sparse key-on
   sounds follow, and from about 495 s the output is digital silence. The IOP side stays alive
   (`MOH_AUDIO_LOG=1`: about 94 sound ticks/s, every tick answered, no timeouts, no drops); the
   game simply stops issuing key-ons and set-switch commands. Probably game state (the player
   stays in the parachute drop, with no world), not the audio pipeline; not confirmed.
5. `host0:*.big` opens fail (`fd=-1`). These files are not on the disc; the game falls back to
   the copies inside the `.VIV` archives, so this is expected, not missing data.

## Levels

`DATA/GAME.XML` on the disc lists them. `MOH_START_LEVEL=<name>` (test aid) makes the game boot
into one of them: it replaces `startLevel="1_99"` (the menu shell) while GAME.XML is read; the
rest is the game's own loading code. There is no profile then. All results below are from headless
runs with scripted input and looking at frame dumps.

| Level | Operation | Result |
|---|---|---|
| 1_1 | Husky | Also started from the menu: story text, plane, jump, landing, walk to the boat house, fire, reload, damage, pause, Quit to the title. No objective completed |
| 1_2 | Husky | Loads and renders. Combat, damage, aim, weapon change, crouch, melee, reload, pause |
| 1_4 | Market Garden | Loads and renders |
| 1_5 | Market Garden | Loads and renders. Combat, death, restart |
| 1_6 | Market Garden | Loads and renders. Death, restart |
| 1_7 | Neptune | Loads. Seen up to the glider cutscene only |
| 1_8, 1_9 | Neptune | Load and render |
| 1_10, 1_11 | Varsity | Load and render |
| 1_12 | Varsity | Ending cutscene, loads and renders |
| 2_1 | multiplayer | Loads; the game reports that controller 1-B is missing |
| 2_3 | multiplayer | Loads and renders, then a null virtual call at `0x0040D23C` (in `fn_0040D1C8`) when the player walks. Seen with a direct start only, which has no player setup; open |
| 2_2, 2_4 - 2_6 | multiplayer | Not tested with the current build |

3_1 and 5_8 are in the list but not on the disc. No missing geometry or textures were seen in the
single-player levels. No level was played to its end, so the change from one level to the next
is not verified.

Suspicious pixels in 1_1, checked and correct: the white patches in the plane windows are the
searchlight beams (64x64 texture, four blended layers over the sky, seen through the openings), and
the black wedges beside the hands under the chute are the parachute risers (1_4 shows the same
straps in daylight).

The game's debug text (`MOH_GAME_LOG=1`) reports `ALLOCATION FAILURE ... Pool (PlaybackTask)` in
bursts in 1_1, 1_6 and 1_12: its animation pool is full for a moment. No visible effect was
found; whether the console does the same is unknown.

## Input and window

- `hle/input.c` turns keys into the game's own actions: after its per-frame input update the bound keys
  are written into the action table (hook `0x0020FB98`, manager `0x005EF930`). README has the key table.
  Gamepads and, in menus, the keys go through the two pad buffers. Gameplay is detected at the player
  input update (`0x001EE670`); the mouse is added to the player's view angle (`0x001DBB58`,
  `0x001DBEB0`, parachute `0x001E94B8`), not sent through the stick curve. Other hooks: walking while
  aiming (`0x001DB5F0`) and key names in texts (`0x00293B70`).
- `render/src/input.rs` is the window side (raw motion, pointer capture, focus loss, full screen).
  `hle/first_run.c` writes `moh.ini`.
- Escape in the pause menu sends TRIANGLE and START: the first page resumes on START, the options page
  goes back on TRIANGLE. A yes/no question gets TRIANGLE only.
- `tools/test/input_test.py` checks all of it in a background window.
- Open: the button pictures at the bottom of the full-screen menus (Select, Back) are not text and stay
  PS2 buttons. Raw mouse motion cannot be posted to a window, so the test enters it one call later.
- `MOH_INPUT_LOG=1` prints each change of a pad buffer. `MOH_XINPUT_DLL=<dll>` loads another XInput:
  `tools/test/fake_xinput.c` reads its state from the text file `MOH_FAKE_PAD`.
  `MOH_WINDOW_BACKGROUND=1` opens the window without taking focus or the cursor.
- Closing the window stops the guest after a pending memory card write and exits with code 0.

## Fixes behind the levels

- Sound transfers returned handle 0. The asynchronous bank loader (`0x0036FC50`) waits for a handle
  above 0, so it never finished: effects were missing and the main loop refused to leave a level
  (Quit hung on LOADING). Handles are now a counter.
- The effect bank load was stubbed out, which left the mixer with null effect plugins and
  crashed two multiplayer levels. The game's own code runs now.
- `iWakeupThread` lost the wakeup when the alarm expired between `SetAlarm` and `SleepThread` (see
  `hle_iWakeupThread` in `hle/kernel.c`). `MOH_SYSCALL_STATS=1` counts these as `self_wakes`.
- Open: once, after New Profile and OK, the memory card save job did not start and the keyboard
  screen stayed. The threads were not asleep in that snapshot, so the lost wakeup does not
  explain it for certain. It did not come back in three later runs of the same steps.

Other test aids: `MOH_CRASH_RAM=<file>` writes guest RAM on a crash; script commands `poke` and
`mouse`.
## Speed and frame rate

### Recompiler

`tools/recomp.py` keeps guest registers in C locals. A whole-program data-flow analysis decides what
goes through EEContext at each call (IN/CLOB/MUST/OUT, explained at the top of the file); a
callee-saved register that a function saves and restores on every exit becomes a plain local.
Loops that only wait for memory or a register to change (frame limiter, buffer swap, DMA waits) call
`moh_spin_wait`, which sleeps until the next hardware event instead of using a whole core.
Instructions that run in a C helper on EEContext (`mfc0`, some MMI) must leave the caller's saved
registers there unchanged; when they did not, the EA logo movie hung.

- `MOH_RECOMP_MODE=ctx` (all) or `MOH_RECOMP_CTX=0x...,0x...` (some functions) while running
  `recomp.py` keeps every register in EEContext. If a fault goes away, the analysis is wrong for one
  of these functions: halve the list.
- Checks: `tools/test/ee_difftest.py`, `mmi_difftest.py`, `vu0_difftest.py`. They compare single
  instructions and do not see faults at calls; for those, run the menu (with movies) and a level.

CPU time per frame in ms. Times were taken at idle priority while the PC was in use, so an idle host
is likely faster. "before" is r4/base at 30 fps, its only frame rate.

| Scene | Build | Game | VU1 | GS | Raster workers | fps |
|---|---|---|---|---|---|---|
| Main menu | before | 30.9 | 0.3 | 1.5 | 8.6 | 27.0 |
| | now, 30 | 5.1 | 0.2 | 1.1 | 8.0 | 29.9 |
| | now, 60 | 2.3 | 0.2 | 1.2 | 9.0 | 59.9 |
| 1_1 beach | before | 29.6 | 10.3 | 15.3 | 97.5 | 26.3 |
| | now, 30 | 9.0 | 9.9 | 13.6 | 84.7 | 29.9 |
| | now, 60 | 9.3 | 10.3 | 16.4 | 91.8 | 38.6 |
| 1_2 | before | 25.9 | 10.5 | 29.3 | 113.7 | 17.7 |
| | now, 30 | 8.7 | 10.1 | 25.3 | 100.8 | 28.8 |
| | now, 60 | 10.0 | 10.3 | 26.8 | 108.7 | 27.7 |
| 1_1 beach, rasterizer off | before | 30.5 | 10.4 | 8.1 | 0 | 27.0 |
| | now, 30 | 7.8 | 7.7 | 7.1 | 0 | 29.9 |
| | now, 60 | 5.5 | 7.7 | 7.0 | 0 | 59.8 |
| 1_2, rasterizer off | before | 29.4 | 11.8 | 9.1 | 0 | 26.3 |
| | now, 30 | 8.2 | 8.6 | 7.5 | 0 | 30.0 |
| | now, 60 | 6.1 | 8.5 | 7.6 | 0 | 60.0 |

The software rasterizer is what keeps levels below 60 fps. "Rasterizer off" (script command
`raster 0`) shows what is left once the picture is drawn on the GPU.

### Frame rate setting

`fps = 30 | 60 | display` in `moh.ini`, or `MOH_FPS`. Default 60. The engine counts whole VBLANKs of
59.94 Hz, so `display` means 60 for now. The limiter (`0x0012EC68`) waits `[0x4EDB34]` VBLANKs and
returns how many passed; that is the time step (`0x4F0458`, 1/60 s) of the whole simulation. A host
that misses 60 gets longer steps, not slow motion: in 1_1 at 41.9 fps, 2629 of 2629 VBLANKs of game
time went by.

Parts that counted frames, corrected in `hle/kernel.c`:

- One AI character per frame refreshes its path (`0x001CB104`): one per 1/30 s.
- Voice requests repeated on every frame (`0x00231770`): one per 1/30 s; a request held back counts as
  busy, so that its caller asks again.
- Jump height (`0x001E7328`): gravity is added in whole steps, so a jump rose 5 cm (6 %) higher at 60.

Compared at 30 and 60 fps in virtual time: walking positions (equal), rounds left after each shot
(equal), jump curve (peak 18.7189 and 18.7194), grenade flight (within 2 cm), the 1_1 intro at the
same VBLANKs (same shots), 1_1 sound envelope (correlation 0.96). The title movie and its
texts match VBLANK for VBLANK. Menus wait for a few frames before they change the screen, so at 60 they
react about 0.2 s sooner, and the memory card message at boot stays 0.9 s instead of 1.6 s. AI choices,
and what follows from them, differ between the two rates. Levels other than 1_1, 1_2, 1_4 and 2_1 were not compared.

### Frame pacing

- At most one finished frame is in flight between the game thread and the GS thread, so no queue
  builds up (`MOH_GS_MAX_FLIPS`).
- The game clears CSR.VSINT 0.2 ms after the limiter's VBLANK and waits for the next one. A short host
  pause there cost a whole VBLANK, in about 1 frame of 30. `moh_vsint_cleared` closes that gap. In 1_2
  (rasterizer off) the frame interval is now 33.4 ms, p99 34.0, at 30 fps and 16.7 ms, p99 17.5, at 60.
- File reads run on a host thread (`MOH_ASYNC_IO=0` turns this off); the game thread sleeps on its
  semaphore as on the console.

### Tests in virtual time

`MOH_VIRTUAL_TIME=1` moves the guest clock only when the game waits, so a run does not depend on the
host's speed and two frame rates can be compared. Script commands: `gameplay` (stop at the first frame
with a player in control), `vb N` (go on for N VBLANKs and stop there), `peekf`, `raster 0|1`,
`calls` (with code recompiled under `MOH_RECOMP_COUNT`). `perf` prints CPU time per stage, frame interval,
input to finished frame and VBLANK rate since the last `perf`.

## VU0

- Macro mode (`runtime/ee_cop2.h`, arithmetic shared with the micro-mode interpreter in
  `runtime/vu_fmac.h`) follows PCSX2, including MAC/status/clip flags (the game reads the MAC flags
  with `cfc2 $17` at 81 places) and VU0 data memory. VU0 chops; VU1 keeps round-to-nearest
  (`MOH_VU_ROUND=chop` changes it).
- Micro mode (`gs/vu0.c`) is `gs/vu1.c` built with VU0's memory sizes. `vcallms` runs a program to
  its E bit at once, on the VF/VI/ACC/Q/flags of the calling EE context. The game has one VU0
  program image (0x14A instructions, ELF address 0x542300), the inner loops of its collision
  library at `0x0048C7F0`..`0x0048E000`. `MOH_VU0_STATS=1` prints each start address and caller.
- VIF0 (`gs/vif0.c`) is `gs/vif1.c` built for VU0: DMA channel 0, FIFO `0x10004000`, registers
  `0x10003800`. The VU memories are mapped at `0x11000000`..`0x1100FFFF`.
- Not modelled: the FMAC underflow flag, the overflow flag while chopping (the host returns Fmax,
  as in PCSX2), D/T stops, and VU0 programs writing VU1's integer registers through `0x4200`.
- `python tools/test/vu0_difftest.py [workdir] [seed]` checks every op (macro and micro, all
  aliasing, masks and edge values), flow control, transfers and VIF0 against an exact model.

## Hardware GS renderer

- Default in window mode (`renderer = hw`), see `docs/GS_HW.md`. Seen live at 1920x1080: menus, movies, 1_1
  (plane and jump), 1_2, 1_5, 1_8 (DX12), 1_12. Headless runs stay on the software renderer.
- The thin red outlines around lit objects in the plane of 1_1 are in the software picture too.
- Text and HUD keep the PS2 texture resolution, only filtered.

## VU1 recompiler

- `gs/vu1_jit.c` compiles VU1 microprograms to x86-64 (AVX) blocks at run time; `gs/vu1.c` stays as the
  interpreter for VU0, for hosts without AVX and for the cases below. VU1 timing does not depend on
  data, so a block is compiled per start address and pipeline state, with every stall, Q/P landing,
  flag latency and the integer branch-delay quirk resolved at compile time.
- The game reloads program memory all the time, at varying addresses. Blocks are kept with the code
  words they came from and used again when those words are back; nothing is flushed on an upload.
- The interpreter finishes a run that meets a status flag instruction (FSSET/FSAND/FSEQ/FSOR), a branch in
  a delay slot or next to an E bit, or the 2^20-instruction guard. Level 1_1 has none of these
  (`handoffs=0`).
- `MOH_VU_JIT=0` uses the interpreter, `MOH_VU_JIT_CHECK=1` runs every program on both and prints
  `[VUJIT] MISMATCH` for any difference in memory, registers, flags, PC or XGKICK packets (slow),
  `MOH_VU_JIT_STATS=1` prints counters. `MOH_VU_STATS=1` needs the interpreter and selects it.
- Tests: `tools/test/vujit_random.c` (random programs, both engines) and `tools/vureplay.c` (recorded
  runs: compare the hash with `MOH_VU_JIT=0`; the "fastest" column is the least disturbed by load).

## Compared with downhill-revived

downhill-revived is a matching decompilation (97% of game + engine as C that compiles back to
the retail bytes). Only about 175 functions are mechanically recompiled, and the hardware layer
uses PCSX2's GS code, a VU1 recompiler and a real SDL3 host. This project recompiles all
~21,000 functions mechanically and replaces the kernel, IOP and GS with small HLE stubs tuned to
hard-coded addresses, which is why it reaches the menus quickly but breaks in less-travelled
paths.
