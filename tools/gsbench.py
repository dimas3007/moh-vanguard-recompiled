"""Build and run the software-rasterizer micro-benchmark (tools/gsbench.c + gs/gs.c).

usage: python tools/gsbench.py [iterations] [-- extra clang flags...]
  e.g. python tools/gsbench.py 30
       python tools/gsbench.py 30 -- -O3 -march=native -ffp-contract=off
Without extra flags it uses the same optimization flags as tools/build.py (MOH_OPT /
MOH_EXTRA_CFLAGS). Prints best/mean ms per pass of one synthetic level frame and ns/pixel.
"""
import os
import subprocess
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import build  # noqa: E402

ROOT = build.ROOT


def main():
    args = sys.argv[1:]
    extra = []
    if "--" in args:
        i = args.index("--")
        extra = args[i + 1:]
        args = args[:i]
    iters = args[0] if args else "20"
    clang = build.find_clang()
    if not extra:
        extra = [os.environ.get("MOH_OPT", "-O2")] + os.environ.get("MOH_EXTRA_CFLAGS", "").split()
    out = os.path.join(build.BUILD, "gsbench.exe")
    os.makedirs(build.BUILD, exist_ok=True)
    cmd = [clang, "-std=c11", "-march=x86-64-v2", "-ffp-contract=off", "-Wno-unused-label", "-Wno-unused-variable", "-Wno-shift-count-overflow",
           f"-I{os.path.join(ROOT, 'runtime')}", f"-I{os.path.join(ROOT, 'gs')}", f"-I{os.path.join(ROOT, 'hle')}",
           os.path.join(ROOT, "tools", "gsbench.c"), os.path.join(ROOT, "gs", "gs.c"), "-o", out] + extra
    r = subprocess.run(cmd, capture_output=True, text=True)
    if r.returncode != 0:
        print(r.stderr)
        sys.exit(1)
    print("flags:", " ".join(extra))
    sys.stdout.flush()
    subprocess.run([out, iters] + args[1:])


if __name__ == "__main__":
    main()
