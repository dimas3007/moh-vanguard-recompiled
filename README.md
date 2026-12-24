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
| **Native GPU Presenter & FPS Input** | `render/src/lib.rs`, `hle/input_fps.h` | Rust `wgpu 24` + `winit 0.30` static library (`libmoh_render.a`) presenting on **Vulkan / Direct3D 12** with live 100 Hz PC **Mouse & Keyboard** FPS controls (`WASD`, mouse look, LMB/RMB, Space/R/E/Esc/Enter). |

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

### Step 3 — Run
```powershell
# Native GPU Window (Vulkan / Direct3D 12) with Mouse & Keyboard FPS controls:
.\build\moh_vanguard.exe

# Headless verification mode (dumps build/frame.ppm):
.\build\moh_vanguard.exe --headless
```

## Controls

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
| Give the pointer back | F1 or middle button; click to return | `bind_free_mouse` |

Menus: arrows, W A S D or the wheel to choose, Enter, Space or left click to accept, Escape or right click to go back. The pointer does not choose menu entries. Escape in the pause menu does nothing in the original game either; choose Resume.

On-screen texts name the bound key while the keyboard or mouse is in use and show the PS2 buttons after gamepad input. An XInput gamepad works at the same time with the original layout.

### Settings: `moh.ini`

The window build writes `moh.ini` next to the exe on its first start, with every setting and its default as a comment. Take the `#` away to change one. A key list looks like `bind_melee = f, v, mouse4`. The environment variable `MOH_<NAME>` (for example `MOH_SENSITIVITY`) wins over the file.

At `sensitivity = 1` one mouse count turns 0.0012 radian (0.069 degrees) in both directions, whatever the frame rate, times the look speed option of the game and, when aiming, times the zoom.

### Input tests

`--script <file>` accepts `key <name> down|up|<ms>`, `wheel <n>`, `motion <dx> <dy>`, `focuslost` and `player` (prints position, view angles, stance, weapon). They use the entry points the window uses. Add `--window` to keep the window; `MOH_WINDOW_BACKGROUND=1` opens it without taking the focus or the pointer.

