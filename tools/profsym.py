"""Symbolize a sampling-profile dump written by the script command "prof dump <path>".

usage: python tools/profsym.py <dump.txt> [exe] [top_n]
Maps each sampled RVA to the enclosing symbol from llvm-nm and prints the hottest functions.
"""
import bisect
import collections
import glob
import os
import shutil
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))


def find_nm():
    nm = shutil.which("llvm-nm")
    if nm:
        return nm
    local = os.environ.get("LOCALAPPDATA", "")
    c = glob.glob(os.path.join(local, "Microsoft", "WinGet", "Packages", "*LLVM-MinGW*", "*", "bin", "llvm-nm.exe"))
    return c[0] if c else "llvm-nm"


def main():
    dump = sys.argv[1]
    exe = sys.argv[2] if len(sys.argv) > 2 else os.path.join(ROOT, "build", "moh_vanguard.exe")
    top = int(sys.argv[3]) if len(sys.argv) > 3 else 40
    out = subprocess.run([find_nm(), "-n", exe], capture_output=True, text=True).stdout
    addrs, names = [], []
    image_base = 0x140000000
    for line in out.splitlines():
        p = line.split()
        if len(p) != 3 or p[1] not in "tT":
            continue
        addrs.append(int(p[0], 16) - image_base)
        names.append(p[2])
    hist = collections.Counter()
    total = 0
    with open(dump) as f:
        for line in f:
            if line.startswith("#"):
                print(line.strip())
                continue
            parts = line.split()
            rva, cnt = int(parts[0], 16), int(parts[1])
            if len(parts) > 2:  # outside the exe: module!offset (bucketed per module)
                name = "[%s]" % parts[2].split("!")[0]
            else:
                i = bisect.bisect_right(addrs, rva) - 1
                name = names[i] if i >= 0 and rva - addrs[i] < 0x100000 else "?%X" % rva
            hist[name] += cnt
            total += cnt
    print("total samples in image/other: %d" % total)
    cats = collections.Counter()
    for n, c in hist.items():
        if n.startswith("fn_") or n.startswith("moh_entry"):
            cats["guest fn_*"] += c
        elif n.startswith("gs_") or "raster" in n or "draw" in n:
            cats["gs.c"] += c
        elif n.startswith("vu1") or n.startswith("vif1"):
            cats["vu1/vif1"] += c
        elif n.startswith("ee_"):
            cats["ee runtime"] += c
        else:
            cats[n if n.startswith("?") else "other: " + n] += c
    for n, c in hist.most_common(top):
        print("%6.2f%% %7d  %s" % (100.0 * c / max(total, 1), c, n))
    print("--- categories (approx by name prefix) ---")
    for n, c in cats.most_common(25):
        print("%6.2f%% %7d  %s" % (100.0 * c / max(total, 1), c, n))


if __name__ == "__main__":
    main()
