"""Compare the pictures the emulated IPU produced with ffmpeg's decode of the same .MPC file.

Usage: python tools/moviecmp.py <dump.rgb> <movie.mpc> [first dump picture] [WxH]
The dump comes from MOH_IPU_DUMP=<dump.rgb> (see hle/ipu.c). Pictures are matched in order; a
picture the player skipped is searched for in the next few reference frames. Prints the pictures
with a macroblock that differs by more than 4 (two steps of Cb, the rounding
limit between IDCTs) and a summary. Needs numpy and ffmpeg.
"""
import subprocess
import sys

import numpy as np

dump, movie = sys.argv[1:3]
first = int(sys.argv[3]) if len(sys.argv) > 3 else 0
w, h = (int(v) for v in sys.argv[4].split("x")) if len(sys.argv) > 4 else (640, 448)
mw, mh = w // 16, h // 16
size = w * h * 3 // 2
ff = subprocess.Popen(["ffmpeg", "-v", "error", "-i", movie, "-f", "rawvideo", "-pix_fmt", "yuv420p", "-"],
                      stdout=subprocess.PIPE)


def reference():
    """Next reference picture through the IPU's CSC formula, as column-major macroblocks."""
    raw = ff.stdout.read(size)
    if len(raw) < size:
        return None
    f = np.frombuffer(raw, np.uint8).astype(np.int32)
    y = f[:w * h].reshape(h, w)
    u = f[w * h:w * h * 5 // 4].reshape(h // 2, w // 2).repeat(2, 0).repeat(2, 1) - 128
    v = f[w * h * 5 // 4:].reshape(h // 2, w // 2).repeat(2, 0).repeat(2, 1) - 128
    lum = np.maximum(y - 16, 0) * 0x95 + 64
    rgb = np.stack([(lum + v * 0xCC) >> 7, (lum - v * 0x68 - u * 0x32) >> 7, (lum + u * 0x102) >> 7], 2)
    return np.clip(rgb, 0, 255).reshape(mh, 16, mw, 16, 3).transpose(2, 0, 1, 3, 4).astype(np.int16)


pics = np.memmap(dump, np.uint8, "r")
pics = pics[:len(pics) // (w * h * 3) * (w * h * 3)].reshape(-1, mw, mh, 16, 16, 3)
queue, base, bad, worst, skipped, total, n = [], 0, 0, 0, 0, 0.0, 0
for i in range(first, len(pics)):
    while len(queue) < 6:
        r = reference()
        if r is None:
            break
        queue.append(r)
    if not queue:
        break
    a = pics[i].astype(np.int16)
    err = []
    for r in queue:
        err.append(np.abs(a - r).mean())
        if err[-1] < 0.02:
            break
    k = int(np.argmin(err))
    d = np.abs(a - queue[k])
    mbs = int((d.max((2, 3, 4)) > 4).sum())
    n += 1
    total += err[k]
    worst = max(worst, int(d.max()))
    skipped += k
    if mbs:
        bad += 1
        if bad <= 20:
            print("picture %d (reference %d): mean %.3f max %d, %d macroblocks off" % (i, base + k, err[k], d.max(), mbs))
    del queue[:k + 1]
    base += k + 1
print("%d pictures compared, %d with errors, %d reference pictures skipped, mean error %.4f, max %d; %d pictures in dump"
      % (n, bad, skipped, total / max(n, 1), worst, len(pics)))
