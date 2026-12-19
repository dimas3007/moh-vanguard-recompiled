# Status (2026-12-19, after merging the ten area branches)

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

1. No 3D world in level 1_1: the GS receives only sprites (about 450 per frame: HUD, captions and
   full-screen passes; `MOH_GS_STATS=1` shows `types=0/0/0/0/0/0/446`), so the screen is white
   with HUD text. The VU1 world path produces no triangles; the vu report saw degenerate vertices
   (all at the screen centre, huge w), which points at the matrices or input data (EE/VU0 side).
2. The pause menu opens with START but neither START nor CROSS closes it in scripted runs.
3. Speed: about 5-8 frames per second in the level; GS rasterization (`gs/gs.c`) is ~70% of a
   frame. Level audio clips (peaks at 32765) and has gaps under heavy host load.
4. `host0:*.big` opens fail (`fd=-1`). These files are not on the disc; the game falls back to
   the copies inside the `.VIV` archives, so this is expected, not missing data.

## Compared with downhill-revived

downhill-revived is a matching decompilation (97% of game + engine as C that compiles back to
the retail bytes). Only about 175 functions are mechanically recompiled, and the hardware layer
uses PCSX2's GS code, a VU1 recompiler and a real SDL3 host. This project recompiles all
~21,000 functions mechanically and replaces the kernel, IOP and GS with small HLE stubs tuned to
hard-coded addresses, which is why it reaches the menus quickly but breaks in less-travelled
paths.
