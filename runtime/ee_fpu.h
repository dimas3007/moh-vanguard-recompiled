/* R5900 COP1 (FPU) single-precision semantics, used by the recompiled code.
 *
 * The PS2 FPU is not IEEE 754: it has no Inf/NaN/denormals. These helpers follow the PCSX2
 * interpreter (pcsx2/FPU.cpp):
 *  - fpu_in (PCSX2 fpuDouble): operands with exponent 0 read as signed zero, operands with
 *    exponent 255 (Inf/NaN bit patterns, which are ordinary huge numbers on the PS2) read as
 *    +/-Fmax (0x7F7FFFFF).
 *  - results that overflow to Inf become +/-Fmax and set O|SO; denormal results flush to
 *    signed zero and set U|SU (checkOverflow / checkUnderflow).
 *  - div.s / rsqrt.s by zero give +/-Fmax and set D|SD (I|SI for 0/0); sqrt.s / rsqrt.s of a
 *    negative operand use its absolute value and set I|SI; sqrt(-0) = -0.
 *  - cvt.w.s saturates to 0x7FFFFFFF / 0x80000000.
 *  - max.s / min.s compare the raw bit patterns as sign-magnitude integers, as the hardware
 *    (and the PCSX2 recompiler) do, so any bit pattern is ordered and copied unchanged.
 * Rounding toward zero comes from the host MXCSR (ee_fpu_set_host_mode, PCSX2's default EE
 * MXCSR 0xFFC0: round toward zero + FTZ + DAZ), set on every thread/fiber that runs EE code. */
#pragma once
/* The host rounding mode is not the default, so the compiler must not constant-fold or
 * reorder FP operations as if it were (e.g. li.s 1.0 / li.s 3.0 / div.s in one function). This
 * applies to the rest of every translation unit that includes this header. */
#pragma STDC FENV_ACCESS ON
#include <math.h>
#include <string.h>
#include "ee_ctx.h"

#define FPU_FLAG_C  0x00800000u
#define FPU_FLAG_I  0x00020000u
#define FPU_FLAG_D  0x00010000u
#define FPU_FLAG_O  0x00008000u
#define FPU_FLAG_U  0x00004000u
#define FPU_FLAG_SI 0x00000040u
#define FPU_FLAG_SD 0x00000020u
#define FPU_FLAG_SO 0x00000010u
#define FPU_FLAG_SU 0x00000008u
#define FPU_FMAX    0x7F7FFFFFu
#define FPU_SIGN    0x80000000u
#define FPU_EXP     0x7F800000u

#define FPU_INLINE static inline __attribute__((always_inline))

FPU_INLINE uint32_t fpu_f2u(float f) { uint32_t u; memcpy(&u, &f, 4); return u; }
FPU_INLINE float fpu_u2f(uint32_t u) { float f; memcpy(&f, &u, 4); return f; }

/* PCSX2 fpuDouble */
FPU_INLINE float fpu_in(uint32_t u) {
    uint32_t e = u & FPU_EXP;
    if (__builtin_expect(e == 0, 0)) u &= FPU_SIGN;
    else if (__builtin_expect(e == FPU_EXP, 0)) u = (u & FPU_SIGN) | FPU_FMAX;
    return fpu_u2f(u);
}

/* checkOverflow(O|SO) + checkUnderflow(U|SU) */
FPU_INLINE uint32_t fpu_res(EEContext *ctx, float f) {
    uint32_t u = fpu_f2u(f);
    uint32_t e = u & FPU_EXP;
    if (__builtin_expect(e == FPU_EXP, 0)) {
        ctx->fcr31 |= FPU_FLAG_O | FPU_FLAG_SO;
        return (u & FPU_SIGN) | FPU_FMAX;
    }
    if (__builtin_expect(e == 0 && (u & 0x007FFFFFu) != 0, 0)) {
        ctx->fcr31 = (ctx->fcr31 & ~FPU_FLAG_O) | FPU_FLAG_U | FPU_FLAG_SU;
        return u & FPU_SIGN;
    }
    ctx->fcr31 &= ~(FPU_FLAG_O | FPU_FLAG_U);
    return u;
}

/* checkOverflow(0) + checkUnderflow(0): clamp/flush without touching flags */
FPU_INLINE uint32_t fpu_res_nf(float f) {
    uint32_t u = fpu_f2u(f);
    uint32_t e = u & FPU_EXP;
    if (__builtin_expect(e == FPU_EXP, 0)) return (u & FPU_SIGN) | FPU_FMAX;
    if (__builtin_expect(e == 0, 0)) return u & FPU_SIGN;
    return u;
}

FPU_INLINE float fpu_acc(const EEContext *ctx) { return ctx->facc; }
FPU_INLINE void fpu_set_acc(EEContext *ctx, uint32_t u) { ctx->facc = fpu_u2f(u); }

FPU_INLINE void fpu_add(EEContext *ctx, int fd, int fs, int ft) {
    ctx->f[fd].u = fpu_res(ctx, fpu_in(ctx->f[fs].u) + fpu_in(ctx->f[ft].u));
}
FPU_INLINE void fpu_sub(EEContext *ctx, int fd, int fs, int ft) {
    ctx->f[fd].u = fpu_res(ctx, fpu_in(ctx->f[fs].u) - fpu_in(ctx->f[ft].u));
}
FPU_INLINE void fpu_mul(EEContext *ctx, int fd, int fs, int ft) {
    ctx->f[fd].u = fpu_res(ctx, fpu_in(ctx->f[fs].u) * fpu_in(ctx->f[ft].u));
}
FPU_INLINE void fpu_div(EEContext *ctx, int fd, int fs, int ft) {
    uint32_t s = ctx->f[fs].u, t = ctx->f[ft].u;
    if (__builtin_expect((t & FPU_EXP) == 0, 0)) {
        ctx->fcr31 |= ((s & FPU_EXP) == 0) ? (FPU_FLAG_I | FPU_FLAG_SI) : (FPU_FLAG_D | FPU_FLAG_SD);
        ctx->f[fd].u = ((s ^ t) & FPU_SIGN) | FPU_FMAX;
        return;
    }
    ctx->f[fd].u = fpu_res_nf(fpu_in(s) / fpu_in(t));
}
FPU_INLINE void fpu_sqrt(EEContext *ctx, int fd, int ft) {
    uint32_t t = ctx->f[ft].u;
    ctx->fcr31 &= ~(FPU_FLAG_I | FPU_FLAG_D);
    if ((t & FPU_EXP) == 0) { ctx->f[fd].u = t & FPU_SIGN; return; }
    if (t & FPU_SIGN) ctx->fcr31 |= FPU_FLAG_I | FPU_FLAG_SI;
    ctx->f[fd].f = sqrtf(fabsf(fpu_in(t)));
}
FPU_INLINE void fpu_rsqrt(EEContext *ctx, int fd, int fs, int ft) {
    uint32_t s = ctx->f[fs].u, t = ctx->f[ft].u;
    float r;
    ctx->fcr31 &= ~(FPU_FLAG_D | FPU_FLAG_I);
    if ((t & FPU_EXP) == 0) {
        ctx->fcr31 |= FPU_FLAG_D | FPU_FLAG_SD;
        ctx->f[fd].u = (t & FPU_SIGN) | FPU_FMAX;
        return;
    }
    /* single-precision sqrt then divide, both rounded (toward zero), as PCSX2 (sqrtss/divss) */
    if (t & FPU_SIGN) {
        ctx->fcr31 |= FPU_FLAG_I | FPU_FLAG_SI;
        float tmp = sqrtf(fabsf(fpu_in(t)));
        r = fpu_in(s) / fpu_in(fpu_f2u(tmp));
    } else {
        r = fpu_in(s) / sqrtf(fpu_in(t));
    }
    ctx->f[fd].u = fpu_res_nf(r);
}
FPU_INLINE void fpu_abs(EEContext *ctx, int fd, int fs) {
    ctx->f[fd].u = ctx->f[fs].u & 0x7FFFFFFFu;
    ctx->fcr31 &= ~(FPU_FLAG_O | FPU_FLAG_U);
}
FPU_INLINE void fpu_neg(EEContext *ctx, int fd, int fs) {
    ctx->f[fd].u = ctx->f[fs].u ^ FPU_SIGN;
    ctx->fcr31 &= ~(FPU_FLAG_O | FPU_FLAG_U);
}
FPU_INLINE void fpu_adda(EEContext *ctx, int fs, int ft) {
    fpu_set_acc(ctx, fpu_res(ctx, fpu_in(ctx->f[fs].u) + fpu_in(ctx->f[ft].u)));
}
FPU_INLINE void fpu_suba(EEContext *ctx, int fs, int ft) {
    fpu_set_acc(ctx, fpu_res(ctx, fpu_in(ctx->f[fs].u) - fpu_in(ctx->f[ft].u)));
}
FPU_INLINE void fpu_mula(EEContext *ctx, int fs, int ft) {
    fpu_set_acc(ctx, fpu_res(ctx, fpu_in(ctx->f[fs].u) * fpu_in(ctx->f[ft].u)));
}
FPU_INLINE void fpu_madd(EEContext *ctx, int fd, int fs, int ft) {
    float p = fpu_in(ctx->f[fs].u) * fpu_in(ctx->f[ft].u);
    ctx->f[fd].u = fpu_res(ctx, fpu_in(fpu_f2u(fpu_acc(ctx))) + fpu_in(fpu_f2u(p)));
}
FPU_INLINE void fpu_msub(EEContext *ctx, int fd, int fs, int ft) {
    float p = fpu_in(ctx->f[fs].u) * fpu_in(ctx->f[ft].u);
    ctx->f[fd].u = fpu_res(ctx, fpu_in(fpu_f2u(fpu_acc(ctx))) - fpu_in(fpu_f2u(p)));
}
FPU_INLINE void fpu_madda(EEContext *ctx, int fs, int ft) {
    float p = fpu_in(ctx->f[fs].u) * fpu_in(ctx->f[ft].u);
    fpu_set_acc(ctx, fpu_res(ctx, fpu_acc(ctx) + p));
}
FPU_INLINE void fpu_msuba(EEContext *ctx, int fs, int ft) {
    float p = fpu_in(ctx->f[fs].u) * fpu_in(ctx->f[ft].u);
    fpu_set_acc(ctx, fpu_res(ctx, fpu_acc(ctx) - p));
}

/* Sign-magnitude ordering key of a raw single: -x < -0 == +0 < +x, Inf/NaN patterns included */
FPU_INLINE int32_t fpu_key(uint32_t u) {
    return (u & FPU_SIGN) ? -(int32_t)(u & 0x7FFFFFFFu) : (int32_t)u;
}
FPU_INLINE void fpu_max(EEContext *ctx, int fd, int fs, int ft) {
    uint32_t s = ctx->f[fs].u, t = ctx->f[ft].u;
    int32_t ks = fpu_key(s), kt = fpu_key(t);
    /* +0 beats -0 (integer compare of the raw patterns) */
    ctx->f[fd].u = (ks > kt || (ks == kt && !(s & FPU_SIGN))) ? s : t;
    ctx->fcr31 &= ~(FPU_FLAG_O | FPU_FLAG_U);
}
FPU_INLINE void fpu_min(EEContext *ctx, int fd, int fs, int ft) {
    uint32_t s = ctx->f[fs].u, t = ctx->f[ft].u;
    int32_t ks = fpu_key(s), kt = fpu_key(t);
    ctx->f[fd].u = (ks < kt || (ks == kt && (s & FPU_SIGN))) ? s : t;
    ctx->fcr31 &= ~(FPU_FLAG_O | FPU_FLAG_U);
}

FPU_INLINE void fpu_setc(EEContext *ctx, int c) {
    ctx->fcr31 = c ? (ctx->fcr31 | FPU_FLAG_C) : (ctx->fcr31 & ~FPU_FLAG_C);
}
FPU_INLINE void fpu_c_eq(EEContext *ctx, int fs, int ft) { fpu_setc(ctx, fpu_in(ctx->f[fs].u) == fpu_in(ctx->f[ft].u)); }
FPU_INLINE void fpu_c_lt(EEContext *ctx, int fs, int ft) { fpu_setc(ctx, fpu_in(ctx->f[fs].u) <  fpu_in(ctx->f[ft].u)); }
FPU_INLINE void fpu_c_le(EEContext *ctx, int fs, int ft) { fpu_setc(ctx, fpu_in(ctx->f[fs].u) <= fpu_in(ctx->f[ft].u)); }

FPU_INLINE void fpu_cvt_w_s(EEContext *ctx, int fd, int fs) {
    uint32_t u = ctx->f[fs].u;
    if ((u & FPU_EXP) <= 0x4E800000u) ctx->f[fd].s = (int32_t)fpu_u2f(u);
    else ctx->f[fd].u = (u & FPU_SIGN) ? 0x80000000u : 0x7FFFFFFFu;
}
FPU_INLINE void fpu_cvt_s_w(EEContext *ctx, int fd, int fs) {
    ctx->f[fd].f = (float)ctx->f[fs].s;
}
