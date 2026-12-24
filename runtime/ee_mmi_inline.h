#pragma once
/* Inline SSE2 forms of the common MMI operations. tools/recomp.py emits these where MMI_INLINE
 * lists the operation and ee_exec_mmi (ee_mmi.c) for the rest; both give the same results
 * (tools/test/mmi_difftest.py). s = rs, t = rt, as in the instruction. */
#include <emmintrin.h>
#include <string.h>
#include "ee_ctx.h"

static inline __m128i mmi_ld(const EEContext *ctx, int n) { return _mm_loadu_si128((const __m128i *)&ctx->r[n]); }
static inline void mmi_st(EEContext *ctx, int n, __m128i v) { _mm_storeu_si128((__m128i *)&ctx->r[n], v); }

static inline __m128i mmi_not(__m128i v) { return _mm_xor_si128(v, _mm_set1_epi32(-1)); }
static inline __m128i mmi_sel(__m128i m, __m128i a, __m128i b) { /* m ? a : b */
    return _mm_or_si128(_mm_and_si128(m, a), _mm_andnot_si128(m, b));
}
static inline __m128i mmi_pmaxw(__m128i s, __m128i t) { return mmi_sel(_mm_cmpgt_epi32(s, t), s, t); }
static inline __m128i mmi_pminw(__m128i s, __m128i t) { return mmi_sel(_mm_cmpgt_epi32(s, t), t, s); }
static inline __m128i mmi_ppacw(__m128i s, __m128i t) {
    return _mm_castps_si128(_mm_shuffle_ps(_mm_castsi128_ps(t), _mm_castsi128_ps(s), _MM_SHUFFLE(2, 0, 2, 0)));
}
static inline __m128i mmi_ppach(__m128i s, __m128i t) {
    return _mm_packs_epi32(_mm_srai_epi32(_mm_slli_epi32(t, 16), 16), _mm_srai_epi32(_mm_slli_epi32(s, 16), 16));
}
static inline __m128i mmi_ppacb(__m128i s, __m128i t) {
    const __m128i m = _mm_set1_epi16(0xFF);
    return _mm_packus_epi16(_mm_and_si128(t, m), _mm_and_si128(s, m));
}
static inline __m128i mmi_padduw(__m128i s, __m128i t) {
    __m128i sum = _mm_add_epi32(s, t), sign = _mm_set1_epi32((int)0x80000000u);
    return _mm_or_si128(sum, _mm_cmpgt_epi32(_mm_xor_si128(s, sign), _mm_xor_si128(sum, sign))); /* carry: all ones */
}
static inline __m128i mmi_qfsrv(const EEContext *ctx, __m128i s, __m128i t) { /* (rs:rt) >> SA bytes */
    uint8_t buf[32];
    _mm_storeu_si128((__m128i *)buf, t);
    _mm_storeu_si128((__m128i *)(buf + 16), s);
    return _mm_loadu_si128((const __m128i *)(buf + (ctx->sa & 0xFu)));
}
#define MMI_SHUFH(v, imm) _mm_shufflehi_epi16(_mm_shufflelo_epi16((v), (imm)), (imm))

/* MULT1: 32x32 signed into LO1/HI1, low word also to rd */
static inline void mmi_mult1(EEContext *ctx, int rd, int rs, int rt) {
    int64_t p = (int64_t)ctx->r[rs].s32[0] * (int64_t)ctx->r[rt].s32[0];
    ctx->lo1 = (uint64_t)(int64_t)(int32_t)p;
    ctx->hi1 = (uint64_t)(int64_t)(int32_t)(p >> 32);
    if (rd) ctx->r[rd].u64[0] = ctx->lo1;
}
