"""Build tools/gsreplay.c against a gs.c and optionally run it on a recorded GS log.

usage: python tools/gsreplay.py [--hw] [--gs path/to/gs.c] [--out exe] [log [gsreplay args...]]
  Record a log with MOH_GS_RECORD=<file> (see gs/gs.c), then compare two gs.c versions:
    git show main:gs/gs.c > old_gs.c
    python tools/gsreplay.py --gs old_gs.c --out old.exe  log > old.txt
    python tools/gsreplay.py                --out new.exe  log > new.txt
    fc old.txt new.txt      (every flip line must match; timings are on the summary line)
--hw links the hardware renderer (render/, see README) for the -hw option of gsreplay.c.
Uses the same optimization flags as tools/build.py (MOH_OPT / MOH_EXTRA_CFLAGS).
"""
import os
import subprocess
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import build  # noqa: E402

ROOT = build.ROOT


def main():
    args = sys.argv[1:]
    gs_c = os.path.join(ROOT, "gs", "gs.c")
    out = os.path.join(build.BUILD, "gsreplay.exe")
    hw = False
    while args and args[0].startswith("--"):
        if args[0] == "--hw":
            hw = True; args = args[1:]
            continue
        if args[0] == "--gs":
            gs_c = os.path.abspath(args[1]); args = args[2:]
        elif args[0] == "--out":
            out = os.path.abspath(args[1]); args = args[2:]
        else:
            break
    clang = build.find_clang()
    extra = [os.environ.get("MOH_OPT", "-O2")] + os.environ.get("MOH_EXTRA_CFLAGS", "").split()
    os.makedirs(os.path.dirname(out), exist_ok=True)
    cmd = [clang, "-std=c11", "-Wno-unused-label", "-Wno-unused-variable", "-Wno-shift-count-overflow",
           f"-I{os.path.join(ROOT, 'runtime')}", f"-I{os.path.join(ROOT, 'gs')}", f"-I{os.path.join(ROOT, 'hle')}",
           f'-DGS_C="{gs_c.replace(os.sep, "/")}"',
           os.path.join(ROOT, "tools", "gsreplay.c"), "-o", out] + extra
    if hw:
        lib = os.path.join(ROOT, "render", "target", "x86_64-pc-windows-gnullvm", "release", "libmoh_render.a")
        cmd += ["-DGS_HAVE_HW=1", os.path.join(ROOT, "runtime", "moh_config.c"), lib] + build.RENDER_LIBS
    cmd += ["-lwinmm"]
    r = subprocess.run(cmd, capture_output=True, text=True)
    if r.returncode != 0:
        print(r.stderr)
        sys.exit(1)
    if args:
        sys.stdout.flush()
        sys.exit(subprocess.run([out] + args).returncode)


if __name__ == "__main__":
    main()
