"""Differential test of VU0: every COP2 macro instruction as emitted by tools/recomp.py, and the
same operations as VU0 micro-mode instructions run through gs/vu0.c.

The reference model below is independent of the C code: it computes on exact fractions, with
PCSX2's documented VU rules (exponent 255 reads as +/-Fmax, denormals read as zero, round toward
zero, underflow flushes to signed zero, MADD/MSUB round the product separately, integer
sign-magnitude MAX/MINI and CLIP, saturating FTOI). It also covers vf0/vi0 constness, every
fd/fs/ft aliasing, all destination masks, transfers, VU0 data memory, vcallms/vcallmsr, branches
and delay slots, and VIF0 (MPG, UNPACK, STCYCL, STMASK, STROW, STCOL, STMOD, ITOP, MSCAL).

Usage: python tools/test/vu0_difftest.py [workdir] [seed]. Exit code 0 = all pass.
"""
import os
import random
import struct
import subprocess
import sys
import tempfile
from fractions import Fraction

sys.dont_write_bytecode = True
HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))
sys.path.insert(0, os.path.join(ROOT, "tools"))
import recomp  # noqa: E402
import build  # noqa: E402

FMAX, SIGN = 0x7F7FFFFF, 0x80000000
ONE = 0x3F800000

# ---- exact reference arithmetic -------------------------------------------------------------


def opnd(u):
    """-> (sign, Fraction magnitude) of a VU operand"""
    e, s = (u >> 23) & 255, u >> 31
    if e == 0:
        return s, Fraction(0)
    if e == 255:
        u = FMAX
        e = 254
    return s, Fraction((u & 0x7FFFFF) | 0x800000) * Fraction(2) ** (e - 150)


def val(u):
    s, m = opnd(u)
    return -m if s else m


def chop(s, m):
    """round magnitude toward zero to a single; underflow -> signed 0, overflow -> Fmax"""
    if m == 0:
        return s << 31
    e = m.numerator.bit_length() - m.denominator.bit_length()
    if Fraction(2) ** e > m:
        e -= 1
    if e < -126:
        return s << 31
    if e > 127:
        return (s << 31) | FMAX
    mant = int(m * Fraction(2) ** (23 - e))
    return (s << 31) | ((e + 127) << 23) | (mant & 0x7FFFFF)


def add(a, b):
    r = val(a) + val(b)
    if r == 0:  # x + -x = +0, -0 + -0 = -0
        return SIGN if (opnd(a) == (1, 0) and opnd(b) == (1, 0)) else 0
    return chop(int(r < 0), abs(r))


def neg_operand(b):
    s, m = opnd(b)
    return chop(1 - s, m)


def sub(a, b):
    return add(a, neg_operand(b))


def mul(a, b):
    (sa, ma), (sb, mb) = opnd(a), opnd(b)
    return chop(sa ^ sb, ma * mb)


def smag(u):
    """sign-magnitude ordering key, -0 below +0"""
    return -(u & 0x7FFFFFFF) - 1 if u >> 31 else u


def isqrt_chop(m):
    if m == 0:
        return 0
    import math
    k = 80
    while True:  # floor(sqrt(m) * 2^k) with plenty of extra bits
        n = math.isqrt((m.numerator << (2 * k)) // m.denominator)
        if n.bit_length() > 40:
            break
        k += 40
    return chop(0, Fraction(n, 1 << k))


def m_div(fs, ft):
    (sa, ma), (sb, mb) = opnd(fs), opnd(ft)
    if mb == 0:
        return ((sa ^ sb) << 31) | FMAX, 0x10 if ma == 0 else 0x20
    return chop(sa ^ sb, ma / mb), 0


def m_sqrt(ft):
    return isqrt_chop(opnd(ft)[1]), 0x10 if ft >> 31 else 0


def m_rsqrt(fs, ft):
    (sa, ma), mb = opnd(fs), opnd(ft)[1]
    st = 0x10 if ft >> 31 else 0
    if mb == 0:
        return (sa << 31) | FMAX, st | (0x10 if ma == 0 else 0x20)
    return chop(sa, ma / opnd(isqrt_chop(mb))[1]), st


def ftoi(u, sh):
    s, m = opnd(u)
    i = int(m * 2 ** sh)
    if s:
        return (-min(i, 1 << 31)) & 0xFFFFFFFF
    return min(i, 0x7FFFFFFF)


def itof(u, sh):
    i = u - (1 << 32) if u >> 31 else u
    return chop(int(i < 0), Fraction(abs(i), 1 << sh))


# ---- state ----------------------------------------------------------------------------------
# u32 words: vf 128, acc 4, vi 16, q, i, r, clip, status, mac, mem 1024
NWORDS = 128 + 4 + 16 + 6 + 1024


class St:
    def __init__(self, w=None):
        w = list(w)
        self.vf = [w[i * 4:i * 4 + 4] for i in range(32)]
        self.acc = w[128:132]
        self.vi = w[132:148]
        self.q, self.i, self.r, self.clip, self.status, self.mac = w[148:154]
        self.mem = [w[154 + i * 4:158 + i * 4] for i in range(256)]

    def words(self):
        o = [x for v in self.vf for x in v] + self.acc + self.vi
        o += [self.q, self.i, self.r, self.clip, self.status, self.mac]
        return o + [x for v in self.mem for x in v]


ARITH = {}
for _k, _n in enumerate("add sub madd msub max mini mul".split()):
    for _b in range(4):
        ARITH[_k * 4 + _b] = (_n, _b)
ARITH.update({0x1C: ("mul", "q"), 0x1D: ("max", "i"), 0x1E: ("mul", "i"), 0x1F: ("mini", "i"),
              0x20: ("add", "q"), 0x21: ("madd", "q"), 0x22: ("add", "i"), 0x23: ("madd", "i"),
              0x24: ("sub", "q"), 0x25: ("msub", "q"), 0x26: ("sub", "i"), 0x27: ("msub", "i"),
              0x28: ("add", "v"), 0x29: ("madd", "v"), 0x2A: ("mul", "v"), 0x2B: ("max", "v"),
              0x2C: ("sub", "v"), 0x2D: ("msub", "v"), 0x2E: ("opm", "v"), 0x2F: ("mini", "v")})
ACC_OPS = [n for n in ARITH if not (0x10 <= n < 0x18 or n in (0x1D, 0x1F, 0x2B, 0x2F))]


def wr(st, reg, vals, dest):
    if reg:
        for k in range(4):
            if dest & (8 >> k):
                st.vf[reg][k] = vals[k]


def set_q(st, r):
    st.q, d = r
    st.status = (st.status & ~0x30) | d | (d << 6)


def model(st, word):
    dest, ft, fs, fd, fn = (word >> 21) & 15, (word >> 16) & 31, (word >> 11) & 31, (word >> 6) & 31, word & 63
    a, t = list(st.vf[fs]), list(st.vf[ft])
    s2 = fn >= 0x3C
    op = fd * 4 + (fn & 3) if s2 else fn
    fsf, ftf = dest & 3, dest >> 2
    if (op in ACC_OPS) if s2 else (op in ARITH):
        kind, src = ARITH[op]
        b = [st.q] * 4 if src == "q" else [st.i] * 4 if src == "i" else t if src == "v" else [t[src]] * 4
        acc = list(st.acc)
        r = [0] * 4
        for k in range(4):
            if kind == "add":
                r[k] = add(a[k], b[k])
            elif kind == "sub":
                r[k] = sub(a[k], b[k])
            elif kind == "mul":
                r[k] = mul(a[k], b[k])
            elif kind == "madd":
                r[k] = add(acc[k], mul(a[k], b[k]))
            elif kind == "msub":
                r[k] = sub(acc[k], mul(a[k], b[k]))
            elif kind == "max":
                r[k] = max(a[k], b[k], key=smag)
            elif kind == "mini":
                r[k] = min(a[k], b[k], key=smag)
        if kind == "opm":
            dest &= 14
            r = [mul(a[1], b[2]), mul(a[2], b[0]), mul(a[0], b[1]), 0]
            if not s2:
                r = [sub(acc[k], r[k]) for k in range(3)] + [0]
        if kind not in ("max", "mini"):
            mac = 0
            for k in range(4):
                if dest & (8 >> k):
                    mac |= ((1 if r[k] & 0x7FFFFFFF == 0 else 0) | (0x10 if r[k] >> 31 else 0)) << (3 - k)
            z = (1 if mac & 15 else 0) | (2 if mac & 0xF0 else 0)
            st.mac = mac
            st.status = (st.status & 0xFF0) | z | (z << 6)
        if s2:
            for k in range(4):
                if dest & (8 >> k):
                    st.acc[k] = r[k]
        else:
            wr(st, fd, r, dest)
        return
    if not s2:
        x, y = st.vi[fs & 15], st.vi[ft & 15]
        imm = fd - 32 if fd & 16 else fd
        d = ft if fn == 0x32 else fd
        v = {0x30: x + y, 0x31: x - y, 0x32: x + imm, 0x34: x & y, 0x35: x | y}[fn]
        if d & 15:
            st.vi[d & 15] = v & 0xFFFF
        return
    if 0x10 <= op < 0x14:
        wr(st, ft, [itof(x, (0, 4, 12, 15)[op & 3]) for x in a], dest)
    elif 0x14 <= op < 0x18:
        wr(st, ft, [ftoi(x, (0, 4, 12, 15)[op & 3]) for x in a], dest)
    elif op == 0x1D:
        wr(st, ft, [x & 0x7FFFFFFF for x in a], dest)
    elif op == 0x1F:
        w = t[3] & 0x7FFFFFFF
        if not w & 0x7F800000:
            w = 0x7FFFFF
        c = 0
        for k in range(3):
            if (a[k] & 0x7FFFFFFF) > w:
                c |= (2 if a[k] >> 31 else 1) << (2 * k)
        st.clip = ((st.clip << 6) | c) & 0xFFFFFF
    elif op == 0x30:
        wr(st, ft, a, dest)
    elif op == 0x31:
        wr(st, ft, a[1:] + a[:1], dest)
    elif op in (0x34, 0x36):
        i = fs & 15
        if op == 0x36 and i:
            st.vi[i] = (st.vi[i] - 1) & 0xFFFF
        wr(st, ft, st.mem[st.vi[i] & 255], dest)
        if op == 0x34 and i:
            st.vi[i] = (st.vi[i] + 1) & 0xFFFF
    elif op in (0x35, 0x37):
        i = ft & 15
        if op == 0x37 and i:
            st.vi[i] = (st.vi[i] - 1) & 0xFFFF
        for k in range(4):
            if dest & (8 >> k):
                st.mem[st.vi[i] & 255][k] = a[k]
        if op == 0x35 and i:
            st.vi[i] = (st.vi[i] + 1) & 0xFFFF
    elif op == 0x38:
        set_q(st, m_div(a[fsf], t[ftf]))
    elif op == 0x39:
        set_q(st, m_sqrt(t[ftf]))
    elif op == 0x3A:
        set_q(st, m_rsqrt(a[fsf], t[ftf]))
    elif op == 0x3C:
        if ft & 15:
            st.vi[ft & 15] = a[fsf] & 0xFFFF
    elif op == 0x3D:
        v = st.vi[fs & 15]
        wr(st, ft, [(v | 0xFFFF0000 if v & 0x8000 else v)] * 4, dest)
    elif op == 0x3E:
        lane = [k for k in range(4) if dest & (8 >> k)][-1]
        if ft & 15:
            st.vi[ft & 15] = st.mem[st.vi[fs & 15] & 255][lane] & 0xFFFF
    elif op == 0x3F:
        for k in range(4):
            if dest & (8 >> k):
                st.mem[st.vi[fs & 15] & 255][k] = st.vi[ft & 15]
    elif 0x40 <= op <= 0x43:
        r = st.r
        if op == 0x40:
            r = (r << 1) ^ (((r >> 4) & 1) ^ ((r >> 22) & 1))
        elif op == 0x42:
            r = a[fsf]
        elif op == 0x43:
            r ^= a[fsf]
        st.r = ONE | (r & 0x7FFFFF)
        if op < 0x42:
            wr(st, ft, [st.r] * 4, dest)


# ---- test list ------------------------------------------------------------------------------
LOWER = {0x30, 0x31, 0x34, 0x35, 0x36, 0x37, 0x38, 0x39, 0x3A, 0x3C, 0x3D, 0x3E, 0x3F, 0x40, 0x41, 0x42, 0x43}


def w1(fn, dest, fd, fs, ft):
    return (dest << 21) | (ft << 16) | (fs << 11) | (fd << 6) | fn


def w2(op, dest, fs, ft):
    return (dest << 21) | (ft << 16) | (fs << 11) | ((op >> 2) << 6) | 0x3C | (op & 3)


def make_words(rng):
    out = []  # (name, word without the COP2/CO bits, is_lower)
    regs3 = [(3, 1, 2), (1, 1, 2), (2, 1, 2), (1, 1, 1), (3, 0, 2), (3, 1, 0), (0, 1, 2), (3, 2, 2)]
    masks = [15, 8, 4, 2, 1, 14, 9, 6]
    for fn, (k, s) in ARITH.items():
        for j, (fd, fs, ft) in enumerate(regs3):
            for dest in (15, masks[(fn + j) % 8]):
                out.append((f"{k}.{s} fd{fd} fs{fs} ft{ft} d{dest}", w1(fn, 14 if fn == 0x2E else dest, fd, fs, ft), 0))
    for op in ACC_OPS:
        k, s = ARITH[op]
        for j, (fs, ft) in enumerate([(1, 2), (1, 1), (0, 2), (1, 0)]):
            out.append((f"{k}a.{s} fs{fs} ft{ft}", w2(op, 14 if op == 0x2E else (15, masks[(op + j) % 8])[j & 1], fs, ft), 0))
    for op in [0x10, 0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17, 0x1D, 0x30, 0x31]:
        for j, (fs, ft) in enumerate([(1, 2), (1, 1), (0, 2), (1, 0), (1, 1), (1, 1)]):
            out.append((f"s2_{op:02X} fs{fs} ft{ft}", w2(op, (15, 10, 15, 15, 5, 13)[j], fs, ft), int(op in LOWER)))
    for fs, ft in [(1, 2), (1, 1), (0, 1), (1, 0)]:
        out.append((f"clip fs{fs} ft{ft}", w2(0x1F, 14, fs, ft), 0))
    for op in (0x38, 0x39, 0x3A, 0x3C, 0x42, 0x43):
        for d in range(16):
            out.append((f"s2_{op:02X} fsf{d & 3} ftf{d >> 2}", w2(op, d, 1, 2), 1))
        out.append((f"s2_{op:02X} vf0", w2(op, 15, 0, 0), 1))
    for op in (0x34, 0x35, 0x36, 0x37, 0x3D, 0x3E, 0x3F, 0x40, 0x41):
        for j, (fs, ft) in enumerate([(1, 2), (2, 3), (0, 2), (2, 0), (3, 3)]):
            for d in (15, masks[(op + j) % 8]):
                out.append((f"s2_{op:02X} fs{fs} ft{ft} d{d}", w2(op, d, fs, ft), 1))
    for fn in (0x30, 0x31, 0x32, 0x34, 0x35):
        for fd, fs, ft in [(3, 1, 2), (1, 1, 2), (2, 1, 2), (0, 1, 2), (31 if fn == 0x32 else 3, 0, 2), (16 if fn == 0x32 else 3, 2, 2)]:
            out.append((f"vi_{fn:02X} fd{fd} fs{fs} ft{ft}", w1(fn, 0, fd, fs, ft), 1))
    return out


EDGE = [0, SIGN, ONE, ONE | SIGN, 0x40400000, 0x3EAAAAAB, 0x3DCCCCCD, 1, 0x80400000, 0x007FFFFF, 0x00800000, 0x80800001,
        FMAX, FMAX | SIGN, 0x7F800000, 0xFF800000, 0x7FC00000, 0xFFFFFFFF, 0x7F800001, 0x4EFFFFFF, 0x4F000000, 0xCF000000,
        0xCF000001, 0x7149F2CA, 0x0E19B48D, 0x5F800000, 0x1F800000, 0x33800000, 0x34000000, 0x4B7FFFFF, 0xCB800001]


def rnd_float(rng, mode):
    if mode == 0:
        return rng.choice(EDGE)
    if mode == 1:
        return rng.getrandbits(32)
    return (rng.getrandbits(1) << 31) | (rng.randint(120, 134) << 23) | rng.getrandbits(23)


def rnd_state(rng, n):
    m = n % 3
    vf = [0, 0, 0, ONE] + [rnd_float(rng, m) for _ in range(124)]
    w = vf + [rnd_float(rng, m) for _ in range(4)]
    # odd, bit 10 clear: neither the address nor address - 1 falls in VU1's register window
    w += [0] + [rng.choice([rng.getrandbits(8), rng.getrandbits(16) & 0xFBFF]) | 1 for _ in range(15)]
    w += [rnd_float(rng, m), rnd_float(rng, m), ONE | rng.getrandbits(23), rng.getrandbits(24), 0, 0]
    return w + [rng.getrandbits(32) for _ in range(1024)]


HARNESS = r'''
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "ee_mem.h"
#include "ee_fpu.h"
#include "vu0.h"
#include "vif1.h"
#include "ee_rc.h"
static EEContext c; static int g_irqs;
uint32_t ee_mmio_rd32(EEContext *ctx, uint32_t a) { return 0; }
uint64_t ee_mmio_rd64(EEContext *ctx, uint32_t a) { return 0; }
void ee_mmio_wr32(EEContext *ctx, uint32_t a, uint32_t v) {}
void ee_mmio_wr64(EEContext *ctx, uint32_t a, uint64_t v) {}
void ee_lq_mmio(EEContext *ctx, int rt, uint32_t a) {}
void ee_sq_mmio(EEContext *ctx, int rt, uint32_t a) {}
void ee_lqc2_mmio(EEContext *ctx, int rt, uint32_t a) {}
void ee_sqc2_mmio(EEContext *ctx, int rt, uint32_t a) {}
void vu1_async_sync(void) {}
void gs_gif_feed(const uint8_t *p, uint32_t n) {}
void gs_gif_feed_packet(const uint8_t *p, uint32_t n) {}
uint64_t gs_get_kick_count(void) { return 0; }
void moh_fire_intc(EEContext *ctx, uint32_t cause) { g_irqs++; vif0_wr32(0x10003810u, 8u); }
void moh_fire_dmac(EEContext *ctx, uint32_t ch) {}
volatile int g_moh_irq_pending; void moh_irq_poll(EEContext *ctx) {}
typedef void (*fn_t)(EEContext *);
#define NW %(nwords)d
static uint32_t in[NW], out[NW];
static void load(void) {
    memcpy(&c.vf[0], in, 512); memcpy(&c.vacc, in + 128, 16);
    for (int i = 0; i < 16; i++) c.vi[i] = in[132 + i];
    memcpy(&c.vq, in + 148, 4);
    g_vu0_ctl[21] = in[149]; g_vu0_ctl[20] = in[150]; g_vu0_ctl[18] = in[151]; g_vu0_ctl[16] = in[152];
    c.vu0_mac = in[153]; c.vu0_mac_sticky = 0;
    memcpy(g_vu0.mem, in + 154, 4096);
}
static void save(FILE *f) {
    memcpy(out, &c.vf[0], 512); memcpy(out + 128, &c.vacc, 16);
    for (int i = 0; i < 16; i++) out[132 + i] = vu0_cfc2(&c, i);
    memcpy(out + 148, &c.vq, 4);
    out[149] = g_vu0_ctl[21]; out[150] = g_vu0_ctl[20]; out[151] = vu0_cfc2(&c, 18); out[152] = vu0_cfc2(&c, 16); out[153] = vu0_cfc2(&c, 17);
    memcpy(out + 154, g_vu0.mem, 4096);
    fwrite(out, 4, NW, f);
}
%(funcs)s
static const fn_t tab[] = { %(tab)s };
static const uint32_t micro[][2] = { %(micro)s };
static const uint32_t prog[] = { %(prog)s };
static const uint32_t vifs[] = { %(vifs)s };
static const uint32_t viflen[] = { %(viflen)s };
int main(int argc, char **argv) {
    FILE *fi = fopen(argv[1], "rb"), *fo = fopen(argv[2], "wb");
    if (ee_window_init()) return 2;
    c.ram = g_ee_ram; c.spr = g_ee_spr;
    ee_fpu_set_host_mode();
    unsigned nstates = atoi(argv[3]);
    static uint32_t all[64][NW];
    fread(all, sizeof(all[0]), nstates, fi);
    for (unsigned t = 0; t < sizeof(tab) / sizeof(tab[0]); t++)
        for (unsigned s = 0; s < nstates; s++) { memcpy(in, all[s], sizeof(in)); load(); tab[t](&c); save(fo); }
    for (unsigned t = 0; t < sizeof(micro) / sizeof(micro[0]); t++) {
        uint32_t code[4] = { micro[t][0], micro[t][1], 0x8000033C, 0x000002FF }; /* op pair with E bit, then nop pair */
        vu0_write_code(0x20u * 8u, (uint8_t *)code, 16);
        for (unsigned s = 0; s < nstates; s++) { memcpy(in, all[s], sizeof(in)); load(); ee_vu0_callms(&c, 0, 0x20); save(fo); }
    }
    /* hand-written programs, entered through vcallms / vcallmsr */
    memcpy(in, all[2], sizeof(in));
    vu0_write_code(0, (const uint8_t *)prog, sizeof(prog));
    load(); p_call(&c); save(fo);
    load(); c.r[2].u32[0] = %(prog2)d; p_callr(&c); save(fo);
    /* transfers */
    load(); for (int i = 0; i < 4; i++) c.r[2].u32[i] = 0x11111111u * (i + 1); p_xfer(&c); save(fo);
    fwrite(&c.r[3], 16, 1, fo); fwrite(&c.r[4], 16, 1, fo); fwrite(&c.r[5], 16, 1, fo); fwrite(&c.r[6], 16, 1, fo); fwrite(g_ee_ram + 0x100, 16, 1, fo); fwrite(g_ee_ram + 0x110, 16, 1, fo);
    /* VIF0 streams by normal-mode DMA, each split in two transfers to exercise the carry */
    unsigned pos = 0;
    for (unsigned v = 0; v < sizeof(viflen) / sizeof(viflen[0]); v++) {
        load();
        for (int half = 0; half < 2; half++) {
            uint32_t q = viflen[v] / 4, a = half ? q / 2 : 0, n = half ? q - q / 2 : q / 2, tadr = 0;
            memcpy(g_ee_ram + 0x1000, vifs + pos, viflen[v] * 4);
            vif0_dma_kick(&c, 0x100, 0x1000 + a * 16, n, &tadr);
        }
        pos += viflen[v];
        save(fo);
    }
    fwrite(&g_irqs, 4, 1, fo);
    fclose(fo);
    return 0;
}
'''

NOP_UP, NOP_LO = 0x000002FF, 0x8000033C


def programs():
    """[(upper, lower)] ... Program 0: loop summing with a branch delay slot; program 2: JR/BAL."""
    E = 0x40000000
    lo_iaddiu = lambda it, is_, imm: (8 << 25) | (it << 16) | (is_ << 11) | (imm & 0x7FF) | ((imm & 0x7800) << 10)
    lo_iaddi = lambda it, is_, imm: (0x40 << 25) | (it << 16) | (is_ << 11) | ((imm & 31) << 6) | 0x32
    ibne = lambda it, is_, off: (0x29 << 25) | (it << 16) | (is_ << 11) | (off & 0x7FF)
    sq = lambda fs, it, imm: (1 << 25) | (15 << 21) | (it << 16) | (fs << 11) | (imm & 0x7FF)
    lq = lambda ft, is_, imm: (0 << 25) | (15 << 21) | (ft << 16) | (is_ << 11) | (imm & 0x7FF)
    bal = lambda it, off: (0x21 << 25) | (it << 16) | (off & 0x7FF)
    jr = lambda is_: (0x24 << 25) | (is_ << 11)
    fmand = lambda it, is_: (0x1A << 25) | (it << 16) | (is_ << 11)
    xitop = (0x40 << 25) | (9 << 16) | (0x1A << 6) | 0x3D
    p = [
        (w1(0x2C, 15, 5, 0, 0), lo_iaddiu(1, 0, 3)),        # 0: vf5 = 0 (sub vf0-vf0); vi1 = 3
        (NOP_UP, lo_iaddiu(2, 0, 0)),                       # 1: vi2 = 0
        (w1(0x03, 15, 5, 5, 0), lo_iaddi(2, 2, 1)),         # 2: loop: vf5 += vf0.w; vi2++
        (NOP_UP, NOP_LO),                                   # 3
        (NOP_UP, ibne(1, 2, -3)),                           # 4: if vi2 != vi1 goto 2
        (w1(0x03, 8, 6, 5, 0), NOP_LO),                     # 5: delay slot: vf6.x = vf5.x + 1
        (NOP_UP, sq(5, 0, 7)),                              # 6: mem[7] = vf5
        (NOP_UP, lq(7, 0, 7)),                              # 7: vf7 = mem[7]
        (w1(0x2C, 15, 8, 0, 7), lo_iaddiu(3, 0, 0xFF)),     # 8: vf8 = vf0 - vf7
        (NOP_UP, NOP_LO), (NOP_UP, NOP_LO), (NOP_UP, NOP_LO),
        (NOP_UP, fmand(4, 3)),                              # 12: vi4 = mac & 0xFF
        (E | NOP_UP, NOP_LO),                               # 13
        (NOP_UP, lo_iaddi(5, 0, -1)),                       # 14: E delay slot: vi5 = 0xFFFF
        (NOP_UP, lo_iaddiu(6, 0, 1)),                       # 15: must not run
    ]
    prog2 = len(p)
    p += [
        (NOP_UP, bal(7, 3)),                                # 16: call 20, link 18
        (NOP_UP, lo_iaddiu(8, 0, 1)),                       # 17: delay slot
        (E | NOP_UP, xitop),                                # 18: vi9 = ITOP
        (NOP_UP, NOP_LO),                                   # 19
        (0x80000000 | w1(0x22, 15, 9, 0, 0), ONE),          # 20: LOI 1.0; vf9 = vf0 + I(old)
        (NOP_UP, jr(7)),                                    # 21
        (w1(0x22, 15, 10, 0, 0), NOP_LO),                   # 22: vf10 = vf0 + I
    ]
    return p, prog2


def main():
    work = os.path.abspath(sys.argv[1]) if len(sys.argv) > 1 else tempfile.mkdtemp(prefix="vu0diff_")
    os.makedirs(work, exist_ok=True)
    rng = random.Random(int(sys.argv[2]) if len(sys.argv) > 2 else 1)
    words = make_words(rng)
    nst = 24
    states = [rnd_state(rng, n) for n in range(nst)]
    CO = (0x12 << 26) | (1 << 25)
    fn = lambda name, ws: recomp.snippet(name, [*ws, 0x03E00008, 0])
    funcs = [fn(f"t{i}", [CO | w]) for i, (_, w, _) in enumerate(words)]
    cop2 = lambda rs, rt, rd, i=0: (0x12 << 26) | (rs << 21) | (rt << 16) | (rd << 11) | i
    funcs.append(fn("p_call", [CO | (0 << 6) | 0x38]))
    funcs.append(fn("p_callr", [cop2(6, 2, 27), CO | (27 << 11) | 0x39]))
    funcs.append(fn("p_xfer", [cop2(5, 2, 4), cop2(5, 2, 0), cop2(1, 3, 4, 1), cop2(1, 4, 0), cop2(6, 2, 7), cop2(2, 5, 7),
                               cop2(6, 2, 20), cop2(2, 6, 20), cop2(6, 2, 16), cop2(6, 2, 17),
                               (0x3E << 26) | (0 << 21) | (4 << 16) | 0x100, (0x3E << 26) | (0 << 16) | 0x110,
                               (0x36 << 26) | (6 << 16) | 0x100, (0x36 << 26) | (0 << 16) | 0x100]))
    micro = [((0x80000000 | w, 0x40000000 | NOP_UP) if lo else (NOP_LO, 0x40000000 | w)) for _, w, lo in words]
    prog, prog2 = programs()

    # VIF0 streams
    def code(cmd, num=0, imm=0):
        return (cmd << 24) | (num << 16) | imm
    vifs = []
    s1 = [code(0x01, 0, 0x0404), code(0x20), 0x000000E4, code(0x30), 0x101, 0x202, 0x303, 0x404, code(0x31), 0xA0, 0xA1, 0xA2, 0xA3,
          code(0x7C, 2, 0x10), 1, 2, 3, 4, 5, 6, 7, 8,                       # masked V4-32: x data, y row, z col, w protected (cycle 0)
          code(0x01, 0, 0x0102), code(0x6D, 2, 0x4020), 0x80018002, 0x80038004, 0x00050006, 0x00070008,  # V4-16 unsigned, CL=2 WL=1
          code(0x01, 0, 0x0101), code(0x6E, 2, 0x0030), 0x04FF8001, 0x7F80FE02,  # V4-8 signed
          code(0x05, 0, 1), code(0x60, 2, 0x40), 0x10, 0x20, code(0x05, 0, 0),    # S-32 with STMOD offset
          code(0x01, 0, 0x0201), code(0x6C, 2, 0x50), 9, 8, 7, 6]               # fill write CL=1 WL=2
    vifs.append(s1)
    s2 = [code(0x4A, 2, 0x40), *[x for pr in [(xitop_pair()[1], xitop_pair()[0] | 0x40000000), (NOP_LO, NOP_UP)] for x in pr],
          code(0x04, 0, 0x55), code(0x80 | 0x14, 0, 0x40)]                      # MPG, ITOP, MSCAL with the i-bit
    vifs.append(s2)
    vifs = [s + [0] * (-len(s) % 4) for s in vifs]
    hexs = lambda l: ", ".join(f"0x{x & 0xFFFFFFFF:08X}u" for x in l)
    src = HARNESS % dict(nwords=NWORDS, funcs="\n".join(funcs), tab=", ".join(f"t{i}" for i in range(len(words))),
                         micro=", ".join("{ 0x%08Xu, 0x%08Xu }" % m for m in micro),
                         prog=hexs(x for up, lo in prog for x in (lo, up)), prog2=prog2,
                         vifs=hexs(x for s in vifs for x in s), viflen=", ".join(str(len(s)) for s in vifs))
    cpath, exe = os.path.join(work, "vu0diff.c"), os.path.join(work, "vu0diff.exe")
    with open(cpath, "w", encoding="utf-8") as f:
        f.write(src)
    inc = [f"-I{os.path.join(ROOT, d)}" for d in ("runtime", "hle", "gs")]
    cmd = [build.find_clang(), "-std=c11", "-O2", "-w", "-march=x86-64-v2", "-frounding-math", *inc, cpath, *[os.path.join(ROOT, *p) for p in (
        ("runtime", "ee_ops.c"), ("runtime", "ee_window.c"), ("gs", "vu0.c"), ("gs", "vu1.c"), ("gs", "vu1_jit.c"), ("gs", "vif0.c"))], "-o", exe, "-lm"]
    r = subprocess.run(cmd, capture_output=True, text=True)
    if r.returncode:
        print(r.stderr[:4000])
        return 2
    with open(os.path.join(work, "in.bin"), "wb") as f:
        for s in states:
            f.write(struct.pack(f"<{NWORDS}I", *s))
    subprocess.run([exe, os.path.join(work, "in.bin"), os.path.join(work, "out.bin"), str(nst)], check=True, stdout=subprocess.DEVNULL)
    data = open(os.path.join(work, "out.bin"), "rb").read()
    pos = 0

    def take(n=NWORDS):
        nonlocal pos
        w = struct.unpack_from(f"<{n}I", data, pos)
        pos += n * 4
        return list(w)

    fails, checks = {}, 0
    names = ([f"vf{i}.{c}" for i in range(32) for c in "xyzw"] + [f"acc.{c}" for c in "xyzw"] + [f"vi{i}" for i in range(16)] +
             ["q", "i", "r", "clip", "status", "mac"] + [f"mem{i}.{c}" for i in range(256) for c in "xyzw"])

    STATUS = names.index("status")

    def check(label, got, exp):
        nonlocal checks
        checks += 1
        if got != exp:
            d = [f"{names[k]}={got[k]:08X} exp {exp[k]:08X}" for k in range(len(exp)) if got[k] != exp[k]]
            fails.setdefault(label, []).append("; ".join(d[:4]))

    exp = []
    for name, w, _ in words:
        for s in states:
            st = St(s)
            model(st, w)
            exp.append((name, st.words()))
    for mode in ("macro", "micro"):
        for name, e in exp:
            got = take()
            if mode == "macro":  # recompiled macro code does not keep the sticky and divide status bits
                got[STATUS] &= 0xF
                e = [x & 0xF if k == STATUS else x for k, x in enumerate(e)]
            check(f"{mode} {name}", got, e)

    # hand-written programs
    s = St(states[2])
    three = [0x40400000] * 3 + [0x40400000]
    s.vf[5] = three; s.vf[6][0] = 0x40800000; s.vf[7] = list(three); s.mem[7] = list(three)
    s.vf[8] = [0xC0400000] * 3 + [0xC0000000]
    s.vi[1], s.vi[2], s.vi[3], s.vi[4], s.vi[5] = 3, 3, 0xFF, 0xF0, 0xFFFF
    s.mac, s.status = 0xF0, 0xC2 | 0x40  # S now, sticky S|Z (vf0 - vf0)
    check("program loop", take(), s.words())
    s = St(states[2])
    oldi = s.i
    s.vi[7], s.vi[8], s.vi[9] = 18, 1, 0
    a = add(0, oldi)
    s.vf[9] = [a, a, a, add(ONE, oldi)]
    s.vf[10] = [ONE, ONE, ONE, 0x40000000]
    s.i, s.mac, s.status = ONE, 0, 0xC0 & (((0x40 if 0 in (a & 0x7FFFFFFF, s.vf[9][3] & 0x7FFFFFFF) else 0) | (0x80 if (a | s.vf[9][3]) >> 31 else 0)))
    check("program bal/jr/loi", take(), s.words())
    # transfers
    s = St(states[2])
    v = [0x11111111, 0x22222222, 0x33333333, 0x44444444]
    s.vf[4] = v; s.vf[6] = v; s.vi[7] = 0x1111; s.r = ONE | 0x111111; s.status = 0x11111111 & 0xFC0
    check("transfers", take(), s.words())
    regs = take(24)
    vf0 = [0, 0, 0, ONE]
    want = v + vf0 + [0x1111, 0] + regs[10:12] + [0x111111, 0] + regs[14:16] + v + vf0
    checks += 1
    if regs != want:
        fails["transfer registers"] = [str([hex(x) for x in regs])]
    # VIF0
    s = St(states[2])
    s.mem[0x10][:3] = [1, 0x202, 0xA0]
    s.mem[0x11] = [5, 6, 7, 8]                                   # mask row 1 = 0: plain data
    s.mem[0x20] = [0x8002, 0x8001, 0x8004, 0x8003]
    s.mem[0x22] = [6, 5, 8, 7]
    sx = lambda b: b | 0xFFFFFF00 if b & 0x80 else b
    s.mem[0x30] = [sx(x) for x in (0x01, 0x80, 0xFF, 0x04)]
    s.mem[0x31] = [sx(x) for x in (0x02, 0xFE, 0x80, 0x7F)]
    s.mem[0x40] = [0x10 + r for r in (0x101, 0x202, 0x303, 0x404)]
    s.mem[0x41] = [0x20 + r for r in (0x101, 0x202, 0x303, 0x404)]
    s.mem[0x50] = [9, 8, 7, 6]
    s.mem[0x51] = [s.mem[0x51][0], s.mem[0x51][1], s.mem[0x51][2], s.mem[0x51][3]]
    got = take()
    s.mem[0x51] = got[154 + 0x51 * 4:158 + 0x51 * 4]              # fill data past the packet is undefined
    check("vif0 unpack", got, s.words())
    s = St(states[2])
    s.vi[9] = 0x55
    check("vif0 mpg/itop/mscal", take(), s.words())
    checks += 1
    irqs = take(1)[0]
    if irqs != 1:
        fails["vif0 i-bit"] = [f"{irqs} interrupts, expected 1"]

    for k, v in list(fails.items())[:40]:
        print(f"FAIL {k}: {len(v)}x, e.g. {v[0]}")
    print(f"{checks} checks on {len(words)} instruction forms (macro and micro), {len(fails)} failing labels")
    return 1 if fails else 0


def xitop_pair():
    return NOP_UP, (0x40 << 25) | (9 << 16) | (0x1A << 6) | 0x3D


if __name__ == "__main__":
    sys.exit(main())
