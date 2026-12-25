"""Seams between the strips of full-screen passes at a scaled resolution.

python tools/test/seams.py <replay exe> <recording> [scale]

The game copies and blurs the whole picture in strips 32 GS pixels wide that start half a pixel early. If
a scaled target covers more than the GS would, neighbouring strips blend twice and leave a line at every
32nd pixel. This replays a recording (MOH_GS_RECORD) that has such a pass, for example the opening jump of
level 1_1, and compares the strength of lines there with columns beside them. Exit code 1 = lines found.
Build the replay with tools/gsreplay.py --hw."""
import glob
import os
import subprocess
import sys
import tempfile

import numpy as np
from PIL import Image


def strength(path):
    """Median line strength at the borders of the strips, and beside them."""
    a = np.asarray(Image.open(path).convert('L')).astype(float)
    line = np.abs(a[:, 1:-1] - (a[:, :-2] + a[:, 2:]) / 2).mean(0)
    at = [round(32 * k * a.shape[1] / 640) for k in range(1, 20)]
    return (float(np.median([line[x - 3:x + 2].max() for x in at])),
            float(np.median([line[x - 20:x - 15].max() for x in at])))


def main():
    exe, log = sys.argv[1:3]
    scale = sys.argv[3] if len(sys.argv) > 3 else '3'
    bad = 0
    with tempfile.TemporaryDirectory(dir=os.path.dirname(os.path.abspath(exe))) as d:
        subprocess.run([os.path.abspath(exe), log, '-hw', scale, '-shot', d, '0-9'], check=True, stdout=subprocess.DEVNULL)
        shots = sorted(glob.glob(os.path.join(d, '*.ppm')))
        for f in shots:
            s, c = strength(f)
            ok = s < 2.0 * c + 0.2
            bad += not ok
            print(f"{'ok  ' if ok else 'FAIL'} {os.path.basename(f)}: line strength {s:.2f} at the strips, {c:.2f} beside them")
    sys.exit(1 if bad or not shots else 0)


main()
