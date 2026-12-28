# Medal of Honor: Vanguard - PC port

An unofficial native Windows port of *Medal of Honor: Vanguard* (PlayStation 2, 2007), made by static recompilation of the
USA release. It runs in widescreen at the resolution and frame rate of your screen, with mouse and keyboard.

## Playing

1. Download `VanguardPCPort-<version>-win64.zip` from the
   [Releases](https://github.com/dimas3007/moh-vanguard-recompiled/releases) page and unpack it into a folder you can write to (not
   Program Files).
2. Start `Launcher.exe`. It is not signed, so Windows may ask: **More info**, **Run anyway**.
3. Choose your disc image, then press **Play**. The launcher remembers the image; settings and keys are on its other pages.

You need Windows 10 (1903 or newer) or 11, 64-bit, and a graphics card with Vulkan or Direct3D 12. The launcher uses the
WebView2 runtime, which is part of Windows 11 and of most Windows 10 installations.

### Which disc image

The game is **not included**. You need an image of your own disc, and exactly this release:

| | |
|---|---|
| Game | Medal of Honor: Vanguard |
| Region | **USA** (NTSC-U) |
| Serial | **SLUS-21597** (on the disc and the spine of the box; `SLUS_215.97` on the disc image) |
| Format | `.iso`, unchanged and uncompressed (unpack CSO, CHD or ZIP first) |
| Size | 1,240,137,728 bytes |
| CRC-32 | `54aeaefb` |
| MD5 | `6b57bc6bde6b74af3a1376f697f4dec7` |
| SHA-1 | `7e128ab46f740271252303da41b6a2aab376944b` |

These are the values of the image the port was made and tested with. To compare yours:
`Get-FileHash -Algorithm SHA1 "your image.iso"` in PowerShell. The file name does not matter. European and Japanese discs do not
work; the launcher says which disc it found. It checks the game program and the list of files, not every byte, so compare the
SHA-1 when the game stops in one place again and again.

### State of the port

All eleven levels of the campaign load and follow each other, with saves, movies and sound. They have not all been played
from start to end yet. The list of known problems is in [docs/STATUS.md](docs/STATUS.md).

## Legal notice

- This is a fan project. It is not made, endorsed or supported by Electronic Arts or Sony. The game, its names and its
  content belong to their owners.
- This repository holds no disc image, game program, textures, sound, music or movies, and no code generated from the game.
- The program in a release contains the game's code translated for the PC, but none of its data files. It reads those from your
  disc image at every start, after checking it.

## Licence

The code of this project is under the [GNU General Public License, version 3 or later](LICENSE): you may use, change and
share it, and what you share that is based on it has to be under the same licence, with its source. The licence does not cover
the game, its code, data, names and trademarks.

## Architecture

| Subsystem | Files | Description |
|---|---|---|
| **ISO Extractor** | `tools/extract_iso.py` | Extracts `SYSTEM.CNF`, `MOH5RDVD.ELF`, `EAGLRM.O`, `SNDDRV.IRX`, `GAME.CFG`, `VERSION.XML` from the user's ISO into `build/extracted/`. |
| **ELF Analyzer** | `tools/analyze_elf.py` | Splits the 4.08 MB `.text` of `MOH5RDVD.ELF` into functions and finds callbacks, vtables and the Sony SDK stubs. |
| **Static Recompiler** | `tools/recomp.py` | Translates 21,012 MIPS R5900 functions to C11 in 53 files under `build/generated/`. Guest registers are C locals; a whole-program analysis decides what goes through the CPU context at each call. |
| **EE CPU + MMI + VU0 Runtime** | `runtime/`, `gs/vu0.c` | 32 MB guest RAM and scratchpad, timers, DMAC, 128-bit MMI, FPU and VU0 macro and micro mode. |
| **EE Kernel HLE** | `hle/kernel.c` | Guest threads on Windows fibers, semaphores, alarms, INTC/DMAC dispatch, VBLANK clock, `fps` setting. |
| **IOP / SIF / Disc / Audio HLE** | `hle/iso9660.c`, `hle/sif.c`, `hle/memcard.c`, `hle/` | Reads the ISO directly; file, CD, memory card, pad and EA `SNDDRV` sound services. |
| **VIF1 + VU1 + GS** | `gs/vif1.c`, `gs/vu1_jit.c`, `gs/vu1.c`, `gs/gs.c`, `gs/gs_async.c` | VU1 programs are compiled to x86-64 at run time. VU1 and the GS have a thread each. `gs/gs.c` is the software rasterizer (AVX2, several threads): the reference and the fallback. |
| **Hardware GS renderer** | `gs/gs_hw_front.h`, `render/src/gs_hw.rs`, `gs_hw.wgsl` | Default in window mode: draws the GS primitives on the GPU at window resolution, with MSAA and anisotropic filtering. See `docs/GS_HW.md`. |
| **Window and input** | `render/src/lib.rs`, `present.rs`, `input.rs`, `hle/input.c` | Rust static library (`wgpu`, `winit`) on Vulkan or Direct3D 12. Mouse and keyboard drive the actions of the game itself; XInput gamepads drive the emulated pad. |
| **Disc check** | `src/disc.c` | Accepts only the USA release and reads the game program from the image. |
| **Launcher** | `launcher/` | `Launcher.exe` (Tauri 2): disc image, settings and keys. It writes `moh.ini` and starts the game; the checks and the defaults come from the game exe (`--check-disc`, `--print-ini`). |
| **Widescreen** | `hle/widescreen.c` | Wider camera, HUD, menus and scope for 16:9 and 21:9. See `docs/WIDESCREEN.md`. |

## Building (Windows x64)

### Prerequisites
- Python 3.10+
- LLVM-MinGW UCRT (`clang`)
- Rust (`cargo`) with target `x86_64-pc-windows-gnullvm`
- Your own `Medal of Honor - Vanguard (USA).iso` placed in the parent directory (`../Medal of Honor - Vanguard (USA).iso`). The build translates the program on it.

### Step 1 — Build the Native Rust GPU Renderer (`libmoh_render.a`)
In Git Bash, with LLVM-MinGW's `bin` folder and `cargo` on `PATH`:
```sh
sh tools/build_rust.sh render
```
The script links build scripts with LLVM too, which a `windows-gnu` Rust host needs, and keeps the folders of your PC out of
the programs.

### Step 2 — Extract, Analyze, Recompile & Build Standalone EXE
```powershell
python tools\extract_iso.py
python tools\analyze_elf.py
python tools\recomp.py
python tools\build.py   # MOH_JOBS=3 limits it to three compile jobs
```

### Step 3 - Launcher and release package (optional)
```powershell
sh tools/build_rust.sh launcher test  # tests of the moh.ini reader and writer
sh tools/build_rust.sh launcher       # launcher/target/x86_64-pc-windows-gnullvm/release/Launcher.exe
python tools/package_release.py       # build/release/VanguardPCPort-<version>-win64.zip
```
The version is the one in `launcher/Cargo.toml`. The packer refuses programs that hold pieces of the game program, need a missing
DLL or name folders of your PC. During
development `MOH_GAME_DIR` tells the launcher where `moh_vanguard.exe` is.

### Step 4 - Run without the launcher
Double-click `build\moh_vanguard.exe`, or from a terminal in the repository folder:
```powershell
# ISO found as "Medal of Honor - Vanguard (USA).iso" next to the repository folder:
.\build\moh_vanguard.exe

# ISO somewhere else:
.\build\moh_vanguard.exe "D:\Games\Medal of Honor - Vanguard (USA).iso"

# No window (dumps build/frame.ppm):
.\build\moh_vanguard.exe --headless
```
Sound plays on the default Windows output device. Saved games are plain files in
`build\memcard\slot0\`. Closing the window ends the game; a memory card write in progress is
finished first.

First start: press a key at the title, choose **New Profile**, confirm the name with OK, answer
the save question, then **Single Player**.

## Controls and settings

Keys are bound to the actions of the game itself, not to pad buttons (`hle/input.c`), so reload and use, which share one button on the PS2, have a key each.

| Action | Key | Setting |
|---|---|---|
| Move | W A S D | `bind_forward`, `bind_back`, `bind_left`, `bind_right` |
| Look | Mouse (raw, no acceleration or smoothing), arrow keys | `sensitivity`, `aim_sensitivity`, `invert_y`, `bind_look_*` |
| Fire | Left button | `bind_fire` |
| Aim | Right button, hold | `bind_aim`, `aim_toggle` |
| Sprint | Shift | `bind_sprint`, `sprint_toggle` |
| Jump, stand up | Space | `bind_jump` |
| Crouch | C or Ctrl, press to change | `bind_crouch`, `crouch_toggle` |
| Prone | Z | `bind_prone` |
| Reload / use | R / E | `bind_reload`, `bind_use` |
| Melee | F, V, mouse 4 | `bind_melee` |
| Grenade | G or mouse 5: hold to aim the throw, let go to throw | `bind_grenade`, `grenade_quick` |
| Change weapon | Q, wheel, 1, 2 | `bind_weapon_next`, `bind_weapon_1`, `bind_weapon_2` |
| Scope zoom | Wheel while looking through a scope | `bind_zoom_in`, `bind_zoom_out` |
| Lean | X with W A S D while aiming | `bind_lean`, `aim_move` |
| Objectives, pause | Tab, Escape | `bind_objectives`, `bind_pause` |
| Full screen | F11, Alt+Enter | `bind_fullscreen`, `fullscreen` |
| Show the pointer (hidden over the picture; in the menus of a window it can leave the window) | Alt+Tab, F1 or middle button; click to return | `bind_free_mouse` |

Menus: arrows or W A S D to choose (the wheel moves up and down in lists), Enter, Space or left click to accept, Escape or right click to go back; on the first page of the pause menu that resumes the game. In every question Enter is Yes and Escape is No. The other keys of the menus:

| Menu action | Key | Setting | PS2 button |
|---|---|---|---|
| Second action (such as Refresh) | C | `bind_menu_circle` | Circle |
| Third action (such as Delete) | R | `bind_menu_square` | Square |
| Start, Select | P, Tab | `bind_menu_start`, `bind_menu_select` | Start, Select |
| Previous, next page | Q, E | `bind_menu_l1`, `bind_menu_r1` | L1, R1 |

The line at the bottom of each screen names the keys that work there. Moving the mouse shows an arrow that chooses menu entries: click an entry, a value, a volume bar (or drag it), or a text at the bottom such as "(Esc) Back". The arrow disappears when a key or the gamepad is used. The profile name (at most 8 characters) can be typed; the first character replaces the proposed name, Backspace deletes and Enter confirms.

On-screen texts, menu footers and questions name the bound key while the keyboard or mouse is in use and show the PS2 buttons after gamepad input. An XInput gamepad works at the same time with the original layout.

### Settings: `moh.ini`

The window build writes `moh.ini` next to the exe on its first start, with every setting and its default as a comment. Take the `#` away to change one. The environment variable `MOH_<NAME>` (for example `MOH_FPS=30`) wins over the file.

| Setting | Default | Values and meaning |
|---|---|---|
| `iso` | empty | the disc image, in quotes; empty = `Medal of Honor - Vanguard (USA).iso` next to the exe or up to two folders above it |
| `renderer` | `hw` | `hw` = graphics card, `sw` = software rasterizer at 640x448 |
| `scale` | `window` | internal resolution: the picture size in the window, or `1` to `8` times 640x448 |
| `aspect` | `16:9` | picture shape, from `4:3` to `21:9`; wider shows more at the sides; bars fill the rest of the window |
| `fov` | `1.0` | field of view, times the game's own (`0.6` to `1.6`); above about 1.2 the cut end of the weapon shows |
| `aa` | `4` | MSAA samples: `off`, `2`, `4`, `8` |
| `anisotropy` | `8` | `1` to `16`; `1` = bilinear without mipmaps, as on the PS2 |
| `fps` | `display` | `display` = refresh rate of the screen, or a number from `60` to `360`, or `30` (as on the PS2); the game speed stays the same |
| `vsync` | `1` | `0` = do not wait for the screen |
| `window_size` | `1600x900` | picture area of the window at start |
| `fullscreen` | `1` | `0` = start in a window |
| `backend` | `auto` | `vulkan`, `dx12`, or `gdi` (no GPU, software renderer; also used when no GPU API starts) |
| `npc_fire_rate` | `0.75` | submachine guns of soldiers, friend and enemy: `1` = as on the PS2, about 11 rounds a second; `0.3` is the slowest; the MG 42 stays as it is |
| `sensitivity`, `aim_sensitivity` | `1.0` | mouse speed; one mouse count turns 0.0012 radian (0.069 degrees) at any frame rate, times the look speed option of the game and, when aiming, times the zoom |
| `invert_y` | `0` | `1` = mouse forward looks down |
| `aim_toggle`, `sprint_toggle` | `0` | `1` = press instead of hold |
| `crouch_toggle` | `1` | `0` = hold to crouch |
| `aim_move` | `1` | walk while aiming; `0` = the movement keys lean, as on the PS2 |
| `grenade_quick` | `1` | one key takes, aims and throws a grenade; `0` = the key takes it, fire throws it |
| `key_prompts` | `1` | texts and menus name your keys; `0` = PS2 buttons |
| `pause_unfocused` | `1` | pause a level when you go to another window; `0` = it runs on |
| `pad_triggers`, `pad_player` | `0`, `1` | see "Gamepads and two players" |
| `bind_<action>` | see above | a key list such as `bind_melee = f, v, mouse4`, or `none` |

If a level does not reach 60 fps, try `scale = 2` and `aa = 2` when the graphics card is the limit. When the processor is the limit, `fps = 60` or `fps = 30` gives a more even frame rate than a number that is only reached at times.

Other environment variables: `MOH_MEMCARD_DIR=<folder>` puts the saved games elsewhere, `MOH_AUDIO_DEVICE=0` turns the sound off, `MOH_AUDIO_WAV=<file>` records it, `MOH_FMV=0` skips the movies.

### Gamepads and two players

| Action | XInput gamepad | PS2 button |
|---|---|---|
| Move / look | left / right stick | left / right stick |
| Fire, throw the grenade in hand | RB | R1 |
| Aim | LB | L1 |
| Take a grenade | RT | R2 |
| Sprint | LT or left stick click | L2 / L3 |
| Reload, use, confirm | A | Cross |
| Jump, stand up, back | Y | Triangle |
| Crouch | X | Square |
| Change weapon | B | Circle |
| Melee | right stick click | R3 |
| Pause | Start | Start |

`pad_triggers = 1` puts fire and aim on RT and LT, grenade and sprint on RB and LB.

Multiplayer is split screen and starts with two or more players. Two gamepads are controllers 1 and 2; keyboard and mouse always belong to player 1. To play keyboard and mouse against one gamepad, set `pad_player = 2`. The mouse works in the player setup, the game settings and the lobby, for player 1 in the place at the top left. The multitap (players 3 and 4) is not emulated.

### Input tests

`--script <file>` accepts `key <name> down|up|<ms>`, `wheel <n>`, `motion <dx> <dy>`, `focuslost` and `player` (prints position, view angles, stance, weapon). They use the entry points the window uses. Add `--window` to keep the window; `MOH_WINDOW_BACKGROUND=1` opens it without taking the focus or the pointer.

`python tools/test/input_test.py <iso>` runs the game in such a background window, posts key, button and wheel messages to it and checks the player state for every action. Name parts to run only those: `look actions focus pause window`, and `toggles rebind gamepad`, which start the game again with other settings. `raw` compares the counts of the real mouse with the turned angle; move the mouse while it runs.

Other test aids (start level, logs, replays) are described in `docs/STATUS.md`.
