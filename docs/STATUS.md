# Status (2026-12-19, after merging the ten area branches and the follow-up fixes)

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
2. The pause menu opens with START but neither START nor CROSS closes it in scripted runs.
   In-level prompts lose their button glyph ("Press    to Flare Chute", "Pressssss to Change
   Weapons"), and the loading-screen story paragraphs overlap (as on the gs branch).
3. Speed: about 5-8 frames per second in the level; GS rasterization (`gs/gs.c`) is ~70% of a
   frame. The main menu runs at 18-20 GIF kicks/s (3 VBLANKs per frame at 59.94 Hz): guest
   work is ~32 ms per frame, just over the limiter's 2-VBLANK budget (33.4 ms), so the frame
   limiter (`0x0012ED38`, waits for `0x4EDB10` - last >= `0x4EDB34`) rounds up to 3. Measure
   with the `perf` and `peek 4EDB10` script commands and `MOH_SYSCALL_STATS=1` (KSTAT `ticks=`
   must be ~6400 per 10 s: the interrupt flag uses a high-resolution waitable timer because
   Windows 11 can ignore `timeBeginPeriod(1)` for a windowless process, which made `Sleep(1)`
   last 15.6 ms).
4. Level audio clips (peaks at 32765) and has gaps under heavy host load. In an idle level run
   (no input) the music stream stops after about 335 s of audio time, only sparse key-on
   sounds follow, and from about 495 s the output is digital silence. The IOP side stays alive
   (`MOH_AUDIO_LOG=1`: about 94 sound ticks/s, every tick answered, no timeouts, no drops); the
   game simply stops issuing key-ons and set-switch commands. Probably game state (the player
   stays in the parachute drop, with no world), not the audio pipeline; not confirmed.
5. `host0:*.big` opens fail (`fd=-1`). These files are not on the disc; the game falls back to
   the copies inside the `.VIV` archives, so this is expected, not missing data.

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
