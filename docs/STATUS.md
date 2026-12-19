# Status (2026-12-18)

## What runs

Boot, EA logo, "PRESS ANY BUTTON", profile creation, the memory card dialogs, the main menu and
the difficulty screen. Reproduce headless with a script (see `src/main.c`, `--script`):

    build\moh_vanguard.exe --script walk.txt

Script commands: `wait <ms>`, `press <button> [hold_ms]`, `dump <file.ppm>`, `state`, `exit`.
In the Yes/No dialogs (`ui_state` 12 at `0x004F0654`) CIRCLE answers Yes and CROSS answers No;
START is remapped to CIRCLE there by `hle_pad_refresh`. Boot takes about 20 s before the first
input is read, and every menu step needs 3 to 5 s; timing varies with host CPU load.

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

1. Crash after the difficulty screen: `FATAL: unmapped indirect call target 0x27BDFFC0
   (ra=0x00367390)`. `fn_003672F8` frees a resource's child lists; its loop count comes from
   `fn_00370858` (big-endian read) and was `0x46580000` (a float), so the loop ran past the list.
   The object at `s2` (`0x0066DF90`) holds stale data: likely a use-after-free or a race. Not
   reproduced every run. Suspects: the 100 Hz `moh_t1_tick_thread`, which writes guest RAM
   (`0x00510A14`, `0x00510A18`, `0x004EDB10`, the EAGL vblank counter, the pad buffers) from a
   second host thread while the game thread runs; and the fiber scheduler's thread switches.
   A PCSX2 trace of the same path would settle it (downhill-revived finding 024 does this).
2. Graphics. The software GS (headless, `--headless`/`--script`) ignores `FRAME.FBMSK`, keeps Z
   in a separate 640x448 array instead of VRAM, renders only PSMCT32 targets and has no
   point/line primitives; old screens stay visible under new ones. The GPU path
   (`gs_gpu_push_verts`) keeps only draws to `fbp 0x8C` (or `0x0` during boot) and drops the
   rest, so render-to-texture, fades and post effects are lost: the "missing assets".
3. `host0:*.big` opens fail (`fd=-1`). These files are not on the disc; the game falls back to
   the copies inside the `.VIV` archives, so this is expected, not missing data.

## Compared with downhill-revived

downhill-revived is a matching decompilation (97% of game + engine as C that compiles back to
the retail bytes). Only about 175 functions are mechanically recompiled, and the hardware layer
uses PCSX2's GS code, a VU1 recompiler and a real SDL3 host. This project recompiles all
~21,000 functions mechanically and replaces the kernel, IOP and GS with small HLE stubs tuned to
hard-coded addresses, which is why it reaches the menus quickly but breaks in less-travelled
paths.
