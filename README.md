# moh-vanguard-recomp

Static MIPS R5900 -> C11 recompiler and native Windows x64 runtime for **Medal of Honor: Vanguard (USA, `SLUS_215.97`)**, inspired by `downhill-revived`.

> **Legal Notice:** Bring your own legally dumped `Medal of Honor - Vanguard (USA).iso`. No copyrighted game binaries, assets, IRX modules, or extracted files are committed to this repository.

## Architecture

| Subsystem | Files | Description |
|---|---|---|
| **ISO Extractor** | `tools/extract_iso.py` | Extracts `SYSTEM.CNF`, `MOH5RDVD.ELF`, `EAGLRM.O`, `SNDDRV.IRX`, `GAME.CFG`, `VERSION.XML` from the user's ISO into `build/extracted/`. |
| **ELF Analyzer** | `tools/analyze_elf.py` | Partitions `MOH5RDVD.ELF` (4.08 MB `.text`, 1,019,420 MIPS R5900 instructions) into **19,725 functions** with branch-span protection, vtable/callback discovery, and 154 Sony SDK 2.8.0 syscall stubs. |
| **Static Recompiler** | `tools/recomp.py` | Translates all 19,725 MIPS R5900 functions into 50 chunked C11 translation units (`build/generated/recomp_000.c`..`049.c`) + binary-search indirect dispatcher (`recomp_table.c`). |
| **EE CPU + MMI + VU0 Runtime** | `runtime/ee_ctx.h`, `ee_mem.c`, `ee_ops.c` | 32 MB guest EE RAM + 16 KB Scratchpad, unaligned loads/stores, EE hardware timers T0–T3 (`QueryPerformanceCounter`), DMAC Ch1/Ch2, VU0 macro vector/matrix ops, and 128-bit MMI SIMD ops. |
| **EE Kernel & Multithreading HLE** | `hle/kernel.c` | Cooperative Windows Fiber scheduler (`CreateThread`/`StartThread`/`SleepThread`/`SetAlarm`/`CreateSema`/`WaitSema`/`SignalSema`), INTC/DMAC dispatch, and 100 Hz Timer 1 + VBlank + EAGL VBlank tick thread. |
| **IOP / SIF / ISO9660 / Audio HLE** | `hle/iso9660.c`, `hle/sif.c` | Direct ISO9660 reader (324 files indexed), PS2 SDK 2.8.0 `FILEIO` (`0x80000001`), `CDVD`, `IOPHEAP`, `LOADFILE`, `MTAPMAN`, `MCSERV`, `PADMAN`, and EA Sound 9 `SNDDRV` (`0x00534E44`) HLE. |
| **VIF1 + VU1 + GS Pipeline** | `gs/vif1.c`, `gs/vu1.c`, `gs/gs.c` | Full VIF1 DMA chain + `UNPACK`/`MPG`/`DIRECT`/`MSCAL` decoder, 16 KB VU1 microcode interpreter with `XGKICK`, and 4 MB VRAM GS rasterizer (`TEX0_1` PSMCT32/16/PSMT8/PSMT4 + CLUT, `UV`/`ST`, 32-bit Z-buffer, `ALPHA_1` blending, barycentric triangles). |
| **Native GPU Presenter & FPS Input** | `render/src/lib.rs`, `hle/input.c` | Rust `wgpu 24` + `winit 0.30` static library (`libmoh_render.a`) presenting on **Vulkan / Direct3D 12** with keyboard and mouse input. `hle/input.c` adds XInput gamepads and direct mouse look. |
| **Hardware GS renderer** | `gs/gs_hw_front.h`, `render/src/gs_hw.rs`, `render/src/gs_hw.wgsl` | Default in window mode: draws the GS primitives on the GPU at window resolution with MSAA and anisotropic filtering. The software rasterizer in `gs/gs.c` is the reference and the fallback. |
| **Window, Presenter & FPS Input** | `render/src/lib.rs`, `render/src/present.rs`, `hle/input_fps.h` | Rust `wgpu 24` + `winit 0.30` static library (`libmoh_render.a`) presenting on **Vulkan / Direct3D 12** with live 100 Hz PC **Mouse & Keyboard** FPS controls (`WASD`, mouse look, LMB/RMB, Space/R/E/Esc/Enter). |

## Building & Running (Windows x64)

### Prerequisites
- Python 3.10+
- LLVM-MinGW UCRT (`clang`)
- Rust (`cargo`) with target `x86_64-pc-windows-gnullvm`
- Your own `Medal of Honor - Vanguard (USA).iso` placed in the parent directory (`../Medal of Honor - Vanguard (USA).iso`).

### Step 1 — Build the Native Rust GPU Renderer (`libmoh_render.a`)
```powershell
$llvmBin = (Get-ChildItem "$env:LOCALAPPDATA\Microsoft\WinGet\Packages\*LLVM-MinGW*" -Directory | Select-Object -First 1 | Get-ChildItem -Directory | Select-Object -First 1).FullName + "\bin"
$env:CARGO_TARGET_X86_64_PC_WINDOWS_GNULLVM_LINKER = "$llvmBin\x86_64-w64-mingw32-clang.exe"
$env:CARGO_TARGET_X86_64_PC_WINDOWS_GNULLVM_AR = "$llvmBin\llvm-ar.exe"
Set-Location render
cargo build --release --target x86_64-pc-windows-gnullvm
```

On a host toolchain `stable-x86_64-pc-windows-gnu`, a from-scratch build (empty `render/target`)
also links host build scripts (`proc-macro2`, `serde_core`, ...) for `x86_64-pc-windows-gnu`.
Cargo then uses the first `x86_64-w64-mingw32-gcc` on `PATH`. When that is LLVM-MinGW's clang
wrapper, the link fails with `unable to find library -lgcc_eh`. Point the host linker at the
Rust toolchain's own self-contained gcc before `cargo build`:
```powershell
$env:CARGO_TARGET_X86_64_PC_WINDOWS_GNU_LINKER = "$(rustc --print sysroot)\lib\rustlib\x86_64-pc-windows-gnu\bin\self-contained\x86_64-w64-mingw32-gcc.exe"
```

### Step 2 — Extract, Analyze, Recompile & Build Standalone EXE
```powershell
python tools\extract_iso.py
python tools\analyze_elf.py
python tools\recomp.py
python tools\build.py
```

### Step 3: Run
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
the save question, then **Single Player**. The screen shows which PlayStation button does what;
the table below gives the key for each button.

## Controls

The keys depend on what the game is doing. In a level the mouse is captured; as soon as a menu
or dialog opens, the menu keys apply and the pointer is free. The window title lists the
important ones.

### In a level

| Action | Keyboard / mouse | PS2 button | XInput gamepad |
|---|---|---|---|
| Move | W A S D | left stick | left stick |
| Look | mouse (arrow keys also work) | right stick | right stick |
| Fire, throw the grenade in hand | left click | R1 | RB |
| Aim (hold) | right click | L1 | LB |
| Take a grenade (then fire to throw) | G or mouse Forward | R2 | RT |
| Reload, use, answer an on-screen X prompt | R, E or F | Cross | A |
| Jump, stand up | Space | Triangle | Y |
| Crouch | C or left Ctrl | Square | X |
| Change weapon | Q or mouse wheel | Circle | B |
| Sprint (hold) | left Shift | L2 / L3 | LT / left stick click |
| Melee | V or mouse Back | R3 | right stick click |
| Select button | Tab | Select | Back |
| D-pad up, right, down, left | 1, 2, 3, 4 | D-pad | D-pad |
| Pause (objectives, options, restart, quit) | Esc, Enter or P | Start | Start |

### In menus and dialogs

| PS2 button | Keyboard / mouse | XInput gamepad |
|---|---|---|
| Cross (usually confirm) | Enter, Space or left click | A |
| Triangle (usually back) | Esc, Backspace or right click | Y |
| Circle | C | B |
| Square | R | X |
| D-pad | arrow keys, W A S D, mouse wheel | D-pad |
| Start | P | Start |

Some dialogs use Circle for "Yes" and Cross for "No": follow the symbols on the screen.

### Window

F11: full screen. F1 or middle click: free the mouse, or capture it again.

These assignments belong to the game's default controller setup. If you change the button or
stick layout in the game's options, the actions move with it.

### Two players

Multiplayer is split screen and starts with two or more players. Two gamepads are controllers 1
and 2, and keyboard and mouse always share controller 1. To play keyboard and mouse against one
gamepad, set `MOH_PAD_PLAYER=2`. The multitap (players 3 and 4) is not emulated.

### Settings (environment variables)

| Variable | Effect |
|---|---|
| `MOH_MOUSE_SENS=1.5` | mouse speed factor, on top of the X/Y sensitivity in the game's options |
| `MOH_PAD_TRIGGERS=1` | fire and aim on RT and LT, grenade and sprint on RB and LB |
| `MOH_PAD_PLAYER=2` | the first gamepad is player 2 |
| `MOH_MEMCARD_DIR=<folder>` | another place for saved games |
| `MOH_AUDIO_DEVICE=0` | no sound output |
| `MOH_FMV=0` | skip the movies |

Example: `$env:MOH_MOUSE_SENS = "1.5"; .\build\moh_vanguard.exe`

Test aids (start level, scripts, logs) are described in `docs/STATUS.md`.
### Graphics settings
In `moh.ini` next to the exe (`name = value`), or as environment variables `MOH_<NAME>`:

| Setting | Values (default first) | Meaning |
|---|---|---|
| `renderer` | `hw`, `sw` | GPU renderer, or the software rasterizer (640x448) |
| `scale` | `window`, `1` .. `8` | internal resolution: the picture size in the window, or a multiple of 640x448 |
| `aa` | `4`, `2`, `8`, `off` | MSAA samples of the 3D scene (as far as the GPU supports them) |
| `anisotropy` | `8`, `1` .. `16` | anisotropic filtering with generated mipmaps; `1` = plain bilinear without mipmaps as on the PS2 |
| `aspect` | `16:9`, `21:9`, `4:3`, a number | the finished frame is stretched to this shape, bars fill the rest of the window |
| `window_size` | `1600x900`, `<w>x<h>` | picture area of the window at start |
| `vsync` | `1`, `0` | |
| `backend` | `auto`, `vulkan`, `dx12`, `gdi` | graphics API; `gdi` uses no GPU at all (software renderer), which is also what happens when no GPU API starts |

## Controls (Mouse & Keyboard)
- **W / A / S / D**: Move (Left Analog Stick)
- **Mouse Motion**: Look / Aim (Right Analog Stick + raw delta accumulator)
- **Left Click / Right Click**: Fire (`R1`) / Aim Down Sights (`L1`)
- **Space / R / E / C**: Jump (`Cross`) / Reload (`Square`) / Use (`Triangle`) / Crouch (`Circle`)
- **Enter / Esc**: `Start` / `Select`

## Settings
Put `name = value` lines in `moh.ini` next to the exe, or set `MOH_<NAME>` in the environment.

- `fps`: `60` (default), `30` (the original frame rate) or `display` (60 for now). The game runs at the same
  speed at each value, also when the PC cannot hold it.
