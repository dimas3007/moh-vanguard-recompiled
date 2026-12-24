# Status (2026-12-24: level 1_1 renders and is controllable)

## What runs

Boot, EA logo movie (with `MOH_FMV=1`), "PRESS ANY BUTTON", profile creation and loading on the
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
3. Speed: about 8 kicks/s on the ground in level 1_1 and 10-14 in the plane (idle host, headless);
   menus 27. VIF1/VU1 and the GS run on their own threads (`gs/gs_async.c`), the rasterizer uses
   bands. The game thread mostly waits for them; the VU1 interpreter is the slowest stage.
   Measure with the `perf` script command (CPU ms per displayed frame of every stage).
   Movies (on by default, `MOH_FMV=0` skips them) show coloured speckle: I pictures match ffmpeg
   exactly, but P and B pictures get their residual added twice. Cause unknown.
4. Level audio clips (peaks at 32765) and has gaps under heavy host load. In an idle level run
   (no input) the music stream stops after about 335 s of audio time, only sparse key-on
   sounds follow, and from about 495 s the output is digital silence. The IOP side stays alive
   (`MOH_AUDIO_LOG=1`: about 94 sound ticks/s, every tick answered, no timeouts, no drops); the
   game simply stops issuing key-ons and set-switch commands. Probably game state (the player
   stays in the parachute drop, with no world), not the audio pipeline; not confirmed.
5. `host0:*.big` opens fail (`fd=-1`). These files are not on the disc; the game falls back to
   the copies inside the `.VIV` archives, so this is expected, not missing data.

## GS rasterizer speed

- `gs/gs_raster_avx2.h` (included by `gs/gs.c`) draws triangles and sprites eight pixels at a time and
  writes texture uploads a 64-byte column at a time. It is bit-identical to the scalar loops, which
  remain for CPUs without AVX2, 16-bit frame/Z buffers, dithering, lines, points and primitives that
  sample their own output. `MOH_GS_SIMD=0` turns it off.
- A strip shares one `gs_setup_draw`, one state snapshot and one marking of its texture pages; each
  queued primitive carries a mask of the workers that own rows of it.
- Record a level scene with the script command `gsrecord <file> [flips]` (the log starts with the full
  GS state, so a dozen frames are enough) and replay it with `tools/gsreplay.py`. `-cmp` with
  `MOH_GS_THREADS=0` finds the first primitive the two rasterizers draw differently, `-noraster` times the
  serial part alone, `-prof <file>` samples the replay thread.
- Ground scene of level 1_1 (about 27,000 triangles, 3.3 M pixels, 4 MB of texture uploads per frame),
  i3-10105F, 4 workers, replay, host fully loaded by other jobs, best of 7: total CPU time per frame
  about 390 ms before, 107 after; wall time 3 to 4 times shorter in interleaved runs (best seen: 106 ms
  before, 26 after, not in the same run). Not measured on an idle host. The rest is spread over texturing, depth test and span
  setup; the serial part (parsing, uploads, CLUTs, vertices) is about 10 ms.
- Other settings: `MOH_GS_THREADS` (workers), `MOH_GS_SPIN` (idle spins before a worker sleeps),
  `MOH_GS_MAX_FLIPS` (frames the game may run ahead, default 1).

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

## Compared with downhill-revived

downhill-revived is a matching decompilation (97% of game + engine as C that compiles back to
the retail bytes). Only about 175 functions are mechanically recompiled, and the hardware layer
uses PCSX2's GS code, a VU1 recompiler and a real SDL3 host. This project recompiles all
~21,000 functions mechanically and replaces the kernel, IOP and GS with small HLE stubs tuned to
hard-coded addresses, which is why it reaches the menus quickly but breaks in less-travelled
paths.
