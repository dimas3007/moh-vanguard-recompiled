# Status (2026-12-25: single-player levels play in a 1080p 16:9 window at up to 60 fps)

## What runs

Boot, logo and title movies with sound, profile creation, saving and loading, the main menu, the briefing
movie and level 1_1 from the menu to the ground. The other single-player levels were started directly
(see "Levels"). In window mode the GPU draws the picture (1920x1080 in the tests), mouse and keyboard
drive the game's own actions, and the camera, HUD and menus are made for 16:9.

No level has been played to its end, so the change from one level to the next is not verified.

## Speed

Window mode, hardware renderer (Vulkan, GTX 1650), 1920x1080, 16:9, 4x MSAA, 8x anisotropy, `fps = 60`. CPU ms
per frame and thread, from the script command `perf`; encoder and GPU ms from `hwstats`. All runs were at
idle priority while the PC was in use; "host" is the CPU load of the whole machine, the game included.

| Scene | fps | Game | VU1 | GS | Encoder | GPU | Host |
|---|---|---|---|---|---|---|---|
| Main menu | 59.1 | | 0.6 | 2.1 | | | |
| 1_1 plane | 59.4 - 59.8 | 3.7 - 4.0 | 4.2 - 5.8 | 4.2 - 5.5 | | | 26 - 44 % |
| 1_1 beach | 55.8 - 58.9 | 6.7 - 7.3 | 8.6 - 10.2 | 13.7 - 15.3 | | | 45 - 68 % |
| 1_1 beach, busier host | 44.3 - 47.7 | | 9.8 - 11.1 | 16.0 - 18.4 | 9.7 | 5.6 | 62 - 73 % |
| 1_2, standing at the start | 45.2 | 10.9 | 11.9 | 20.6 | 10.7 | 5.9 | 52 - 66 % |
| 1_2, moving and firing | 54.8 | 7.2 | 7.4 | 12.9 | | | 52 - 66 % |
| 1_2, busier host | 20.8 - 40.1 | 9.2 - 14.7 | 9.7 - 14.1 | 15.8 - 26.9 | 13.9 | 6.5 | 83 - 97 % |
| 1_5 | 56.1 - 58.3 | 4.4 - 5.0 | 6.2 - 6.3 | 8.8 - 9.5 | 5.6 | 5.1 | 73 - 83 % |
| 1_11 | 58.0 - 58.4 | 5.6 | 8.1 - 8.7 | 13.8 - 13.9 | 6.2 | 5.2 | 45 - 55 % |

The GS thread (parsing, batching, texture hashing) is the slowest stage: in the heaviest scenes it comes
close to the 16.7 ms of a 60 fps frame, so a busy host drops frames there. The GPU has room. Input to
finished frame is about 15 ms (median) at 60 fps and 32 to 39 ms when frames are missed.
With the software renderer 1_1 reaches about 39 fps and 1_2 about 28.

## Open points

- 60 fps is not held in the heaviest scenes when the PC is busy (table above). On an idle PC it was not measured.
- `fps = display` means 60: the engine steps in whole VBLANKs of 59.94 Hz. Higher rates need frames in
  between those steps.
- Not tested: the pointer grab and full screen in a window that really has the focus, and a real XInput pad.
- The button pictures at the bottom of full-screen menus (Select, Back) are images and stay PS2 buttons. The
  pointer does not choose menu entries.
- Split screen was not looked at with widescreen or the new input. 2_3 crashed in an earlier build with a
  null virtual call at `0x0040D23C` (in `fn_0040D1C8`) when the player walks after a direct start.
- One window test before the merge (branch r4/wide) held the foreground for 25 s in spite of
  `MOH_WINDOW_BACKGROUND=1`, cause unknown. It did not happen in any run after the merge.
- Once, after New Profile and OK, the memory card save job did not start and the keyboard screen stayed. It
  did not come back.
- In an idle level run (before the merge) the music stopped after about 335 s of audio time; not explained.
- The sniper scope was tested by changing memory, not with a sniper rifle in play.
- `ALLOCATION FAILURE ... Pool (PlaybackTask)` in the game's debug text (`MOH_GAME_LOG=1`) comes in bursts in 1_1,
  1_6 and 1_12, without a visible effect.

## Levels

`DATA/GAME.XML` on the disc lists them. `MOH_START_LEVEL=<name>` (test aid) makes the game boot
into one of them: it replaces `startLevel="1_99"` (the menu shell) while GAME.XML is read; the
rest is the game's own loading code. There is no profile then. "Window" means seen in the merged build in
the 1080p window; the other results are from earlier headless runs.

| Level | Operation | Result |
|---|---|---|
| 1_1 | Husky | Window. Also started from the menu: story text, plane, jump, landing, walk to the boat house, fire, reload, damage, pause, Quit to the title. No objective completed |
| 1_2 | Husky | Window. Loads and renders. Combat, damage, aim, weapon change, crouch, melee, reload, pause |
| 1_4 | Market Garden | Loads and renders |
| 1_5 | Market Garden | Window. Loads and renders. Combat, death, restart |
| 1_6 | Market Garden | Loads and renders. Death, restart |
| 1_7 | Neptune | Loads. Seen up to the glider cutscene only |
| 1_8, 1_9 | Neptune | Load and render |
| 1_10 | Varsity | Window: story text, jump, landing. The tower MG42s kill a player who stands still after the landing; the level then restarts from the plane |
| 1_11 | Varsity | Window: walking, looking, aiming, firing |
| 1_12 | Varsity | Window: the closing scene of the campaign, then the awards screen |
| 2_1 | multiplayer | Loads; the game reports that controller 1-B is missing |
| 2_3 | multiplayer | Loads and renders, then a null virtual call at `0x0040D23C` (in `fn_0040D1C8`) when the player walks. Seen with a direct start only, which has no player setup; open |
| 2_2, 2_4 - 2_6 | multiplayer | Not tested with the current build |

3_1 and 5_8 are in the list but not on the disc.

Suspicious pixels in 1_1, checked and correct: the white patches in the plane windows are the
searchlight beams (64x64 texture, four blended layers over the sky, seen through the openings), and
the black wedges beside the hands under the chute are the parachute risers (1_4 shows the same
straps in daylight).

## Tests

| Test | Checks | Merged build |
|---|---|---|
| `tools/test/ee_difftest.py`, `mmi_difftest.py`, `vu0_difftest.py` | recompiled instructions against exact models | 139,893, 1,687 encodings and 57,799 checks, no failure |
| `tools/test/vujit_random.c` | VU1 recompiler against the interpreter | 3,000 programs, no mismatch |
| `tools/test/gsfuzz.py <old gs.c>` | software rasterizer against an older one | 5,040 frames identical to main |
| `tools/test/input_test.py <iso> [part ...]` | keys, mouse, focus, pause, window, toggles, rebinding, gamepad in a background window | 96 checks, all pass |

Script commands (`--script <file>`, see `src/main.c`; `--window` keeps the window): `wait`, `frames`, `press`, `hold`,
`release`, `stick`, `pad`, `key`, `wheel`, `motion`, `player`, `peek`, `poke`, `dump`, `shot`, `state`, `perf`, `prof`,
`hwstats`, `gsrecord`, `live`, `exit`. `MOH_CRASH_RAM=<file>` writes guest RAM on a crash.
`tools/extra_entries.txt` holds function entries found at run time; the dispatcher prints the registers and
writes `crash.log` when it meets an unknown one.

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
- Raw mouse motion cannot be posted to a window, so the default parts of the test enter it one call later.
  `input_test.py <iso> raw` checks the device path while someone moves the mouse: it sums the `WM_INPUT` counts
  and compares them with the angle the view turned (r4/input, before the merge: five runs of up to 1189
  counts, equal to 0.0001 radian). It was not repeated on the merged build.
- `MOH_INPUT_LOG=1` prints each change of a pad buffer. `MOH_XINPUT_DLL=<dll>` loads another XInput:
  `tools/test/fake_xinput.c` reads its state from the text file `MOH_FAKE_PAD`.
  `MOH_WINDOW_BACKGROUND=1` opens the window without taking focus or the cursor.
- Closing the window stops the guest after a pending memory card write and exits with code 0.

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

The boot flow depends on the card folder. Scripts, with a `MOH_MEMCARD_DIR` per run:

- `tools/test/tomenu_mc_new.txt` / `tolevel_mc_new.txt`: empty card folder. Creates the default
  profile ("Keegan"), saves it, then main menu (and Single Player, Veteran, level 1_1).
- `tools/test/tomenu_mc_load.txt` / `tolevel_mc_load.txt`: card that already holds that profile.
  Loads it, then main menu (and level 1_1).

They dump `build/mc_*.ppm` at the main menu and after 3 minutes in the level.

## Recompiler and frame rate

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

### Frame rate setting

`fps = display | 30 | 60 .. 360` in `moh.ini`, or `MOH_FPS`. Default `display`, the refresh rate of the screen. The
limiter (`0x0012EC68`) waits `[0x4EDB34]` VBLANKs of 59.94 Hz and returns how many passed; times
`[0x4EDB14]` that is the time step (`0x4F0458`, in 1/60 s) of the whole simulation. Above 60 the main loop's
limiter counts shorter ticks (`fine_limiter`) and `[0x4EDB14]` is their length, so the game itself runs
more, shorter steps: view, movement, animation and physics are computed for every frame, nothing is
interpolated. Interrupts, sound and movies stay on the VBLANK. The buffer swap (`0x003250D0`) waited for a
VBLANK of its own; above 60 it swaps at once. A host that misses the rate gets longer steps, not slow motion.

Parts that counted frames, corrected in `hle/kernel.c`:

- One AI character per frame refreshes its path (`0x001CB104`): one per 1/30 s.
- Voice requests repeated on every frame (`0x00231770`): one per 1/30 s; a request held back counts as
  busy, so that its caller asks again.
- Jump height (`0x001E7328`): gravity is added in whole steps, so a jump rose 5 cm (6 %) higher at 60.
- Automatic fire (`0x002EA298`, `0x002E8C98`, `0x002E8D78`): the pause between shots was rounded up to whole
  frames, which gave 10, 12 and 14 rounds a second at 30, 60 and 180. It keeps the 1/30 s of the PS2.
- Menu clock (`0x002AC870`): whole VBLANKs of the step times 16 ms, so no time passed at an even rate above
  60 and the menus stood still. The fraction is carried on.

Compared at 30 and 60 fps in virtual time: walking positions (equal), rounds left after each shot
(equal), jump curve (peak 18.7189 and 18.7194), grenade flight (within 2 cm), the 1_1 intro at the
same VBLANKs (same shots), 1_1 sound envelope (correlation 0.96). The title movie and its
texts match VBLANK for VBLANK. Menus wait for a few frames before they change the screen, so at 60 they
react about 0.2 s sooner, and the memory card message at boot stays 0.9 s instead of 1.6 s. AI choices, and
what follows from them, differ between the two rates. Levels other than 1_1, 1_2, 1_4 and 2_1 were not compared.

Compared at 30, 60, 120 and 180 in virtual time (1_2): jump height above the ground (0.91, 0.92, 0.92 and
0.90 m), 1.5 s of walking (4.44, 4.37, 4.55 and 4.50 m), turn for 500 mouse counts (equal at 60 and 180),
rifle and submachine gun rounds (equal). At 60 and 180 the texts and scenes of the 1_1 opening come at the
same VBLANKs; from 120 up the logo at boot is about half a second shorter. The motion blur of the jump mixes
each frame with the one before, so its trail should be shorter at a higher rate (not measured). Not checked
above 60: the rate of fire of soldiers, vehicles, and levels other than 1_1 and 1_2.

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

## Hardware GS renderer

- Default in window mode (`renderer = hw`), see `docs/GS_HW.md`. Headless runs stay on the software renderer.
- The thin red outlines around lit objects in the plane of 1_1 are in the software picture too.
- Text and HUD keep the PS2 texture resolution, only filtered.
- `tools/gsreplay.py [--hw]` replays a recording (`gsrecord <file> <flips>`) on either renderer. At 1x the last
  frame of 14 recordings differs from the software picture by a mean of 0.00 to 1.43 of 255, and 2.84 in 1_12
  (grass and leaves).
- Full-screen covers must reach every edge above 1x: `hw_sprite_snap` in `gs/gs_hw_front.h` and
  `hle_ws_hud_layout` in `hle/widescreen.c`.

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

## Fixes behind the levels

- Sound transfers returned handle 0. The asynchronous bank loader (`0x0036FC50`) waits for a handle
  above 0, so it never finished: effects were missing and the main loop refused to leave a level
  (Quit hung on LOADING). Handles are now a counter.
- The effect bank load was stubbed out, which left the mixer with null effect plugins and
  crashed two multiplayer levels. The game's own code runs now.
- `iWakeupThread` lost the wakeup when the alarm expired between `SetAlarm` and `SleepThread` (see
  `hle_iWakeupThread` in `hle/kernel.c`). `MOH_SYSCALL_STATS=1` counts these as `self_wakes`.
