"""Parallel native Windows x64 build script for moh-vanguard-recomp.

Auto-discovers clang (including winget LLVM-MinGW UCRT installs) and compiles
runtime/, hle/, src/, and all build/generated/recomp_*.c into build/moh_vanguard.exe.
"""
import glob
import os
import shutil
import subprocess
import sys
import time
from concurrent.futures import ThreadPoolExecutor, as_completed

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
BUILD = os.path.join(ROOT, "build")
OBJ_DIR = os.path.join(BUILD, "obj")
GEN_DIR = os.path.join(BUILD, "generated")
OUT_EXE = os.path.join(BUILD, "moh_vanguard.exe")

# System libraries of the Rust renderer (render/)
RENDER_LIBS = [
    "-luser32", "-lgdi32", "-lkernel32", "-lole32", "-loleaut32",
    "-lshell32", "-ladvapi32", "-lws2_32", "-lbcrypt", "-luserenv",
    "-lntdll", "-lpropsys", "-ldwmapi", "-luxtheme", "-limm32",
    "-lshcore", "-lcfgmgr32", "-lcomctl32", "-lwinmm", "-lruntimeobject",
    "-lncrypt", "-lcrypt32", "-lsecur32", "-lsynchronization", "-ldbghelp",
    "-lopengl32", "-ld3dcompiler", "-ldxgi", "-ld3d12",
]


def find_clang():
    c = shutil.which("clang")
    if c:
        return c
    # Search common winget / LLVM-MinGW paths
    local = os.environ.get("LOCALAPPDATA", "")
    candidates = glob.glob(os.path.join(local, "Microsoft", "WinGet", "Packages", "*LLVM-MinGW*", "*", "bin", "clang.exe"))
    candidates += glob.glob(os.path.join(local, "Microsoft", "WinGet", "Links", "clang.exe"))
    candidates += [r"C:\Program Files\LLVM\bin\clang.exe"]
    for p in candidates:
        if os.path.isfile(p):
            return p
    return None


def main():
    clang = find_clang()
    if not clang:
        print("ERROR: clang not found. Install LLVM-MinGW or add clang to PATH.", file=sys.stderr)
        sys.exit(1)

    os.makedirs(OBJ_DIR, exist_ok=True)
    sources = [
        os.path.join(ROOT, "runtime", "ee_mem.c"),
        os.path.join(ROOT, "runtime", "ee_ops.c"),
        os.path.join(ROOT, "runtime", "ee_mmi.c"),
        os.path.join(ROOT, "runtime", "moh_config.c"),
        os.path.join(ROOT, "runtime", "moh_clock.c"),
        os.path.join(ROOT, "runtime", "ee_window.c"),
        os.path.join(ROOT, "hle", "kernel.c"),
        os.path.join(ROOT, "hle", "iso9660.c"),
        os.path.join(ROOT, "hle", "sif.c"),
        os.path.join(ROOT, "hle", "input.c"),
        os.path.join(ROOT, "hle", "first_run.c"),
        os.path.join(ROOT, "hle", "widescreen.c"),
        os.path.join(ROOT, "hle", "menu_keys.c"),
        os.path.join(ROOT, "hle", "menu_mouse.c"),
        os.path.join(ROOT, "hle", "memcard.c"),
        os.path.join(ROOT, "hle", "audio.c"),
        os.path.join(ROOT, "hle", "iop.c"),
        os.path.join(ROOT, "hle", "spu2.c"),
        os.path.join(ROOT, "hle", "ipu.c"),
        os.path.join(ROOT, "gs", "gs.c"),
        os.path.join(ROOT, "gs", "gs_async.c"),
        os.path.join(ROOT, "gs", "vif1.c"),
        os.path.join(ROOT, "gs", "vu1.c"),
        os.path.join(ROOT, "gs", "vu1_jit.c"),
        os.path.join(ROOT, "gs", "vif0.c"),
        os.path.join(ROOT, "gs", "vu0.c"),
        os.path.join(ROOT, "src", "main.c"),
        os.path.join(ROOT, "src", "disc.c"),
        os.path.join(GEN_DIR, "recomp_table.c"),
    ] + sorted(glob.glob(os.path.join(GEN_DIR, "recomp_*.c")))
    # Deduplicate recomp_table.c
    seen = set()
    unique_sources = []
    for s in sources:
        ns = os.path.normpath(s)
        if ns not in seen:
            seen.add(ns)
            unique_sources.append(ns)

    includes = [
        f"-I{os.path.join(ROOT, 'runtime')}",
        f"-I{os.path.join(ROOT, 'hle')}",
        f"-I{os.path.join(ROOT, 'gs')}",
        f"-I{GEN_DIR}",
    ]
    render_lib_gnullvm = os.path.join(ROOT, "render", "target", "x86_64-pc-windows-gnullvm", "release", "libmoh_render.a")
    render_lib_default = os.path.join(ROOT, "render", "target", "release", "libmoh_render.a")
    render_lib = render_lib_gnullvm if os.path.isfile(render_lib_gnullvm) else render_lib_default
    has_render = os.path.isfile(render_lib)

    # -O2 (was -O1): a few percent faster recompiled code for ~10-20% longer full builds; the
    # software rasterizer (gs/gs.c) measures the same at -O1..-O3 (tools/gsbench.py).
    # MOH_OPT overrides the level (e.g. MOH_OPT=-O1 for a faster debug build) and
    # MOH_EXTRA_CFLAGS appends flags (keep -ffp-contract=off with -march=native: FMA changes floats).
    opt = os.environ.get("MOH_OPT", "-O2")
    # x86-64-v2 = SSE4.1/4.2 (every x64 CPU since about 2009); no FMA, which would change floats.
    cflags = ["-std=c11", opt, "-march=x86-64-v2", "-ffp-contract=off", "-Wno-unused-label", "-Wno-unused-variable", "-Wno-shift-count-overflow"] + includes
    cflags += os.environ.get("MOH_EXTRA_CFLAGS", "").split()
    if has_render:
        cflags.append("-DMOH_HAS_WGPU_RENDER=1")

    # Objects built with other flags are stale: rebuild everything when the flags change.
    # Header dependencies are not tracked per file: touching runtime/, hle/ or gs/ *.h rebuilds
    # all (ee_mem.h / ee_cop2.h are inlined into every recompiled unit).
    stamp_path = os.path.join(OBJ_DIR, "cflags.stamp")
    flag_sig = " ".join(cflags)
    old_sig = open(stamp_path).read() if os.path.isfile(stamp_path) else ""
    header_mtime = max([os.path.getmtime(h) for h in glob.glob(os.path.join(ROOT, "runtime", "*.h"))] +
                       [os.path.getmtime(h) for h in glob.glob(os.path.join(ROOT, "hle", "*.h"))] +
                       [os.path.getmtime(h) for h in glob.glob(os.path.join(ROOT, "gs", "*.h"))] +
                       [os.path.getmtime(h) for h in glob.glob(os.path.join(ROOT, "src", "*.h"))] + [0])
    force_all = old_sig != flag_sig

    print(f"Compiler : {clang}")
    print(f"Units    : {len(unique_sources)} C files")
    t0 = time.time()

    objs = []
    errors = []

    def compile_one(src):
        base = os.path.splitext(os.path.basename(src))[0]
        obj = os.path.join(OBJ_DIR, base + ".o")
        # Incremental skip if .o exists and is newer than .c
        if (not force_all and os.path.isfile(obj) and os.path.getmtime(obj) >= os.path.getmtime(src)
                and os.path.getmtime(obj) >= header_mtime):
            return src, obj, 0, ""
        cmd = [clang, "-c", src, "-o", obj] + cflags
        if base.startswith("recomp_"):
            # Guest floats round toward zero (ee_fpu_set_host_mode): no folding in nearest mode.
            cmd.append("-frounding-math")
        res = subprocess.run(cmd, capture_output=True, text=True)
        return src, obj, res.returncode, res.stderr

    # MOH_JOBS limits the number of compilers running at once.
    workers = max(1, int(os.environ.get("MOH_JOBS") or min(os.cpu_count() or 4, 8)))
    with ThreadPoolExecutor(max_workers=workers) as ex:
        futs = [ex.submit(compile_one, s) for s in unique_sources]
        done = 0
        for fut in as_completed(futs):
            src, obj, rc, err = fut.result()
            done += 1
            if rc != 0:
                errors.append((src, err))
                print(f"FAIL [{done}/{len(unique_sources)}] {os.path.basename(src)}:\n{err[:600]}")
            else:
                objs.append(obj)
                if done % 10 == 0 or done == len(unique_sources):
                    print(f"  Compiled {done}/{len(unique_sources)} ({time.time() - t0:.1f}s)")

    if not errors:
        with open(stamp_path, "w") as sf:
            sf.write(flag_sig)

    if errors:
        print(f"Build FAILED with {len(errors)} error(s).", file=sys.stderr)
        sys.exit(1)

    # Icon, and a manifest that makes UTF-8 the code page of file names
    res_dir, res_obj = os.path.join(ROOT, "res"), os.path.join(OBJ_DIR, "game_res.o")
    windres = os.path.join(os.path.dirname(clang), "llvm-windres.exe")
    res = subprocess.run([windres if os.path.isfile(windres) else "windres", "game.rc", res_obj], cwd=res_dir, capture_output=True, text=True)
    if res.returncode != 0:
        print("RESOURCES FAILED:\n" + res.stderr[:2000], file=sys.stderr)
        sys.exit(1)
    objs.append(res_obj)

    print(f"Linking {OUT_EXE}...")
    link_cmd = [clang, "-o", OUT_EXE, "-static-libgcc"] + objs
    if has_render:
        print(f"  + Native Rust wgpu (DX12/Vulkan) renderer: {render_lib}")
        link_cmd += [render_lib] + RENDER_LIBS
    link_cmd += ["-lwinmm", "-lbcrypt", "-lm"]
    res = subprocess.run(link_cmd, capture_output=True, text=True)
    if res.returncode != 0:
        print("LINK FAILED:\n" + res.stderr[:2000], file=sys.stderr)
        sys.exit(1)

    print(f"SUCCESS: {OUT_EXE} built in {time.time() - t0:.1f}s!")


if __name__ == "__main__":
    main()
