"""Differential test of the recompiler's EE instruction semantics.

Emits C for selected R5900 instructions with tools/recomp.py (snippet, i.e. what goes into
build/generated), runs them on edge-case inputs
and compares against an independent reference model transcribed from the PCSX2 interpreter
(pcsx2/FPU.cpp, R5900OpcodeImpl.cpp), plus hard-coded expected values for key PS2 quirks.

Usage: python tools/test/ee_difftest.py [workdir]   (workdir: where the .c/.exe go; default
       a temp dir). Needs clang (found like tools/build.py). Exit code 0 = all pass.
"""
import os
import re
import struct
import subprocess
import sys
import tempfile

sys.dont_write_bytecode = True  # keep tools/ free of __pycache__
HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))
sys.path.insert(0, os.path.join(ROOT, "tools"))
import recomp  # noqa: E402
import build  # noqa: E402

FS, FT, FD = 1, 2, 3


def cop1s(fn, fd=FD, fs=FS, ft=FT):
    return (0x11 << 26) | (0x10 << 21) | (ft << 16) | (fs << 11) | (fd << 6) | fn


def cop1w(fn, fd=FD, fs=FS):
    return (0x11 << 26) | (0x14 << 21) | (fs << 11) | (fd << 6) | fn


def special(fn, rs=4, rt=5, rd=2, sa=0):
    return (rs << 21) | (rt << 16) | (rd << 11) | (sa << 6) | fn


def itype(op, rs, rt, imm):
    return (op << 26) | (rs << 21) | (rt << 16) | (imm & 0xFFFF)


FPU_OPS = {  # name: (fn, kind) kind: bin=fd<-fs,ft  un=fd<-fs  unt=fd<-ft  acc=acc<-fs,ft  macc=fd<-acc,fs,ft  cmp
    "add.s": (0x00, "bin"), "sub.s": (0x01, "bin"), "mul.s": (0x02, "bin"), "div.s": (0x03, "bin"),
    "sqrt.s": (0x04, "unt"), "abs.s": (0x05, "un"), "mov.s": (0x06, "un"), "neg.s": (0x07, "un"),
    "rsqrt.s": (0x16, "bin"), "adda.s": (0x18, "acc"), "suba.s": (0x19, "acc"), "mula.s": (0x1A, "acc"),
    "madd.s": (0x1C, "macc"), "msub.s": (0x1D, "macc"), "madda.s": (0x1E, "acc"), "msuba.s": (0x1F, "acc"),
    "cvt.w.s": (0x24, "un"), "max.s": (0x28, "bin"), "min.s": (0x29, "bin"),
    "c.f.s": (0x30, "cmp"), "c.eq.s": (0x32, "cmp"), "c.lt.s": (0x34, "cmp"), "c.le.s": (0x36, "cmp"),
}

FVALS = [
    0x00000000, 0x80000000, 0x3F800000, 0xBF800000, 0x3FC00000, 0x40400000, 0x3DCCCCCD, 0xC0800000,
    0x40800000, 0x00000001, 0x80400000, 0x007FFFFF, 0x00800000, 0x00800001, 0x80800000,
    0x7F7FFFFF, 0xFF7FFFFF, 0x7F7FFFFE, 0x7F800000, 0xFF800000, 0x7FC00000, 0xFFFFFFFF, 0x7F800001,
    0x4EFFFFFF, 0x4F000000, 0xCF000000, 0xCF000001, 0x4F800000, 0x7149F2CA, 0x0E19B48D, 0x1F800000,
    0x5F800000, 0x30800000, 0x4E800000, 0x3EAAAAAB,
]


def one(name, w):
    return recomp.snippet(name, [w, 0x03E00008, 0])


def gen_c(work):
    lines = []
    tests = []  # (cname, kind, label)
    # FPU ops, plain register numbers and with fd aliasing fs
    for name, (fn, kind) in FPU_OPS.items():
        for alias in (False, True):
            fd = FS if alias else FD
            w = cop1s(fn, fd=fd)
            cname = f"t_{name.replace('.', '_')}{'_al' if alias else ''}"
            lines.append(one(cname, w))
            tests.append((cname, fn, kind, fd, name))
    w = cop1w(0x20)
    lines.append(one("t_cvt_s_w", w))

    # integer ops: (cname, word)
    iops = {
        "div": special(0x1A, rd=0), "divu": special(0x1B, rd=0),
        "mult": special(0x18), "multu": special(0x19), "mult0": special(0x18, rd=0),
        "addu": special(0x21), "subu": special(0x23), "sllv": special(0x04), "srlv": special(0x06),
        "srav": special(0x07), "dsllv": special(0x14), "dsrlv": special(0x16), "dsrav": special(0x17),
        "dadd": special(0x2C), "dsub": special(0x2E), "slt": special(0x2A), "sltu": special(0x2B),
        "movz": special(0x0A), "movn": special(0x0B), "nor": special(0x27),
        "sll7": special(0x00, sa=7), "srl0": special(0x02, sa=0), "sra31": special(0x03, sa=31),
        "dsll32_4": special(0x3C, sa=4), "dsrl32_4": special(0x3E, sa=4), "dsra32_4": special(0x3F, sa=4),
        "dsra3": special(0x3B, sa=3), "dsrl3": special(0x3A, sa=3),
        "addiu_neg": itype(0x09, 4, 2, -5), "daddiu_neg": itype(0x19, 4, 2, -5),
        "slti_neg": itype(0x0A, 4, 2, -1), "sltiu_neg": itype(0x0B, 4, 2, -1), "andi": itype(0x0C, 4, 2, 0x8001),
        "lui": itype(0x0F, 0, 2, 0x8001),
        "mtsab": itype(0x01, 4, 0x18, 0x5), "mtsah": itype(0x01, 4, 0x19, 0x3),
        "mfc1": (0x11 << 26) | (0x00 << 21) | (2 << 16) | (FS << 11),
        "mtc1": (0x11 << 26) | (0x04 << 21) | (4 << 16) | (FD << 11),
        "cfc1_31": (0x11 << 26) | (0x02 << 21) | (2 << 16) | (31 << 11),
        "cfc1_0": (0x11 << 26) | (0x02 << 21) | (2 << 16) | (0 << 11),
        "di": 0x42000039, "ei": 0x42000038,
        "mfc0_status": (0x10 << 26) | (0x00 << 21) | (2 << 16) | (12 << 11),
        "mtc0_status": (0x10 << 26) | (0x04 << 21) | (4 << 16) | (12 << 11),
    }
    for nm, w in iops.items():
        lines.append(one(f"i_{nm}", w))
    # loads/stores: base r4, rt r5, offset 0
    for nm, op in (("lb", 0x20), ("lh", 0x21), ("lw", 0x23), ("lbu", 0x24), ("lhu", 0x25), ("lwu", 0x27),
                   ("lwl", 0x22), ("lwr", 0x26), ("ldl", 0x1A), ("ldr", 0x1B),
                   ("swl", 0x2A), ("swr", 0x2E), ("sdl", 0x2C), ("sdr", 0x2D), ("lq", 0x1E), ("sq", 0x1F)):
        lines.append(one(f"m_{nm}", itype(op, 4, 5, 0)))
    # the pairs that recomp.py joins into one unaligned access
    for nm, l, rr, d in (("ld", 0x1A, 0x1B, 7), ("lw", 0x22, 0x26, 3), ("sd", 0x2C, 0x2D, 7), ("sw", 0x2A, 0x2E, 3)):
        lines.append(recomp.snippet(f"u_{nm}", [itype(l, 4, 5, d), itype(rr, 4, 5, 0), 0x03E00008, 0]))

    # branch semantics via recompile_function on hand-assembled snippets
    base = 0x00200000
    snippets = {
        # bltzall a0,+2 ; addiu v0,v0,1 (delay) ; addiu v1,v1,1 ; jr ra ; nop
        "b_bltzall": [itype(0x01, 4, 0x12, 2), itype(0x09, 2, 2, 1), itype(0x09, 3, 3, 1), 0x03E00008, 0],
        # beql a0,zero,+2 ; addiu v0,v0,1 (delay, annulled if not taken) ; addiu v1,v1,1 ; jr ra ; nop
        "b_beql": [itype(0x14, 4, 0, 2), itype(0x09, 2, 2, 1), itype(0x09, 3, 3, 1), 0x03E00008, 0],
        # beq a0,zero,+2 ; addiu a0,a0,7 (delay modifies condition reg) ; addiu v1,v1,1 ; jr ra ; nop
        "b_beq": [itype(0x04, 4, 0, 2), itype(0x09, 4, 4, 7), itype(0x09, 3, 3, 1), 0x03E00008, 0],
        # bc1tl +2 ; addiu v0,v0,1 ; addiu v1,v1,1 ; jr ra ; nop
        "b_bc1tl": [(0x11 << 26) | (0x08 << 21) | (0x03 << 16) | 2, itype(0x09, 2, 2, 1), itype(0x09, 3, 3, 1), 0x03E00008, 0],
        # bc1f +2 ; addiu v0,v0,1 ; addiu v1,v1,1 ; jr ra ; nop
        "b_bc1f": [(0x11 << 26) | (0x08 << 21) | (0x00 << 16) | 2, itype(0x09, 2, 2, 1), itype(0x09, 3, 3, 1), 0x03E00008, 0],
    }
    for nm, words in snippets.items():
        lines.append(recomp.snippet(nm, words, base))
        base += 0x100

    with open(os.path.join(ROOT, "runtime", "ee_mem.c"), encoding="utf-8") as f:
        mem_src = f.read()
    vu_stubs = ("void vif0_fifo_write(EEContext *c, const uint32_t *q) {} void vif1_fifo_write(EEContext *c, const uint32_t *q) {}\n"
                "void ee_vu0_callms(EEContext *c, uint32_t pc, uint32_t s) {} void ee_vu1_callms(EEContext *c, uint32_t s) {}\n"
                "uint32_t *ee_vu0_mem(uint32_t a) { static uint32_t q[4]; return q; }\n")
    helpers = vu_stubs + "#define RC_TEXT_BASE 0u\n" + mem_src[mem_src.index("void ee_lq_mmio("):]

    fpu_table = ",\n".join(f'    {{ {c}, 0x{fn:02X}, "{k}", {fd}, "{n}" }}' for c, fn, k, fd, n in tests)
    main_src = HARNESS_MAIN.replace("{ FVALS }", "{ " + ", ".join(f"0x{v:08X}u" for v in FVALS) + " }")
    src = HARNESS_HEAD + "\n".join(lines) + "\n\n" + helpers + "\n\nstatic const FTest g_ftests[] = {\n" + fpu_table + "\n};\n" + main_src
    path = os.path.join(work, "ee_difftest.c")
    with open(path, "w", encoding="utf-8", newline="\n") as f:
        f.write(src)
    return path


HARNESS_HEAD = r'''
#include <stdio.h>
#include <stdlib.h>
#include <math.h>
#include "ee_ctx.h"
#include "ee_mem.h"
#include "ee_rc.h"

uint32_t ee_mmio_rd32(EEContext *ctx, uint32_t addr) { (void)ctx; (void)addr; return 0; }
uint64_t ee_mmio_rd64(EEContext *ctx, uint32_t addr) { (void)ctx; (void)addr; return 0; }
void ee_mmio_wr32(EEContext *ctx, uint32_t addr, uint32_t val) { (void)ctx; (void)addr; (void)val; }
void ee_mmio_wr64(EEContext *ctx, uint32_t addr, uint64_t val) { (void)ctx; (void)addr; (void)val; }
void ee_exec_mmi(EEContext *ctx, uint32_t pc, uint32_t word) { (void)ctx; (void)pc; (void)word; }
void moh_syscall(EEContext *ctx, uint32_t pc) { (void)ctx; (void)pc; }
void moh_break(EEContext *ctx, uint32_t pc, uint32_t code) { (void)ctx; (void)pc; (void)code; }
void moh_dispatch(EEContext *ctx, uint32_t pc) { (void)ctx; (void)pc; }
volatile int g_moh_irq_pending = 0;
void moh_irq_poll(EEContext *ctx) { (void)ctx; }

/* ---------- Reference model: transcription of PCSX2 pcsx2/FPU.cpp (interpreter) ---------- */
typedef union { float f; uint32_t UL; int32_t SL; } FPRreg;
typedef struct { FPRreg fpr[32]; FPRreg ACC; uint32_t fprc31; } RefFPU;
#define PosInfinity 0x7f800000
#define posFmax 0x7F7FFFFF
#define FPUflagC 0X00800000
#define FPUflagI 0X00020000
#define FPUflagD 0X00010000
#define FPUflagO 0X00008000
#define FPUflagU 0X00004000
#define FPUflagSI 0X00000040
#define FPUflagSD 0X00000020
#define FPUflagSO 0X00000010
#define FPUflagSU 0X00000008
#define _ContVal_ R->fprc31
static int checkOverflow(RefFPU *R, uint32_t *xReg, uint32_t cFlagsToSet) {
    if ((*xReg & ~0x80000000u) == PosInfinity) {
        *xReg = (*xReg & 0x80000000u) | posFmax;
        _ContVal_ |= cFlagsToSet;
        return 1;
    } else if (cFlagsToSet & FPUflagO) _ContVal_ &= ~FPUflagO;
    return 0;
}
static int checkUnderflow(RefFPU *R, uint32_t *xReg, uint32_t cFlagsToSet) {
    if (((*xReg & 0x7F800000) == 0) && ((*xReg & 0x007FFFFF) != 0)) {
        *xReg &= 0x80000000;
        _ContVal_ |= cFlagsToSet;
        return 1;
    } else if (cFlagsToSet & FPUflagU) _ContVal_ &= ~FPUflagU;
    return 0;
}
static int checkDivideByZero(RefFPU *R, uint32_t *xReg, uint32_t yDivisorReg, uint32_t zDividendReg, uint32_t f1, uint32_t f2) {
    if ((yDivisorReg & 0x7F800000) == 0) {
        _ContVal_ |= ((zDividendReg & 0x7F800000) == 0) ? f2 : f1;
        *xReg = ((yDivisorReg ^ zDividendReg) & 0x80000000) | posFmax;
        return 1;
    }
    return 0;
}
static float fpuDouble(uint32_t f) {
    FPRreg r;
    switch (f & 0x7f800000) {
        case 0x0: f &= 0x80000000; r.UL = f; return r.f;
        case 0x7f800000: f = (f & 0x80000000) | 0x7f7fffff; r.UL = f; return r.f;
        default: r.UL = f; return r.f;
    }
}
static float stdmax(float a, float b) { return (a < b) ? b : a; }
static float stdmin(float a, float b) { return (b < a) ? b : a; }
#define _FsValUl_ R->fpr[fs].UL
#define _FtValUl_ R->fpr[ft].UL
#define _FdValUl_ R->fpr[fd].UL
#define _FsValf_ R->fpr[fs].f
#define _FtValf_ R->fpr[ft].f
#define _FdValf_ R->fpr[fd].f
#define _FsValSl_ R->fpr[fs].SL
#define _FdValSl_ R->fpr[fd].SL
#define _FAValUl_ R->ACC.UL
#define _FAValf_ R->ACC.f
#define C_cond_S(cond) { _ContVal_ = (fpuDouble(_FsValUl_) cond fpuDouble(_FtValUl_)) ? (_ContVal_ | FPUflagC) : (_ContVal_ & ~FPUflagC); }
static void ref_exec(RefFPU *R, int fn, int fd, int fs, int ft) {
    FPRreg temp;
    switch (fn) {
    case 0x00: _FdValf_ = fpuDouble(_FsValUl_) + fpuDouble(_FtValUl_);
        if (checkOverflow(R, &_FdValUl_, FPUflagO | FPUflagSO)) return; checkUnderflow(R, &_FdValUl_, FPUflagU | FPUflagSU); return;
    case 0x01: _FdValf_ = fpuDouble(_FsValUl_) - fpuDouble(_FtValUl_);
        if (checkOverflow(R, &_FdValUl_, FPUflagO | FPUflagSO)) return; checkUnderflow(R, &_FdValUl_, FPUflagU | FPUflagSU); return;
    case 0x02: _FdValf_ = fpuDouble(_FsValUl_) * fpuDouble(_FtValUl_);
        if (checkOverflow(R, &_FdValUl_, FPUflagO | FPUflagSO)) return; checkUnderflow(R, &_FdValUl_, FPUflagU | FPUflagSU); return;
    case 0x03: {
        uint32_t s = _FsValUl_, t = _FtValUl_;
        if (checkDivideByZero(R, &_FdValUl_, t, s, FPUflagD | FPUflagSD, FPUflagI | FPUflagSI)) return;
        _FdValf_ = fpuDouble(s) / fpuDouble(t);
        if (checkOverflow(R, &_FdValUl_, 0)) return; checkUnderflow(R, &_FdValUl_, 0); return; }
    case 0x04:
        _ContVal_ &= ~(FPUflagI | FPUflagD);
        if ((_FtValUl_ & 0x7F800000) == 0) _FdValUl_ = _FtValUl_ & 0x80000000;
        else if (_FtValUl_ & 0x80000000) { _ContVal_ |= FPUflagI | FPUflagSI; _FdValf_ = sqrtf(fabsf(fpuDouble(_FtValUl_))); }
        else _FdValf_ = sqrtf(fpuDouble(_FtValUl_));
        return;
    case 0x05: _FdValUl_ = _FsValUl_ & 0x7fffffff; _ContVal_ &= ~(FPUflagO | FPUflagU); return;
    case 0x06: _FdValUl_ = _FsValUl_; return;
    case 0x07: _FdValUl_ = (_FsValUl_ ^ 0x80000000); _ContVal_ &= ~(FPUflagO | FPUflagU); return;
    case 0x16: {
        uint32_t s = _FsValUl_, t = _FtValUl_;
        _ContVal_ &= ~(FPUflagD | FPUflagI);
        if ((t & 0x7F800000) == 0) { _ContVal_ |= FPUflagD | FPUflagSD; _FdValUl_ = (t & 0x80000000) | posFmax; return; }
        else if (t & 0x80000000) { _ContVal_ |= FPUflagI | FPUflagSI; temp.f = sqrtf(fabsf(fpuDouble(t))); _FdValf_ = fpuDouble(s) / fpuDouble(temp.UL); }
        else { _FdValf_ = fpuDouble(s) / sqrtf(fpuDouble(t)); }
        if (checkOverflow(R, &_FdValUl_, 0)) return; checkUnderflow(R, &_FdValUl_, 0); return; }
    case 0x18: _FAValf_ = fpuDouble(_FsValUl_) + fpuDouble(_FtValUl_);
        if (checkOverflow(R, &_FAValUl_, FPUflagO | FPUflagSO)) return; checkUnderflow(R, &_FAValUl_, FPUflagU | FPUflagSU); return;
    case 0x19: _FAValf_ = fpuDouble(_FsValUl_) - fpuDouble(_FtValUl_);
        if (checkOverflow(R, &_FAValUl_, FPUflagO | FPUflagSO)) return; checkUnderflow(R, &_FAValUl_, FPUflagU | FPUflagSU); return;
    case 0x1A: _FAValf_ = fpuDouble(_FsValUl_) * fpuDouble(_FtValUl_);
        if (checkOverflow(R, &_FAValUl_, FPUflagO | FPUflagSO)) return; checkUnderflow(R, &_FAValUl_, FPUflagU | FPUflagSU); return;
    case 0x1C: temp.f = fpuDouble(_FsValUl_) * fpuDouble(_FtValUl_); _FdValf_ = fpuDouble(_FAValUl_) + fpuDouble(temp.UL);
        if (checkOverflow(R, &_FdValUl_, FPUflagO | FPUflagSO)) return; checkUnderflow(R, &_FdValUl_, FPUflagU | FPUflagSU); return;
    case 0x1D: temp.f = fpuDouble(_FsValUl_) * fpuDouble(_FtValUl_); _FdValf_ = fpuDouble(_FAValUl_) - fpuDouble(temp.UL);
        if (checkOverflow(R, &_FdValUl_, FPUflagO | FPUflagSO)) return; checkUnderflow(R, &_FdValUl_, FPUflagU | FPUflagSU); return;
    case 0x1E: _FAValf_ += fpuDouble(_FsValUl_) * fpuDouble(_FtValUl_);
        if (checkOverflow(R, &_FAValUl_, FPUflagO | FPUflagSO)) return; checkUnderflow(R, &_FAValUl_, FPUflagU | FPUflagSU); return;
    case 0x1F: _FAValf_ -= fpuDouble(_FsValUl_) * fpuDouble(_FtValUl_);
        if (checkOverflow(R, &_FAValUl_, FPUflagO | FPUflagSO)) return; checkUnderflow(R, &_FAValUl_, FPUflagU | FPUflagSU); return;
    case 0x24:
        if ((_FsValUl_ & 0x7F800000) <= 0x4E800000) _FdValSl_ = (int32_t)_FsValf_;
        else if ((_FsValUl_ & 0x80000000) == 0) _FdValUl_ = 0x7fffffff;
        else _FdValUl_ = 0x80000000;
        return;
    case 0x28: _FdValf_ = stdmax(_FsValf_, _FtValf_); _ContVal_ &= ~(FPUflagO | FPUflagU); return;
    case 0x29: _FdValf_ = stdmin(_FsValf_, _FtValf_); _ContVal_ &= ~(FPUflagO | FPUflagU); return;
    case 0x30: _ContVal_ &= ~FPUflagC; return;
    case 0x32: C_cond_S(==); return;
    case 0x34: C_cond_S(<); return;
    case 0x36: C_cond_S(<=); return;
    }
}

typedef struct { void (*fn)(EEContext *); int op; const char *kind; int fd; const char *name; } FTest;
'''

HARNESS_MAIN = r'''
static const uint32_t g_fvals[] = { FVALS };
#define NFV (sizeof(g_fvals) / sizeof(g_fvals[0]))
static int g_fail = 0, g_checks = 0, g_exempt = 0;
static uint32_t f2u(float f) { uint32_t u; memcpy(&u, &f, 4); return u; }
static float u2f(uint32_t u) { float f; memcpy(&f, &u, 4); return f; }
#define EXPECT(cond, ...) do { g_checks++; if (!(cond)) { g_fail++; if (g_fail < 60) { printf("FAIL: "); printf(__VA_ARGS__); printf("\n"); } } } while (0)

/* max/min: the PCSX2 interpreter uses std::max/min on host floats; the recompiler and real
 * hardware compare bit patterns as sign-magnitude integers. They agree except for Inf/NaN bit
 * patterns, denormals, and +0/-0 ties, which are exempt here and checked separately. */
static int maxmin_exempt(uint32_t a, uint32_t b) {
    uint32_t ea = a & 0x7F800000u, eb = b & 0x7F800000u;
    if (ea == 0x7F800000u || eb == 0x7F800000u || ea == 0 || eb == 0) return 1;
    return 0;
}

static void run_fpu(EEContext *ctx) {
    static const uint32_t accs[] = { 0x00000000u, 0x3F800000u, 0x7F7FFFFFu, 0xFF7FFFFFu, 0x80000000u, 0x00800000u };
    for (size_t ti = 0; ti < sizeof(g_ftests) / sizeof(g_ftests[0]); ti++) {
        const FTest *T = &g_ftests[ti];
        for (size_t i = 0; i < NFV; i++) for (size_t j = 0; j < NFV; j++) for (size_t k = 0; k < sizeof(accs) / 4; k++) {
            if (k && strcmp(T->kind, "macc") && strcmp(T->kind, "acc")) break;
            uint32_t a = g_fvals[i], b = g_fvals[j];
            if ((T->op == 0x28 || T->op == 0x29) && maxmin_exempt(a, b)) { g_exempt++; continue; }
            RefFPU R; memset(&R, 0, sizeof(R));
            for (int q = 0; q < 32; q++) { R.fpr[q].UL = 0x11110000u + q; ctx->f[q].u = 0x11110000u + q; }
            R.fpr[1].UL = a; R.fpr[2].UL = b; ctx->f[1].u = a; ctx->f[2].u = b;
            R.ACC.UL = accs[k]; memcpy(&ctx->facc, &accs[k], 4);
            R.fprc31 = 0x01000001u | (b & 0x00804000u ? 0x0080C000u : 0); ctx->fcr31 = R.fprc31;
            ref_exec(&R, T->op, T->fd, 1, 2);
            T->fn(ctx);
            uint32_t accu; memcpy(&accu, &ctx->facc, 4);
            int ok = 1;
            for (int q = 0; q < 32; q++) if (R.fpr[q].UL != ctx->f[q].u) ok = 0;
            if (R.ACC.UL != accu || ((R.fprc31 ^ ctx->fcr31) & 0x00800000u)) ok = 0;
            EXPECT(ok, "%s fs=%08X ft=%08X acc=%08X: ref fd=%08X acc=%08X fcr31=%08X | got fd=%08X acc=%08X fcr31=%08X",
                   T->name, a, b, accs[k], R.fpr[T->fd].UL, R.ACC.UL, R.fprc31, ctx->f[T->fd].u, accu, ctx->fcr31);
        }
    }
    /* cvt.s.w over integer edge cases */
    static const int32_t iv[] = { 0, 1, -1, 16777217, -16777217, 0x7FFFFFFF, (int32_t)0x80000000, 123456789 };
    for (size_t i = 0; i < sizeof(iv) / 4; i++) {
        ctx->f[1].s = iv[i];
        t_cvt_s_w(ctx);
        float ref = (float)iv[i];
        EXPECT(ctx->f[3].u == f2u(ref), "cvt.s.w %d: got %08X ref %08X", iv[i], ctx->f[3].u, f2u(ref));
    }
}

/* noinline: with operands known at compile time clang folds denormals without FTZ */
static __attribute__((noinline)) uint32_t fop(EEContext *ctx, void (*fn)(EEContext *), uint32_t a, uint32_t b) {
    ctx->f[1].u = a; ctx->f[2].u = b; ctx->fcr31 = 0; void (*volatile call)(EEContext *) = fn; call(ctx); return ctx->f[3].u;
}

/* Hard-coded PS2 values, independent of the model above */
static void run_spot(EEContext *ctx) {
    EXPECT(fop(ctx, t_div_s, 0x3F800000u, 0) == 0x7F7FFFFFu, "1/0 -> +Fmax, D|SD (got %08X fcr %08X)", ctx->f[3].u, ctx->fcr31);
    EXPECT(fop(ctx, t_div_s, 0xBF800000u, 0) == 0xFF7FFFFFu, "-1/+0 -> -Fmax (got %08X)", ctx->f[3].u);
    EXPECT(fop(ctx, t_div_s, 0x3F800000u, 0x80000000u) == 0xFF7FFFFFu, "1/-0 -> -Fmax (got %08X)", ctx->f[3].u);
    EXPECT(fop(ctx, t_div_s, 0, 0) == 0x7F7FFFFFu, "0/0 -> +Fmax, I|SI (got %08X fcr %08X)", ctx->f[3].u, ctx->fcr31);
    EXPECT(fop(ctx, t_div_s, 0x3F800000u, 0x00000001u) == 0x7F7FFFFFu, "1/denormal -> Fmax (got %08X)", ctx->f[3].u);
    /* With round-toward-zero the host already returns Fmax on overflow (no Inf), so as in PCSX2
     * with its default MXCSR the O flag is not raised; Inf (O|SO) only occurs in nearest mode. */
    EXPECT(fop(ctx, t_add_s, 0x7F7FFFFFu, 0x7F7FFFFFu) == 0x7F7FFFFFu, "Fmax+Fmax -> Fmax (got %08X fcr %08X)", ctx->f[3].u, ctx->fcr31);
    EXPECT(fop(ctx, t_mul_s, 0x7F7FFFFFu, 0x7F7FFFFFu) == 0x7F7FFFFFu, "Fmax*Fmax -> Fmax (got %08X)", ctx->f[3].u);
    EXPECT(fop(ctx, t_mul_s, 0xFF7FFFFFu, 0x40000000u) == 0xFF7FFFFFu, "-Fmax*2 -> -Fmax (got %08X)", ctx->f[3].u);
    EXPECT(fop(ctx, t_add_s, 0x7F800000u, 0xFF7FFFFFu) == 0, "Inf-pattern + -Fmax -> 0 (no NaN) (got %08X)", ctx->f[3].u);
    EXPECT(fop(ctx, t_mul_s, 0x7FC00000u, 0) == 0, "NaN-pattern * 0 -> 0 (got %08X)", ctx->f[3].u);
    EXPECT(fop(ctx, t_mul_s, 0x00800000u, 0x3E800000u) == 0, "underflow -> +0 (got %08X)", ctx->f[3].u);
    EXPECT(fop(ctx, t_mul_s, 0x80800000u, 0x3E800000u) == 0x80000000u, "underflow -> -0 (got %08X)", ctx->f[3].u);
    EXPECT(fop(ctx, t_add_s, 0x00000001u, 0) == 0, "denormal operand reads as 0 (got %08X)", ctx->f[3].u);
    EXPECT(fop(ctx, t_sqrt_s, 0, 0xC0800000u) == 0x40000000u, "sqrt(-4) -> 2, I|SI (got %08X fcr %08X)", ctx->f[3].u, ctx->fcr31);
    EXPECT(fop(ctx, t_sqrt_s, 0, 0x80000000u) == 0x80000000u, "sqrt(-0) -> -0 (got %08X)", ctx->f[3].u);
    EXPECT(fop(ctx, t_rsqrt_s, 0x3F800000u, 0) == 0x7F7FFFFFu, "rsqrt(1,0) -> Fmax, D|SD (got %08X)", ctx->f[3].u);
    EXPECT(fop(ctx, t_rsqrt_s, 0x40000000u, 0x40800000u) == 0x3F800000u, "rsqrt(2,4) -> 1 (got %08X)", ctx->f[3].u);
    EXPECT(fop(ctx, t_cvt_w_s, 0x4F400000u, 0) == 0x7FFFFFFFu, "cvt.w.s(3.2e9) -> 0x7FFFFFFF (got %08X)", ctx->f[3].u);
    EXPECT(fop(ctx, t_cvt_w_s, 0xCF400000u, 0) == 0x80000000u, "cvt.w.s(-3.2e9) -> 0x80000000 (got %08X)", ctx->f[3].u);
    EXPECT(fop(ctx, t_cvt_w_s, 0x7FC00000u, 0) == 0x7FFFFFFFu, "cvt.w.s(NaN pattern) -> 0x7FFFFFFF (got %08X)", ctx->f[3].u);
    EXPECT(fop(ctx, t_cvt_w_s, 0xBFF00000u, 0) == 0xFFFFFFFFu, "cvt.w.s(-1.875) -> -1 (truncate) (got %08X)", ctx->f[3].u);
    /* round toward zero (host MXCSR set by ee_fpu_set_host_mode) */
    EXPECT(fop(ctx, t_div_s, 0x3F800000u, 0x40400000u) == 0x3EAAAAAAu, "1/3 chops to 0x3EAAAAAA (got %08X)", ctx->f[3].u);
    EXPECT(fop(ctx, t_div_s, 0xBF800000u, 0x40400000u) == 0xBEAAAAAAu, "-1/3 chops to 0xBEAAAAAA (got %08X)", ctx->f[3].u);
    EXPECT(fop(ctx, t_sub_s, 0x3F800000u, 0x30800000u) == 0x3F7FFFFFu, "1 - 2^-30 chops to 0x3F7FFFFF (got %08X)", ctx->f[3].u);
    EXPECT(fop(ctx, t_add_s, 0x3F800000u, 0x34400000u) == 0x3F800001u, "1 + 1.5ulp chops to 1+1ulp (got %08X)", ctx->f[3].u);
    /* comparisons */
    fop(ctx, t_c_eq_s, 0x00000001u, 0); EXPECT(ctx->fcr31 & 0x00800000u, "c.eq(denormal, 0) true");
    fop(ctx, t_c_eq_s, 0x80000000u, 0); EXPECT(ctx->fcr31 & 0x00800000u, "c.eq(-0, +0) true");
    fop(ctx, t_c_lt_s, 0x80000000u, 0); EXPECT(!(ctx->fcr31 & 0x00800000u), "c.lt(-0, +0) false");
    fop(ctx, t_c_eq_s, 0x7F800000u, 0x7F7FFFFFu); EXPECT(ctx->fcr31 & 0x00800000u, "c.eq(Inf pattern, Fmax) true");
    fop(ctx, t_c_le_s, 0x7FC00000u, 0x7FC00000u); EXPECT(ctx->fcr31 & 0x00800000u, "c.le(NaN pattern, same) true");
    fop(ctx, t_c_lt_s, 0x3F800000u, 0x7F800000u); EXPECT(ctx->fcr31 & 0x00800000u, "c.lt(1, Inf pattern) true");
    /* max/min (hardware integer ordering) */
    EXPECT(fop(ctx, t_max_s, 0x80000000u, 0) == 0, "max(-0,+0) = +0 (got %08X)", ctx->f[3].u);
    EXPECT(fop(ctx, t_min_s, 0, 0x80000000u) == 0x80000000u, "min(+0,-0) = -0 (got %08X)", ctx->f[3].u);
    EXPECT(fop(ctx, t_max_s, 0x7FC00000u, 0x3F800000u) == 0x7FC00000u, "max(NaN pattern, 1) = NaN pattern (got %08X)", ctx->f[3].u);
    EXPECT(fop(ctx, t_min_s, 0xFFC00000u, 0xBF800000u) == 0xFFC00000u, "min(-NaN pattern, -1) = -NaN pattern (got %08X)", ctx->f[3].u);
    EXPECT(fop(ctx, t_max_s, 0xC0000000u, 0xBF800000u) == 0xBF800000u, "max(-2,-1) = -1 (got %08X)", ctx->f[3].u);
    EXPECT(fop(ctx, t_min_s, 0x00000002u, 0x00000001u) == 0x00000001u, "min(denorm2, denorm1) = denorm1 (got %08X)", ctx->f[3].u);
    /* madd overflow of the product clamps before the add */
    ctx->facc = u2f(0xFF7FFFFFu);
    EXPECT(fop(ctx, t_madd_s, 0x7F7FFFFFu, 0x40000000u) == 0, "madd(-Fmax + Fmax*2) = 0 (got %08X)", ctx->f[3].u);
}

static void run_int(EEContext *ctx) {
    EEU128 *r = ctx->r;
#define SET2(a, b) do { r[4].u64[0] = (uint64_t)(a); r[5].u64[0] = (uint64_t)(b); r[2].u64[0] = 0xDEADBEEFCAFEF00Dull; } while (0)
    SET2(7, 0); i_div(ctx); EXPECT(ctx->lo == ~0ull && ctx->hi == 7, "div 7/0: lo=%llX hi=%llX", (unsigned long long)ctx->lo, (unsigned long long)ctx->hi);
    SET2(-7, 0); i_div(ctx); EXPECT(ctx->lo == 1 && ctx->hi == (uint64_t)-7, "div -7/0: lo=%llX hi=%llX", (unsigned long long)ctx->lo, (unsigned long long)ctx->hi);
    SET2(0xFFFFFFFF80000000ull, -1); i_div(ctx); EXPECT(ctx->lo == 0xFFFFFFFF80000000ull && ctx->hi == 0, "div INT_MIN/-1");
    SET2(-7, 2); i_div(ctx); EXPECT(ctx->lo == (uint64_t)-3 && ctx->hi == (uint64_t)-1, "div -7/2");
    SET2(0xFFFFFFF9u, 0); i_divu(ctx); EXPECT(ctx->lo == ~0ull && ctx->hi == 0xFFFFFFFFFFFFFFF9ull, "divu x/0: lo=%llX hi=%llX", (unsigned long long)ctx->lo, (unsigned long long)ctx->hi);
    SET2(0xFFFFFFFEu, 1); i_divu(ctx); EXPECT(ctx->lo == 0xFFFFFFFFFFFFFFFEull && ctx->hi == 0, "divu sign-extends LO");
    SET2(0x7FFFFFFF, 0x7FFFFFFF); i_mult(ctx);
    EXPECT(ctx->lo == 1 && ctx->hi == 0x3FFFFFFF && r[2].u64[0] == 1, "mult rd/lo/hi");
    SET2(-2, 3); i_mult(ctx); EXPECT(ctx->lo == (uint64_t)-6 && ctx->hi == ~0ull && r[2].u64[0] == (uint64_t)-6, "mult neg");
    SET2(0xFFFFFFFFu, 0xFFFFFFFFu); i_multu(ctx);
    EXPECT(ctx->lo == 1 && ctx->hi == 0xFFFFFFFFFFFFFFFEull && r[2].u64[0] == 1, "multu: lo=%llX hi=%llX", (unsigned long long)ctx->lo, (unsigned long long)ctx->hi);
    SET2(0x40000000, 4); i_mult0(ctx); EXPECT(r[2].u64[0] == 0xDEADBEEFCAFEF00Dull && ctx->hi == 1, "mult rd=0 leaves r2");
    SET2(0x7FFFFFFF, 1); i_addu(ctx); EXPECT(r[2].u64[0] == 0xFFFFFFFF80000000ull, "addu sign-extends");
    SET2(0x80000000u, 1); i_subu(ctx); EXPECT(r[2].u64[0] == 0x7FFFFFFF, "subu");
    SET2(33, 0x80000001u); i_sllv(ctx); EXPECT(r[2].u64[0] == 2, "sllv masks shift to 5 bits");
    SET2(0, 0x80000000u); i_srlv(ctx); EXPECT(r[2].u64[0] == 0xFFFFFFFF80000000ull, "srlv 0 sign-extends bit31");
    SET2(4, 0x0000000080000000ull); i_srav(ctx); EXPECT(r[2].u64[0] == 0xFFFFFFFFF8000000ull, "srav uses low word");
    SET2(65, 3); i_dsllv(ctx); EXPECT(r[2].u64[0] == 6, "dsllv masks 6 bits");
    SET2(63, 0x8000000000000000ull); i_dsrlv(ctx); EXPECT(r[2].u64[0] == 1, "dsrlv");
    SET2(63, 0x8000000000000000ull); i_dsrav(ctx); EXPECT(r[2].u64[0] == ~0ull, "dsrav");
    SET2(0x7FFFFFFF, 1); i_dadd(ctx); EXPECT(r[2].u64[0] == 0x80000000ull, "dadd 64-bit");
    SET2(0, 1); i_dsub(ctx); EXPECT(r[2].u64[0] == ~0ull, "dsub");
    SET2(0x100000000ull, 0xFFFFFFFFull); i_slt(ctx); EXPECT(r[2].u64[0] == 0, "slt 64-bit");
    SET2(-1, 1); i_sltu(ctx); EXPECT(r[2].u64[0] == 0, "sltu");
    SET2(0x1234, 0x100000000ull); i_movz(ctx); EXPECT(r[2].u64[0] == 0xDEADBEEFCAFEF00Dull, "movz tests full 64-bit rt");
    SET2(0x1234, 0x100000000ull); i_movn(ctx); EXPECT(r[2].u64[0] == 0x1234, "movn");
    SET2(0, 0); i_nor(ctx); EXPECT(r[2].u64[0] == ~0ull, "nor 64-bit");
    SET2(0, 0x01000001u); i_sll7(ctx); EXPECT(r[2].u64[0] == 0xFFFFFFFF80000080ull, "sll sign-extends");
    SET2(0, 0x1FFFFFFFFull); i_srl0(ctx); EXPECT(r[2].u64[0] == ~0ull, "srl 0 sign-extends low word");
    SET2(0, 0x80000000u); i_sra31(ctx); EXPECT(r[2].u64[0] == ~0ull, "sra 31");
    SET2(0, 0x1u); i_dsll32_4(ctx); EXPECT(r[2].u64[0] == (1ull << 36), "dsll32");
    SET2(0, 0x8000000000000000ull); i_dsrl32_4(ctx); EXPECT(r[2].u64[0] == (1ull << 27), "dsrl32");
    SET2(0, 0x8000000000000000ull); i_dsra32_4(ctx); EXPECT(r[2].u64[0] == 0xFFFFFFFFF8000000ull, "dsra32");
    SET2(0, 0x8000000000000000ull); i_dsra3(ctx); EXPECT(r[2].u64[0] == 0xF000000000000000ull, "dsra");
    SET2(0, 0x8000000000000000ull); i_dsrl3(ctx); EXPECT(r[2].u64[0] == 0x1000000000000000ull, "dsrl");
    SET2(0x100000002ull, 0); i_addiu_neg(ctx); EXPECT(r[2].u64[0] == 0xFFFFFFFFFFFFFFFDull, "addiu 32-bit wrap + sext");
    SET2(0x100000002ull, 0); i_daddiu_neg(ctx); EXPECT(r[2].u64[0] == 0xFFFFFFFDull, "daddiu 64-bit");
    SET2(-2, 0); i_slti_neg(ctx); EXPECT(r[2].u64[0] == 1, "slti");
    SET2(5, 0); i_sltiu_neg(ctx); EXPECT(r[2].u64[0] == 1, "sltiu sign-extended imm compares unsigned");
    SET2(0xFFFFFFFFFFFFFFFFull, 0); i_andi(ctx); EXPECT(r[2].u64[0] == 0x8001, "andi zero-extends");
    i_lui(ctx); EXPECT(r[2].u64[0] == 0xFFFFFFFF80010000ull, "lui sign-extends");
    SET2(0x1A, 0); i_mtsab(ctx); EXPECT(ctx->sa == ((0x1Au ^ 5u) & 15u), "mtsab sa=%u", ctx->sa);
    SET2(0x6, 0); i_mtsah(ctx); EXPECT(ctx->sa == (((6u ^ 3u) & 7u) << 1), "mtsah sa=%u", ctx->sa);
    ctx->f[1].u = 0x80000001u; r[2].u64[0] = 0; i_mfc1(ctx); EXPECT(r[2].u64[0] == 0xFFFFFFFF80000001ull, "mfc1 sign-extends");
    r[4].u64[0] = 0xFFFFFFFF12345678ull; i_mtc1(ctx); EXPECT(ctx->f[3].u == 0x12345678u, "mtc1");
    ctx->fcr31 = 0x01800001u; i_cfc1_31(ctx); EXPECT(r[2].u64[0] == 0x01800001ull, "cfc1 $31");
    i_cfc1_0(ctx); EXPECT(r[2].u64[0] == 0x2E30, "cfc1 $0 = 0x2E30");
    /* COP0 Status.EIE follows di/ei/mtc0 (libkernel DIntr/EIntr critical sections test it) */
    i_di(ctx); i_mfc0_status(ctx); EXPECT(!(r[2].u64[0] & 0x10000) && !g_moh_ei, "di clears Status.EIE (%llX)", (unsigned long long)r[2].u64[0]);
    i_ei(ctx); i_mfc0_status(ctx); EXPECT((r[2].u64[0] & 0x10000) && g_moh_ei, "ei sets Status.EIE (%llX)", (unsigned long long)r[2].u64[0]);
    r[4].u64[0] = 0x70020C17u; i_mtc0_status(ctx); EXPECT(!g_moh_ei, "mtc0 Status without EIE disables");
    r[4].u64[0] = 0x70030C17u; i_mtc0_status(ctx); EXPECT(g_moh_ei, "mtc0 Status with EIE enables");
}

/* Byte-level reference for the unaligned loads/stores (little-endian R5900, PCSX2 semantics) */
static void run_mem(EEContext *ctx) {
    EEU128 *r = ctx->r;
    const uint32_t base = 0x1000;
    for (int size = 4; size <= 8; size += 4) {
        for (int off = 0; off < size; off++) {
            for (int which = 0; which < 4; which++) { /* 0:L-left 1:L-right 2:S-left 3:S-right */
                uint8_t mem[8], reg[8];
                for (int i = 0; i < 8; i++) { mem[i] = (uint8_t)(0xA0 + i); reg[i] = (uint8_t)(0x10 + i); }
                reg[3] = 0x91; /* bit 31 set to observe sign extension */
                memcpy(ctx->ram + base, mem, 8);
                memcpy(&r[5].u64[0], reg, 8);
                r[4].u64[0] = base + off;
                uint8_t eref[8]; uint64_t rref; memcpy(eref, mem, 8); memcpy(&rref, reg, 8);
                uint8_t rb[8]; memcpy(rb, reg, 8);
                int k = off, n = size;
                if (which == 0) { for (int i = 0; i <= k; i++) rb[n - 1 - k + i] = mem[i]; }
                else if (which == 1) { for (int i = k; i < n; i++) rb[i - k] = mem[i]; }
                else if (which == 2) { for (int i = 0; i <= k; i++) eref[i] = reg[n - 1 - k + i]; }
                else { for (int i = k; i < n; i++) eref[i] = reg[i - k]; }
                memcpy(&rref, rb, 8);
                if (size == 4 && which == 0) rref = (uint64_t)(int64_t)(int32_t)(uint32_t)rref;
                if (size == 4 && which == 1 && k == 0) rref = (uint64_t)(int64_t)(int32_t)(uint32_t)rref;
                void (*fn)(EEContext *) = size == 4 ? (which == 0 ? m_lwl : which == 1 ? m_lwr : which == 2 ? m_swl : m_swr)
                                                    : (which == 0 ? m_ldl : which == 1 ? m_ldr : which == 2 ? m_sdl : m_sdr);
                fn(ctx);
                static const char *nm[2][4] = { { "lwl", "lwr", "swl", "swr" }, { "ldl", "ldr", "sdl", "sdr" } };
                if (which < 2) EXPECT(r[5].u64[0] == rref, "%s off=%d: got %016llX ref %016llX", nm[size / 8][which], off,
                                      (unsigned long long)r[5].u64[0], (unsigned long long)rref);
                else EXPECT(memcmp(ctx->ram + base, eref, 8) == 0, "%s off=%d memory mismatch", nm[size / 8][which], off);
            }
        }
    }
    for (int off = 0; off < 8; off++) {
        uint64_t v = 0x91A2B3C4D5E6F708ull, got; uint32_t w;
        r[4].u64[0] = base + off;
        r[5].u64[0] = v; u_sd(ctx); memcpy(&got, ctx->ram + base + off, 8); EXPECT(got == v, "sdl/sdr pair off=%d", off);
        r[5].u64[0] = 1; u_ld(ctx); EXPECT(r[5].u64[0] == v, "ldl/ldr pair off=%d", off);
        r[5].u64[0] = 0x8899AABBCCull; u_sw(ctx); memcpy(&w, ctx->ram + base + off, 4); EXPECT(w == 0x99AABBCCu, "swl/swr pair off=%d", off);
        u_lw(ctx); EXPECT(r[5].u64[0] == 0xFFFFFFFF99AABBCCull, "lwl/lwr pair off=%d", off);
    }
    ee_wr32(ctx, 0x2000u, 0x12345678u);
    EXPECT(ee_rd32(ctx, 0x30002000u) == 0x12345678u && *(uint32_t *)(ctx->ram + 0x20002000u) == 0x12345678u
           && *(uint32_t *)(ctx->ram + 0x30002000u) == 0x12345678u && *(uint32_t *)(ctx->ram + 0x80002000u) == 0x12345678u, "RAM mirrors");
    static const uint8_t pat[16] = { 0x80, 0x81, 0x82, 0x83, 0x84, 0x85, 0x86, 0x87, 0x88, 0x89, 0x8A, 0x8B, 0x8C, 0x8D, 0x8E, 0x8F };
    memcpy(ctx->ram + base, pat, 16);
    r[4].u64[0] = base + 1;
    m_lb(ctx); EXPECT(r[5].u64[0] == 0xFFFFFFFFFFFFFF81ull, "lb sign-extends");
    m_lbu(ctx); EXPECT(r[5].u64[0] == 0x81, "lbu");
    r[4].u64[0] = base + 2;
    m_lh(ctx); EXPECT(r[5].u64[0] == 0xFFFFFFFFFFFF8382ull, "lh sign-extends");
    m_lhu(ctx); EXPECT(r[5].u64[0] == 0x8382, "lhu");
    r[4].u64[0] = base + 4;
    m_lw(ctx); EXPECT(r[5].u64[0] == 0xFFFFFFFF87868584ull, "lw sign-extends");
    m_lwu(ctx); EXPECT(r[5].u64[0] == 0x87868584ull, "lwu zero-extends");
    r[4].u64[0] = base + 0xB;
    m_lq(ctx); EXPECT(memcmp(&r[5], pat, 16) == 0, "lq ignores low 4 address bits");
    r[5].u64[0] = 0x1111111111111111ull; r[5].u64[1] = 0x2222222222222222ull;
    r[4].u64[0] = base + 0x1F;
    m_sq(ctx); EXPECT(memcmp(ctx->ram + base + 0x10, &r[5], 16) == 0, "sq ignores low 4 address bits");
}

static void run_branch(EEContext *ctx) {
    EEU128 *r = ctx->r;
#define BR(fn, a0, fc) do { r[4].u64[0] = (uint64_t)(a0); r[2].u64[0] = 0; r[3].u64[0] = 0; r[31].u64[0] = 0x1234; ctx->fcr31 = (fc); fn(ctx); } while (0)
    BR(b_bltzall, 5, 0); EXPECT(r[2].u64[0] == 0 && r[3].u64[0] == 1 && r[31].u64[0] == 0x00200008u, "bltzall not taken: delay annulled, link still written (ra=%llX)", (unsigned long long)r[31].u64[0]);
    BR(b_bltzall, -5, 0); EXPECT(r[2].u64[0] == 1 && r[3].u64[0] == 0 && r[31].u64[0] == 0x00200008u, "bltzall taken");
    BR(b_beql, 1, 0); EXPECT(r[2].u64[0] == 0 && r[3].u64[0] == 1, "beql not taken annuls delay slot");
    BR(b_beql, 0, 0); EXPECT(r[2].u64[0] == 1 && r[3].u64[0] == 0, "beql taken runs delay slot");
    BR(b_beq, 0, 0); EXPECT(r[3].u64[0] == 0 && r[4].u64[0] == 7, "beq: condition read before delay slot");
    BR(b_beq, 1, 0); EXPECT(r[3].u64[0] == 1 && r[4].u64[0] == 8, "beq not taken runs delay slot");
    BR(b_bc1tl, 0, 0x00800000u); EXPECT(r[2].u64[0] == 1 && r[3].u64[0] == 0, "bc1tl taken");
    BR(b_bc1tl, 0, 0); EXPECT(r[2].u64[0] == 0 && r[3].u64[0] == 1, "bc1tl not taken annuls");
    BR(b_bc1f, 0, 0); EXPECT(r[2].u64[0] == 1 && r[3].u64[0] == 0, "bc1f taken");
}

int main(void) {
    static EEContext c;
    EEContext *ctx = &c;
    if (ee_window_init()) return 2;
    ctx->ram = g_ee_ram;
    ctx->spr = g_ee_spr;
    ee_fpu_set_host_mode();
    run_fpu(ctx);
    run_spot(ctx);
    run_int(ctx);
    run_mem(ctx);
    run_branch(ctx);
    printf("%d checks, %d failures, %d max/min cases exempt from the interpreter model\n", g_checks, g_fail, g_exempt);
    return g_fail ? 1 : 0;
}
'''


def main():
    work = sys.argv[1] if len(sys.argv) > 1 else tempfile.mkdtemp(prefix="ee_difftest_")
    os.makedirs(work, exist_ok=True)
    gen_c(work)
    clang = build.find_clang()
    exe = os.path.join(work, "ee_difftest.exe")
    cmd = [clang, "-std=c11", "-O2", "-frounding-math", "-march=x86-64-v2", "-Wno-unused-label", "-Wno-unused-function", "-o", exe,
           os.path.join(work, "ee_difftest.c"), os.path.join(ROOT, "runtime", "ee_ops.c"),
           os.path.join(ROOT, "runtime", "ee_window.c"),
           f"-I{os.path.join(ROOT, 'runtime')}", "-lm"]
    res = subprocess.run(cmd, capture_output=True, text=True)
    if res.returncode != 0:
        print(res.stderr[:4000])
        return 2
    res = subprocess.run([exe], capture_output=True, text=True)
    print(res.stdout, end="")
    print(res.stderr, end="")
    return res.returncode


if __name__ == "__main__":
    sys.exit(main())
