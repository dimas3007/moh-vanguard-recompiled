"""Bit-exactness and race test for the GS rasterizer on synthetic GIF traffic.

usage: python tools/test/gsfuzz.py <old gs.c> [--seeds a-b] [--flips n] [--dir tmp] [--keep]
                                   [--dump flip,flip] [--new gs.c] [--variants t0,sim4a,...]
                                   [--scenes world,rtt,...]
  Generates one GS log per seed (the format of MOH_GS_RECORD, see gs/gs.c) with the cases that
  recorded gameplay may lack: textured/gouraud/fogged triangles, strips and fans, lines, points,
  every frame, Z and texture format, dithering, DATE, all AFAIL modes, SCANMSK, FBMSK, TEXA, all
  wrap modes, textures and CLUTs read from render targets, a primitive that samples its own output,
  frame and Z that overlap, uploads interleaved with draws, local copies, buffers that wrap around
  VRAM, and batches long enough to fill the command queue and the state arena.
  Each log is replayed (tools/gsreplay.c) by <old gs.c> and by gs/gs.c with 0..8 threads, thread
  restarts, and the deterministic worker-order simulation (-sim). Every flip line must match.
"""
import os
import random
import struct
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))

CT = [0x00, 0x01, 0x02, 0x0A]
ZT = [0x30, 0x31, 0x32, 0x3A]
TEXPSM = [0x00, 0x01, 0x02, 0x0A, 0x13, 0x14, 0x1B, 0x24, 0x2C, 0x30, 0x31, 0x32, 0x3A]
INDEXED = (0x13, 0x14, 0x1B, 0x24, 0x2C)
BPP = {0x00: 32, 0x30: 32, 0x01: 24, 0x31: 24, 0x02: 16, 0x0A: 16, 0x32: 16, 0x3A: 16,
       0x13: 8, 0x1B: 8, 0x14: 4, 0x24: 4, 0x2C: 4}


def f32(x):
    return struct.unpack("<I", struct.pack("<f", x))[0]


class Gen:
    def __init__(self, seed, f):
        self.r = random.Random(seed)
        self.f = f
        self.regs = []
        self.trx_left = 0

    # ---- records ----
    def ad(self, reg, val):
        self.regs.append(struct.pack("<QQ", val & 0xFFFFFFFFFFFFFFFF, reg))

    def flush(self, path=None):
        """Send the pending registers as PACKED A+D packets (PATH1 or PATH3 record)."""
        while self.regs:
            part, self.regs = self.regs[:0x7000], self.regs[0x7000:]
            data = struct.pack("<QQ", len(part) | (1 << 15) | (1 << 60), 0xE) + b"".join(part)
            kind = path or self.r.choice(b"FFK")
            self.f.write(struct.pack("<BI", kind, len(data) // 16) + data)

    def image(self, data):
        self.flush()
        data += b"\0" * (-len(data) % 16)
        while data:
            part, data = data[:16 * 0x7000], data[16 * 0x7000:]
            pkt = struct.pack("<QQ", (len(part) // 16) | (1 << 15) | (2 << 58), 0) + part
            self.f.write(struct.pack("<BI", ord("F"), len(pkt) // 16) + pkt)

    def flip(self, fbp, fbw, psm):
        self.flush()
        self.f.write(struct.pack("<BIQ", ord("P"), 0x12000090, fbp | (fbw << 9) | (psm << 15)))

    # ---- transfers ----
    def upload(self, bp, bw, psm, x, y, w, h, split=None):
        n = (w * h * BPP[psm] + 7) // 8
        mode = self.r.randrange(4)
        if mode == 0:
            data = self.r.randbytes(n)
        else:  # smoother data: visible structure, alpha near the test references
            unit = self.r.randbytes(64) + bytes([0x80, 0x40, 0x80, 0x80]) * 16
            data = (unit * (n // len(unit) + 1))[:n]
        self.ad(0x50, (bp << 32) | (bw << 48) | (psm << 56))
        self.ad(0x51, (x << 32) | (y << 48))
        self.ad(0x52, w | (h << 32))
        self.ad(0x53, 0)
        if split:
            cut = (len(data) // 32) * 16
            self.image(data[:cut])
            split()
            self.image(data[cut:])
        else:
            self.image(data)

    def local_copy(self):
        r = self.r
        psm = r.choice(CT + [0x13, 0x14, 0x30])
        dpsm = psm if r.random() < 0.7 else r.choice(CT)
        self.ad(0x50, r.choice(self.pages) * 32 | (10 << 16) | (psm << 24) |
                (r.choice(self.pages) * 32 << 32) | (10 << 48) | (dpsm << 56))
        self.ad(0x51, r.randrange(64) | (r.randrange(64) << 16) | (r.randrange(64) << 32) | (r.randrange(64) << 48))
        self.ad(0x52, r.randrange(1, 200) | (r.randrange(1, 120) << 32))
        self.ad(0x53, 2)

    # ---- state ----
    def tex0(self, bp, bw, psm, lw, lh, tcc, tfx, cbp=0, cpsm=0, csm=0, csa=0, cld=0, ctx=0):
        self.ad(6 + ctx, bp | (bw << 14) | (psm << 20) | (lw << 26) | (lh << 30) | (tcc << 34) | (tfx << 35) |
                (cbp << 37) | (cpsm << 51) | (csm << 55) | (csa << 56) | (cld << 61))
        self.tw, self.th = 1 << lw, 1 << lh

    def frame(self, fbp, fbw, psm, msk=0, ctx=0):
        self.ad(0x4C + ctx, fbp | (fbw << 16) | (psm << 24) | (msk << 32))

    def zbuf(self, zbp, psm, msk, ctx=0):
        self.ad(0x4E + ctx, zbp | ((psm & 15) << 24) | (msk << 32))

    def scissor(self, x0, x1, y0, y1, ctx=0):
        self.ad(0x40 + ctx, x0 | (x1 << 16) | (y0 << 32) | (y1 << 48))

    def test(self, ctx=0, world=False):
        r = self.r
        if world:
            v = (r.choice([0, 1]) | (r.choice([1, 5, 6]) << 1) | (r.choice([0, 1, 64, 128]) << 4) |
                 (r.randrange(4) << 12) | (1 << 16) | (r.choice([2, 2, 2, 3, 1]) << 17))
        else:
            v = (r.randrange(2) | (r.randrange(8) << 1) | (r.choice([0, 1, 64, 127, 128, 255]) << 4) |
                 (r.randrange(4) << 12) | (int(r.random() < 0.3) << 14) | (r.randrange(2) << 15) |
                 (int(r.random() < 0.8) << 16) | (r.choice([0, 1, 1, 2, 2, 2, 3]) << 17))
        self.ad(0x47 + ctx, v)

    def alpha(self, ctx=0):
        r = self.r
        sel = r.choice([0x44, 0x48, 0x42, 0x68, 0x64, 0x54, r.randrange(256)])
        self.ad(0x42 + ctx, sel | (r.choice([0, 64, 128, 255]) << 32))

    def misc(self):
        r = self.r
        if r.random() < 0.3:
            self.ad(0x49, r.randrange(2))                      # PABE
        if r.random() < 0.3:
            self.ad(0x46, int(r.random() < 0.7))               # COLCLAMP
        if r.random() < 0.3:
            self.ad(0x4A, r.randrange(2)); self.ad(0x4B, r.randrange(2))  # FBA
        if r.random() < 0.4:
            self.ad(0x45, r.randrange(2)); self.ad(0x44, r.getrandbits(64))  # DTHE, DIMX
        if r.random() < 0.2:
            self.ad(0x22, r.choice([0, 0, 2, 3]))              # SCANMSK
        if r.random() < 0.4:
            self.ad(0x3B, r.randrange(256) | (r.randrange(2) << 15) | (r.randrange(256) << 32))  # TEXA
        self.ad(0x3D, r.getrandbits(24))                       # FOGCOL

    def clamp(self, ctx=0):
        r = self.r
        v = 0
        for sh, size in ((0, self.tw), (2, self.th)):
            m = r.choice([0, 0, 1, 1, 2, 3])
            a, b = sorted((r.randrange(size), r.randrange(size)))
            if m == 3:
                a = r.choice([7, 15, 31, 63]); b = r.randrange(0, 1024) & ~a & (size - 1)
            v |= m << sh
            v |= (a | (b << 10)) << (4 if sh == 0 else 24)
        self.ad(8 + ctx, v)

    def tex1(self, ctx=0):
        r = self.r
        self.ad(0x14 + ctx, r.randrange(2) | (r.randrange(2) << 5) | (r.randrange(6) << 6) |
                ((r.choice([0, 16, 0xFF0, 0xFC0]) & 0xFFF) << 32))

    def texture(self, bp, bw, psm, lw, lh, ctx=0, clut=None):
        """TEX0 for a texture at bp; indexed formats load a CLUT from a random palette."""
        r = self.r
        tfx = r.choice([0, 0, 0, 1, 2, 3])
        if psm in INDEXED:
            cpsm = r.choice([0, 0, 2, 0xA])
            csa = r.randrange(16) if psm in (0x14, 0x24, 0x2C) else 0
            self.tex0(bp, bw, psm, lw, lh, r.randrange(2), tfx, clut or r.choice(self.cluts), cpsm,
                      0, csa, 1 if clut else r.choice([1, 1, 1, 2, 3, 4, 5, 0]), ctx)
        else:
            self.tex0(bp, bw, psm, lw, lh, r.randrange(2), tfx, ctx=ctx)
        self.clamp(ctx)
        self.tex1(ctx)

    # ---- primitives ----
    def vertex(self, x, y, z, prim, kick=True, q=None):
        r = self.r
        col = r.getrandbits(32) if r.random() < 0.8 else 0x80808080
        if prim & 0x10:
            if prim & 0x100:
                self.ad(3, (int(x * 16 * self.us + self.uo) & 0x3FFF) | ((int(y * 16 * self.us) & 0x3FFF) << 16))
            else:
                q = q if q is not None else r.choice([1.0, 0.5, r.uniform(0.001, 4.0)])
                self.ad(2, f32((x * self.us + self.uo) / self.tw * q) | (f32(y * self.us / self.th * q) << 32))
        else:
            q = 1.0
        self.ad(1, col | (f32(q or 1.0) << 32))
        xx, yy = int((x + 1024) * 16) & 0xFFFF, int((y + 1024) * 16) & 0xFFFF
        fog = r.randrange(256)
        if r.random() < 0.3:
            self.ad(0x04 if kick else 0x0C, xx | (yy << 16) | ((z & 0xFFFFFF) << 32) | (fog << 56))
        else:
            self.ad(0x0A, fog << 56)
            self.ad(0x05 if kick else 0x0D, xx | (yy << 16) | ((z & 0xFFFFFFFF) << 32))

    def zval(self):
        r = self.r
        return r.choice([r.getrandbits(32), r.getrandbits(24), r.getrandbits(16), 0, 0xFFFFFF, 0xFFFFFFFF])

    def prims(self, n, w, h, flags=None, types=(3, 4, 5, 6, 0, 1, 2), big=0.3, ctx=0):
        r = self.r
        for _ in range(n):
            t = r.choice(types)
            fl = flags if flags is not None else (r.getrandbits(8) << 3)
            prim = (fl & 0x1F8 & ~0x80) | t | (ctx << 9)
            self.us = r.choice([1.0, 1.0, 0.5, 0.37, 2.0]); self.uo = r.choice([0, 0, 0.5, 8, -3.25])
            self.ad(0, prim)
            size = max(w, h) if r.random() < big else 40
            cx, cy = r.uniform(-20, w + 20), r.uniform(-20, h + 20)
            z0 = self.zval()
            flat = r.random() < 0.3
            cnt = {3: 3, 4: r.randrange(3, 12), 5: r.randrange(3, 9), 6: 2, 0: 1, 1: 2, 2: 4}[t]
            q = 1.0 if t == 6 else None
            for i in range(cnt):
                x, y = cx + r.uniform(-size, size), cy + r.uniform(-size, size)
                if t == 6 and r.random() < 0.6:
                    x, y = int(x), int(y)
                x = min(max(x, -1000), 2900); y = min(max(y, -1000), 2900)
                z = z0 if flat else (z0 + r.randrange(-60000, 60000)) & 0xFFFFFFFF
                self.vertex(x, y, z, prim, not (t in (4, 5) and r.random() < 0.05), q)

    # ---- scenes ----
    def begin(self):
        r = self.r
        self.f.write(b"I")
        self.pages = [0, 0x46, 0x8C, 0xD2, 0x118, 0x150, 0x180, 0x1A0, 0x1D0]
        self.cluts = [0x3F00 + 32 * i for i in range(4)] + [0x3F04, 0x3F1E]
        for c in (0, 1):
            self.ad(0x18 + c, (1024 * 16) | (1024 * 16 << 32))
            self.scissor(0, 639, 0, 447, c)
            self.frame(0, 10, 0, ctx=c); self.zbuf(0x8C, 0x31, 0, c)
        self.ad(0x1A, 1)
        self.ad(0x46, 1)
        self.ad(0x1C, 1)
        for c in self.cluts:
            self.upload(c, 1, 0, 0, 0, 16, 16)
        for p in self.pages[4:]:
            self.upload(p * 32, 10, 0, 0, 0, 256, 128)

    def scene_world(self):
        """Level-like: Z-tested fogged/textured triangle strips over a cleared target, then a HUD."""
        r = self.r
        zp = r.choice(ZT); fp = r.choice([0, 0, 1, 2, 0xA])
        self.frame(0, 10, fp); self.zbuf(0x8C, zp, 0); self.scissor(0, 639, 0, 447)
        self.ad(0x47, 0x30000); self.ad(0x45, int(fp in (2, 0xA))); self.ad(0x44, r.getrandbits(64))
        self.ad(0, 6); self.ad(1, 0x80402010)
        self.ad(5, 0x4000 | (0x4000 << 16)); self.ad(5, 0x6800 | (0x5C00 << 16))
        for _ in range(r.randrange(5, 15)):
            self.test(world=True); self.alpha(); self.ad(0x3D, r.getrandbits(24))
            self.texture(r.choice(self.pages[4:]) * 32, r.choice([4, 10]), r.choice(TEXPSM), r.randrange(4, 9), r.randrange(4, 9))
            self.zbuf(0x8C, zp, int(r.random() < 0.2))
            self.prims(r.randrange(3, 25), 640, 448, 0x18 | r.choice([0, 0x20, 0x40, 0x60]) | r.choice([0, 0x100]), (3, 4, 4, 5), 0.15)
        self.ad(0x47, 0x30000); self.zbuf(0x8C, zp, 1)
        self.prims(10, 640, 448, 0x150, (6,), 0.1)
        return 0, 10, fp

    def scene_formats(self):
        """Every register at random, two contexts."""
        r = self.r
        fp, fb, bw = 0, r.choice(self.pages[:4]), r.choice([1, 4, 10, 16])
        for _ in range(r.randrange(4, 14)):
            c = r.randrange(2)
            self.misc(); self.test(c); self.alpha(c)
            fp = r.choice(CT + CT + ZT)
            msk = r.choice([0, 0, 0, 0xFFFFFFFF, 0xFF000000, 0x00FFFFFF, r.getrandbits(32)])
            self.frame(fb if r.random() < 0.7 else r.choice(self.pages), bw, fp, msk, c)
            self.zbuf(r.choice(self.pages), r.choice(ZT), int(r.random() < 0.3), c)
            x0, y0 = r.randrange(0, 200), r.randrange(0, 200)
            self.scissor(x0, min(2047, x0 + r.randrange(0, 640)), y0, min(2047, y0 + r.randrange(0, 448)), c)
            self.texture(r.choice(self.pages) * 32 + r.choice([0, 0, 0, 5, 16]), r.choice([1, 2, 4, 5, 10]),
                         r.choice(TEXPSM), r.randrange(1, 10), r.randrange(1, 10), c)
            self.prims(r.randrange(1, 12), 640, 448, ctx=c)
        self.ad(0x22, 0); self.ad(0x49, 0); self.ad(0x46, 1)
        return fb, bw, fp if fp in CT else 0

    def scene_rtt(self):
        """Render to A, sample A (several formats) into B, back into A; feedback; CLUT from a target."""
        r = self.r
        a, b = r.sample(self.pages, 2)
        fmt = r.choice(CT)
        self.scissor(0, 255, 0, 223); self.zbuf(r.choice(self.pages), r.choice(ZT), 0)
        for _ in range(r.randrange(3, 10)):
            self.test(); self.alpha()
            self.frame(a, 4, fmt)
            self.prims(r.randrange(1, 8), 256, 224, r.choice([0, 8, 0x48]), (3, 4, 6))
            self.frame(b, 4, r.choice(CT))
            self.texture(a * 32, 4, r.choice([fmt, fmt, 0x1B, 0x24, 0x2C, 0x13, 0x14, 0x30]), 8, 8)
            self.prims(r.randrange(1, 6), 256, 224, r.choice([0x10, 0x50, 0x110, 0x118, 0x150]), (3, 6, 6, 4))
            k = r.randrange(4)
            if k == 0:  # samples its own target
                self.frame(a, 4, fmt)
                self.prims(3, 256, 224, 0x110, (3, 6))
            elif k == 1:  # CLUT rendered by the GS
                c = r.choice(self.cluts)
                self.frame(c >> 5, 1, r.choice([0, 2])); self.scissor(0, 63, 0, 31)
                self.ad(0x47, 0x30000)
                self.prims(4, 64, 32, 8, (3, 6))
                self.scissor(0, 255, 0, 223)
                self.frame(b, 4, fmt)
                self.texture(self.pages[-1] * 32, 4, r.choice(INDEXED), 7, 7, clut=c)
                self.prims(2, 256, 224, r.choice([0x10, 0x110]), (3, 6), 1.0)
            elif k == 2:
                self.local_copy()
            a, b = b, a
        return b, 4, fmt

    def scene_upload(self):
        """Uploads (also half finished) mixed with draws that read or write the same pages."""
        r = self.r
        self.scissor(0, 511, 0, 255); self.test(); self.alpha(); self.misc()
        fp = r.choice(CT); fb = r.choice(self.pages)
        self.frame(fb, 8, fp); self.zbuf(r.choice(self.pages), r.choice(ZT), r.randrange(2))
        for _ in range(r.randrange(3, 10)):
            tp, tpsm = r.choice(self.pages), r.choice(TEXPSM)

            def draw():
                self.texture(tp * 32, 4, tpsm, 7, 7)
                self.prims(r.randrange(1, 10), 512, 256, r.choice([0x10, 0x118, 0x50]), (3, 4, 6))
                if r.random() < 0.3:  # transfer registers rewritten while the transfer is active
                    self.ad(0x51, r.randrange(64) << 32)
            draw()
            self.upload(tp * 32, 4, tpsm, r.randrange(32), r.randrange(32), r.randrange(8, 128), r.randrange(8, 100),
                        draw if r.random() < 0.5 else None)
            draw()
            if r.random() < 0.3:
                self.local_copy()
        self.ad(0x53, 3)
        return fb, 8, fp

    def scene_blocks(self):
        """Column-aligned uploads in every format (the fast path), whole, split and cut short."""
        r = self.r
        for _ in range(r.randrange(8, 20)):
            psm = r.choice(TEXPSM)
            bw = r.choice([1, 2, 3, 4, 8, 10])
            w = r.choice([8, 16, 32, 48, 64, 96, 128, 256])
            h = r.choice([2, 4, 6, 8, 16, 34, 64, 130])
            self.upload(r.randrange(0x4000), bw, psm, r.choice([0, 0, 8, 16, 32, 64]), r.choice([0, 0, 2, 4, 8, 12]),
                        w, h, self.flush if r.random() < 0.4 else None)
            if r.random() < 0.2:  # leaves the transfer unfinished
                self.ad(0x52, w | ((h + 4) << 32)); self.ad(0x53, 0)
                self.image(r.randbytes(16 * r.randrange(1, 40)))
        self.ad(0x53, 3)
        return r.choice(self.pages), 10, 0

    def scene_long(self):
        """No barrier for thousands of state changes / commands: queue and arena limits."""
        r = self.r
        self.frame(0, 10, 0); self.zbuf(0x8C, 0x31, 0); self.scissor(0, 639, 0, 447)
        self.ad(0x47, 0x50000 | 0x20000)
        many = r.random() < 0.5
        for i in range(17500 if many else 2600):
            if not many:
                self.ad(0x3D, i * 77)
                self.tex0(0x118 * 32, 4, 0x13, 6, 6, 1, 0, self.cluts[i % 4], 0, 0, 0, 1)
                self.ad(8, 0); self.ad(0x14, 0x20 if i & 1 else 0)
            self.ad(0, 6 if i & 1 else 0x133 if not many else 0x0B)
            self.us, self.uo = 1.0, 0
            x, y = r.uniform(0, 630), r.uniform(0, 440)
            for k in range(2 if i & 1 else 3):
                self.vertex(x + r.uniform(0, 12), y + r.uniform(0, 12), r.getrandbits(24), 0x130)
            if i % 900 == 899:  # reads what the batch drew: must drain it
                self.tex0(0, 10, 0, 9, 8, 1, 1); self.ad(8, 5); self.ad(0x14, 0)
                self.frame(0x1A0, 4, 0)
                self.prims(2, 256, 200, 0x110, (6,))
                self.frame(0, 10, 0)
        return 0, 10, 0

    def scene_wrap(self):
        """Buffers that wrap around VRAM or draw past the buffer width (Z), very tall scissors."""
        r = self.r
        bw = r.choice([1, 2, 5, 10, 20, 32])
        fp = r.choice(CT)
        self.frame(r.choice([0x1F0, 0x180, 0]), bw, fp); self.zbuf(r.choice([0x1E0, 0x100, 0]), r.choice(ZT), 0)
        self.scissor(0, r.choice([639, 2047]), 0, 2047)
        self.misc()
        for _ in range(4):
            self.test(); self.alpha()
            self.prims(r.randrange(2, 8), 1200, 1900, r.choice([0, 8, 0x48]), (3, 4, 6, 2, 0), 0.4)
        return 0, 10, 0

    def run(self, flips, only=""):
        self.begin()
        r = self.r
        sc = [self.scene_world] * 4 + [self.scene_formats] * 5 + [self.scene_rtt] * 5 + [self.scene_upload] * 4 + [self.scene_blocks] * 2 + [self.scene_wrap] * 2
        if only:
            sc = [getattr(self, "scene_" + n) for n in only.split(",")]
        kinds = []
        for i in range(flips):
            s = self.scene_long if not only and i in (flips // 3, 2 * flips // 3) else r.choice(sc)
            kinds.append(s.__name__)
            fb, bw, psm = s()
            self.flip(fb, bw, psm if psm in CT else 0)
        return kinds


def main():
    a = sys.argv[1:]
    old = os.path.abspath(a.pop(0))
    opt = {"--seeds": "1-8", "--flips": "60", "--dir": os.path.join(ROOT, "build", "gsfuzz"), "--dump": "",
           "--new": os.path.join(ROOT, "gs", "gs.c"), "--variants": "", "--scenes": ""}
    keep = "--keep" in a
    a = [x for x in a if x != "--keep"]
    while a:
        opt[a[0]] = a[1]; a = a[2:]
    lo, _, hi = opt["--seeds"].partition("-")
    d = os.path.abspath(opt["--dir"])
    os.makedirs(d, exist_ok=True)
    exe = {}
    for name, src in (("old", old), ("new", os.path.abspath(opt["--new"])),
                      ("small", os.path.abspath(opt["--new"]))):
        exe[name] = os.path.join(d, "replay_%s.exe" % name)
        env = dict(os.environ)
        if name == "small":
            env["MOH_EXTRA_CFLAGS"] = env.get("MOH_EXTRA_CFLAGS", "") + " -DGS_QCAP=37u -DGS_ARENA_CAP=2900u"
        subprocess.run([sys.executable, os.path.join(ROOT, "tools", "gsreplay.py"), "--gs", src, "--out", exe[name]],
                       check=True, env=env)
    variants = [("t0", "0", []), ("small4a", "4", ["-sim", "1"]), ("small4d", "4", ["-sim", "2"]),
                ("small3", "3", []), ("sim4a", "4", ["-sim", "1"]), ("sim4d", "4", ["-sim", "2"]), ("sim3d", "3", ["-sim", "2"]),
                ("sim7a", "7", ["-sim", "1"]), ("sim8d", "8", ["-sim", "2"]), ("t2", "2", []), ("t3", "3", []),
                ("t4", "4", []), ("t4r", "4", ["-restart", "3"]), ("t8", "8", [])]
    if opt["--variants"]:
        variants = [v for v in variants if v[0] in opt["--variants"].split(",")]
    bad = total = 0
    for seed in range(int(lo), int(hi or lo) + 1):
        log = os.path.join(d, "fuzz%d.bin" % seed)
        with open(log, "wb") as f:
            kinds = Gen(seed, f).run(int(opt["--flips"]), opt["--scenes"])

        def replay(e, threads, extra):
            env = dict(os.environ, MOH_GS_THREADS=threads)
            if opt["--dump"]:
                extra = extra + ["-dump", d, opt["--dump"]]
            r = subprocess.run([e, log] + extra, capture_output=True, text=True, env=env, timeout=600)
            return r.returncode, [x for x in r.stdout.splitlines() if x.startswith("flip ")], r.stdout.splitlines()[-2:]
        rc, ref, tail = replay(exe["old"], "0", [])
        if rc or len(ref) != int(opt["--flips"]):
            print("seed %d: old replay failed rc=%d flips=%d" % (seed, rc, len(ref))); bad += 1; continue
        for name, t, extra in variants:
            rc, got, tail = replay(exe["small" if name.startswith("small") else "new"], t, extra)
            total += len(got)
            diff = [i for i in range(len(ref)) if i >= len(got) or got[i] != ref[i]]
            if rc or diff:
                bad += 1
                i = diff[0] if diff else -1
                print("seed %d %-6s DIFF rc=%d first flip %d (%s), %d of %d flips" %
                      (seed, name, rc, i, kinds[i], len(diff), len(ref)))
        print("seed %d done (%s)" % (seed, " ".join(tail)))
        sys.stdout.flush()
        if not keep:
            os.remove(log)
    print("FAIL: %d variants differ" % bad if bad else "PASS: %d flips identical to the reference" % total)
    sys.exit(1 if bad else 0)


if __name__ == "__main__":
    main()
