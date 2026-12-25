#pragma once
/* Operations used by the recompiled code (tools/recomp.py). Guest registers are C locals there, so
 * these helpers take and return values. Results are the same as those of ee_fpu.h, ee_cop2.h and
 * the ctx-based accessors in ee_mem.h.
 *
 * FPU / VU: the host runs with round-toward-zero, FTZ and DAZ (ee_fpu_set_host_mode). In that
 * mode finite operands never give Inf or NaN (overflow rounds to +/-Fmax), and denormals read and
 * write as signed zero. So only an operand that may hold an exponent-255 pattern (loaded from
 * memory or moved from a GPR) needs a clamp; recomp.py tracks which registers can. The FCR31
 * O/U/I/D and VU0 status flags are not produced: the game never reads them (no cfc1, no cfc2 $16).
 * Units that include this header are built with -frounding-math. */
#include <math.h>
#include <smmintrin.h>
#include <string.h>
#include "ee_ctx.h"
#include "ee_mem.h"
#include "ee_fpu.h"
#include "ee_mmi_inline.h"
#include "vu_fmac.h"

#define RCI static inline __attribute__((always_inline))
typedef uint16_t __attribute__((may_alias, aligned(1))) rc_u16;
typedef uint32_t __attribute__((may_alias, aligned(1))) rc_u32;
typedef uint64_t __attribute__((may_alias, aligned(1))) rc_u64;
typedef float    __attribute__((may_alias, aligned(1))) rc_f32;

/* ---- Memory. M = ctx->ram is the base of a 4 GB host window laid out like the guest address
 * space (runtime/ee_mem.c ee_mem_init): RAM and its mirrors, and the scratchpad. Only the I/O
 * segment 0x1xxxxxxx is left to a function call. ---- */
#define RC_IO(a) __builtin_expect(((a) >> 28) == 1u, 0)

RCI uint32_t rc_rd8(EEContext *ctx, uint8_t *M, uint32_t a)  { return RC_IO(a) ? ee_rd8(ctx, a) : M[a]; }
RCI uint32_t rc_rd16(EEContext *ctx, uint8_t *M, uint32_t a) { return RC_IO(a) ? ee_rd16(ctx, a) : *(rc_u16 *)(M + a); }
RCI uint32_t rc_rd32(EEContext *ctx, uint8_t *M, uint32_t a) { return RC_IO(a) ? ee_mmio_rd32(ctx, a) : *(rc_u32 *)(M + a); }
RCI uint64_t rc_rd64(EEContext *ctx, uint8_t *M, uint32_t a) { return RC_IO(a) ? ee_mmio_rd64(ctx, a) : *(rc_u64 *)(M + a); }
RCI float    rc_rdf(EEContext *ctx, uint8_t *M, uint32_t a)  { return RC_IO(a) ? fpu_u2f(ee_mmio_rd32(ctx, a)) : *(rc_f32 *)(M + a); }
RCI void rc_wr8(EEContext *ctx, uint8_t *M, uint32_t a, uint8_t v)   { if (RC_IO(a)) ee_mmio_wr32(ctx, a, v); else M[a] = v; }
RCI void rc_wr16(EEContext *ctx, uint8_t *M, uint32_t a, uint16_t v) { if (RC_IO(a)) ee_mmio_wr32(ctx, a, v); else *(rc_u16 *)(M + a) = v; }
RCI void rc_wr32(EEContext *ctx, uint8_t *M, uint32_t a, uint32_t v) { if (RC_IO(a)) ee_mmio_wr32(ctx, a, v); else *(rc_u32 *)(M + a) = v; }
RCI void rc_wr64(EEContext *ctx, uint8_t *M, uint32_t a, uint64_t v) { if (RC_IO(a)) ee_mmio_wr64(ctx, a, v); else *(rc_u64 *)(M + a) = v; }
RCI void rc_wrf(EEContext *ctx, uint8_t *M, uint32_t a, float v)     { if (RC_IO(a)) ee_mmio_wr32(ctx, a, fpu_f2u(v)); else *(rc_f32 *)(M + a) = v; }

/* lq / sq: the pair of 64-bit halves */
#define RC_LQ(lo, hi, addr) do { uint32_t _a = (addr) & ~15u; uint64_t _l, _h; \
    if (RC_IO(_a)) { _l = ee_mmio_rd64(ctx, _a); _h = ee_mmio_rd64(ctx, _a + 8u); } \
    else { _l = *(rc_u64 *)(M + _a); _h = *(rc_u64 *)(M + _a + 8u); } (lo) = _l; (hi) = _h; } while (0)
RCI void rc_sq(EEContext *ctx, uint8_t *M, uint32_t a, uint64_t lo, uint64_t hi) {
    a &= ~15u;
    if (RC_IO(a)) { ee_sq_mmio_v(ctx, a, lo, hi); return; }
    *(rc_u64 *)(M + a) = lo;
    *(rc_u64 *)(M + a + 8u) = hi;
}
RCI __m128 rc_lqv(EEContext *ctx, uint8_t *M, uint32_t a) {
    a &= ~15u;
    if (RC_IO(a)) { uint64_t l = ee_mmio_rd64(ctx, a); return _mm_castsi128_ps(_mm_set_epi64x((long long)ee_mmio_rd64(ctx, a + 8u), (long long)l)); }
    return _mm_loadu_ps((const float *)(M + a));
}
RCI void rc_sqv(EEContext *ctx, uint8_t *M, uint32_t a, __m128 v) {
    a &= ~15u;
    if (RC_IO(a)) { __m128i i = _mm_castps_si128(v); ee_sq_mmio_v(ctx, a, (uint64_t)_mm_cvtsi128_si64(i), (uint64_t)_mm_extract_epi64(i, 1)); return; }
    _mm_storeu_ps((float *)(M + a), v);
}

/* Unaligned halves. recomp.py joins the usual pairs (ldl/ldr, sdl/sdr, lwl/lwr, swl/swr on one
 * address) into plain unaligned accesses; these remain for the others. */
RCI uint64_t rc_lwl(EEContext *ctx, uint8_t *M, uint64_t cur, uint32_t a) {
    uint32_t s = (a & 3u) * 8u, m = rc_rd32(ctx, M, a & ~3u);
    return (uint64_t)(int64_t)(int32_t)(((uint32_t)cur & (uint32_t)(0x00FFFFFFu >> s)) | (m << (24u - s)));
}
RCI uint64_t rc_lwr(EEContext *ctx, uint8_t *M, uint64_t cur, uint32_t a) {
    uint32_t s = (a & 3u) * 8u, m = rc_rd32(ctx, M, a & ~3u);
    if (s == 0u) return (uint64_t)(int64_t)(int32_t)m;
    return (cur & 0xFFFFFFFF00000000ull) | ((uint32_t)cur & (0xFFFFFF00u << (24u - s))) | (m >> s);
}
RCI void rc_swl(EEContext *ctx, uint8_t *M, uint32_t v, uint32_t a) {
    uint32_t s = (a & 3u) * 8u, m = rc_rd32(ctx, M, a & ~3u);
    rc_wr32(ctx, M, a & ~3u, (m & (s == 24u ? 0u : 0xFFFFFF00u << s)) | (v >> (24u - s)));
}
RCI void rc_swr(EEContext *ctx, uint8_t *M, uint32_t v, uint32_t a) {
    uint32_t s = (a & 3u) * 8u, m = rc_rd32(ctx, M, a & ~3u);
    rc_wr32(ctx, M, a & ~3u, (m & (s == 0u ? 0u : 0x00FFFFFFu >> (24u - s))) | (v << s));
}
RCI uint64_t rc_ldl(EEContext *ctx, uint8_t *M, uint64_t cur, uint32_t a) {
    uint32_t s = (a & 7u) * 8u; uint64_t m = rc_rd64(ctx, M, a & ~7u);
    return (cur & (0x00FFFFFFFFFFFFFFull >> s)) | (m << (56u - s));
}
RCI uint64_t rc_ldr(EEContext *ctx, uint8_t *M, uint64_t cur, uint32_t a) {
    uint32_t s = (a & 7u) * 8u; uint64_t m = rc_rd64(ctx, M, a & ~7u);
    return s == 0u ? m : (cur & (0xFFFFFFFFFFFFFF00ull << (56u - s))) | (m >> s);
}
RCI void rc_sdl(EEContext *ctx, uint8_t *M, uint64_t v, uint32_t a) {
    uint32_t s = (a & 7u) * 8u; uint64_t m = rc_rd64(ctx, M, a & ~7u);
    rc_wr64(ctx, M, a & ~7u, (m & (s == 56u ? 0ull : 0xFFFFFFFFFFFFFF00ull << s)) | (v >> (56u - s)));
}
RCI void rc_sdr(EEContext *ctx, uint8_t *M, uint64_t v, uint32_t a) {
    uint32_t s = (a & 7u) * 8u; uint64_t m = rc_rd64(ctx, M, a & ~7u);
    rc_wr64(ctx, M, a & ~7u, (m & (s == 0u ? 0ull : 0x00FFFFFFFFFFFFFFull >> (56u - s))) | (v << s));
}

/* ---- Integer divide ---- */
#define RC_DIV(lo, hi, a, b) do { int32_t _a = (a), _b = (b); \
    if (_b == 0) { (lo) = (uint64_t)(int64_t)(_a < 0 ? 1 : -1); (hi) = (uint64_t)(int64_t)_a; } \
    else if (_a == INT32_MIN && _b == -1) { (lo) = (uint64_t)(int64_t)INT32_MIN; (hi) = 0; } \
    else { (lo) = (uint64_t)(int64_t)(_a / _b); (hi) = (uint64_t)(int64_t)(_a % _b); } } while (0)
#define RC_DIVU(lo, hi, a, b) do { uint32_t _a = (a), _b = (b); \
    if (_b == 0) { (lo) = ~0ull; (hi) = (uint64_t)(int64_t)(int32_t)_a; } \
    else { (lo) = (uint64_t)(int64_t)(int32_t)(_a / _b); (hi) = (uint64_t)(int64_t)(int32_t)(_a % _b); } } while (0)

/* ---- FPU ---- */
RCI __m128i rc_clampi(__m128i v) { /* exponent 255 -> +/-Fmax */
    return _mm_min_epu32(_mm_min_epi32(v, _mm_set1_epi32(0x7F7FFFFF)), _mm_set1_epi32((int)0xFF7FFFFFu));
}
RCI float rc_fc(float f) { return _mm_cvtss_f32(_mm_castsi128_ps(rc_clampi(_mm_castps_si128(_mm_set_ss(f))))); }
RCI float rc_fdiv(float s, float t) { /* finite operands */
    uint32_t tu = fpu_f2u(t);
    if (__builtin_expect((tu & FPU_EXP) == 0, 0)) return fpu_u2f(((fpu_f2u(s) ^ tu) & FPU_SIGN) | FPU_FMAX);
    return s / t;
}
RCI float rc_fsqrt(float t) {
    uint32_t u = fpu_f2u(t);
    if (__builtin_expect((u & FPU_EXP) == 0, 0)) return fpu_u2f(u & FPU_SIGN);
    return _mm_cvtss_f32(_mm_sqrt_ss(_mm_set_ss(fpu_u2f(u & 0x7FFFFFFFu))));
}
RCI float rc_frsqrt(float s, float t) {
    uint32_t u = fpu_f2u(t);
    if (__builtin_expect((u & FPU_EXP) == 0, 0)) return fpu_u2f((u & FPU_SIGN) | FPU_FMAX);
    return s / _mm_cvtss_f32(_mm_sqrt_ss(_mm_set_ss(fpu_u2f(u & 0x7FFFFFFFu))));
}
RCI float rc_fabs(float f) { return fpu_u2f(fpu_f2u(f) & 0x7FFFFFFFu); }
RCI float rc_fneg(float f) { return fpu_u2f(fpu_f2u(f) ^ FPU_SIGN); }
/* sign-magnitude order on the raw patterns: signed compare, reversed when both are negative */
RCI float rc_fmax(float a, float b) {
    int32_t s = (int32_t)fpu_f2u(a), t = (int32_t)fpu_f2u(b);
    return fpu_u2f((uint32_t)(((s & t) < 0) ? (s < t ? s : t) : (s > t ? s : t)));
}
RCI float rc_fmin(float a, float b) {
    int32_t s = (int32_t)fpu_f2u(a), t = (int32_t)fpu_f2u(b);
    return fpu_u2f((uint32_t)(((s & t) < 0) ? (s > t ? s : t) : (s < t ? s : t)));
}
RCI float rc_cvtws(float f) {
    uint32_t u = fpu_f2u(f);
    if (__builtin_expect((u & FPU_EXP) <= 0x4E800000u, 1)) return fpu_u2f((uint32_t)_mm_cvttss_si32(_mm_set_ss(f)));
    return fpu_u2f((u & FPU_SIGN) ? 0x80000000u : 0x7FFFFFFFu);
}
RCI float rc_cvtsw(float f) { return _mm_cvtss_f32(_mm_cvtepi32_ps(_mm_castps_si128(_mm_set_ss(f)))); }

/* ---- VU0 macro mode ---- */
RCI __m128 rc_vc(__m128 v) { return _mm_castsi128_ps(rc_clampi(_mm_castps_si128(v))); }
RCI __m128 rc_vf0(void) { return _mm_castsi128_ps(_mm_set_epi32(0x3F800000, 0, 0, 0)); }
/* dest: bit 3 = x .. bit 0 = w */
#define RC_BL(d) ((((d) >> 3) & 1) | (((d) >> 1) & 2) | (((d) << 1) & 4) | (((d) << 3) & 8))
#define RC_MERGE(old, v, d) _mm_blend_ps((old), (v), RC_BL(d))
#define RC_SPLAT(v, l) _mm_shuffle_ps((v), (v), (l) * 0x55)
RCI __m128 rc_cross(__m128 a, __m128 b) { /* x = a.y*b.z, y = a.z*b.x, z = a.x*b.y */
    return _mm_mul_ps(_mm_shuffle_ps(a, a, _MM_SHUFFLE(3, 0, 2, 1)), _mm_shuffle_ps(b, b, _MM_SHUFFLE(3, 1, 0, 2)));
}
#define RC_LANE(v, l) _mm_cvtss_f32(_mm_shuffle_ps((v), (v), (l)))
RCI float rc_vsqrt(float t) { return _mm_cvtss_f32(_mm_sqrt_ss(_mm_set_ss(rc_fabs(t)))); }
RCI float rc_vrsqrt(float s, float t) {
    uint32_t u = fpu_f2u(t);
    if (__builtin_expect((u & FPU_EXP) == 0, 0)) return fpu_u2f((fpu_f2u(s) & FPU_SIGN) | FPU_FMAX);
    return s / rc_vsqrt(t);
}
#define RC_V2G(lo, hi, v) do { __m128i _i = _mm_castps_si128(v); (lo) = (uint64_t)_mm_cvtsi128_si64(_i); (hi) = (uint64_t)_mm_extract_epi64(_i, 1); } while (0)
#define RC_I2G(lo, hi, v) do { __m128i _i = (v); (lo) = (uint64_t)_mm_cvtsi128_si64(_i); (hi) = (uint64_t)_mm_extract_epi64(_i, 1); } while (0)
#define RC_G2I(lo, hi) _mm_set_epi64x((long long)(hi), (long long)(lo))
#define RC_G2V(lo, hi) _mm_castsi128_ps(RC_G2I(lo, hi))
RCI __m128i rc_qfsrv(__m128i s, __m128i t, uint32_t sa) { /* (rs:rt) >> SA bytes */
    uint8_t buf[32];
    _mm_storeu_si128((__m128i *)buf, t);
    _mm_storeu_si128((__m128i *)(buf + 16), s);
    return _mm_loadu_si128((const __m128i *)(buf + (sa & 0xFu)));
}

/* ---- Control ---- */
#define RC_POLL() do { if (__builtin_expect(g_moh_irq_pending, 0)) moh_irq_poll(ctx); } while (0)
void moh_spin_wait(EEContext *ctx); /* back-edge of a loop that only waits for memory to change */

/* Indirect calls: one table slot per instruction word of .text (generated/recomp_table.c) */
typedef void (*MohFn)(EEContext *);
extern const MohFn g_moh_fn[];
#define RC_CALL(t) do { uint32_t _t = (t), _i = (_t - RC_TEXT_BASE) >> 2; MohFn _f; \
    if (__builtin_expect(_i < RC_TEXT_WORDS && !(_t & 3u) && (_f = g_moh_fn[_i]) != 0, 1)) _f(ctx); else moh_dispatch(ctx, _t); } while (0)
