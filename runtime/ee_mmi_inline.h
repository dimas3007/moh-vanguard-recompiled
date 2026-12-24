/* Inline versions of the MMI operations the game uses most. The recompiler emits ee_mmi() with a
 * constant instruction word, so the switch disappears; everything else calls ee_exec_mmi
 * (runtime/ee_mmi.c), which is also the reference for tools/test/mmi_inline_test.c. */
#ifndef EE_MMI_INLINE_H
#define EE_MMI_INLINE_H
#include <emmintrin.h>
#include "ee_ctx.h"

static inline __attribute__((always_inline)) void ee_mmi(EEContext *ctx, uint32_t pc, uint32_t word) {
    const uint32_t rs = (word >> 21) & 0x1Fu, rt = (word >> 16) & 0x1Fu, rd = (word >> 11) & 0x1Fu;
    const uint32_t sa = (word >> 6) & 0x1Fu, fn = word & 0x3Fu;
#define MMI_S _mm_loadu_si128((const __m128i *)&ctx->r[rs])
#define MMI_T _mm_loadu_si128((const __m128i *)&ctx->r[rt])
#define MMI_D(v) do { __m128i d_ = (v); if (rd) _mm_storeu_si128((__m128i *)&ctx->r[rd], d_); return; } while (0)
    switch (fn) {
        case 0x08:
            switch (sa) {
                case 0x00: MMI_D(_mm_add_epi32(MMI_S, MMI_T));        /* PADDW */
                case 0x01: MMI_D(_mm_sub_epi32(MMI_S, MMI_T));        /* PSUBW */
                case 0x02: MMI_D(_mm_cmpgt_epi32(MMI_S, MMI_T));      /* PCGTW */
                case 0x04: MMI_D(_mm_add_epi16(MMI_S, MMI_T));        /* PADDH */
                case 0x05: MMI_D(_mm_sub_epi16(MMI_S, MMI_T));        /* PSUBH */
                case 0x06: MMI_D(_mm_cmpgt_epi16(MMI_S, MMI_T));      /* PCGTH */
                case 0x07: MMI_D(_mm_max_epi16(MMI_S, MMI_T));        /* PMAXH */
                case 0x08: MMI_D(_mm_add_epi8(MMI_S, MMI_T));         /* PADDB */
                case 0x09: MMI_D(_mm_sub_epi8(MMI_S, MMI_T));         /* PSUBB */
                case 0x12: MMI_D(_mm_unpacklo_epi32(MMI_T, MMI_S));   /* PEXTLW */
                case 0x13: MMI_D(_mm_castps_si128(_mm_shuffle_ps(_mm_castsi128_ps(MMI_T), _mm_castsi128_ps(MMI_S), 0x88))); /* PPACW */
                case 0x16: MMI_D(_mm_unpacklo_epi16(MMI_T, MMI_S));   /* PEXTLH */
                case 0x1A: MMI_D(_mm_unpacklo_epi8(MMI_T, MMI_S));    /* PEXTLB */
                default: break;
            }
            break;
        case 0x28:
            switch (sa) {
                case 0x02: MMI_D(_mm_cmpeq_epi32(MMI_S, MMI_T));      /* PCEQW */
                case 0x07: MMI_D(_mm_min_epi16(MMI_S, MMI_T));        /* PMINH */
                case 0x10: {                                          /* PADDUW */
                    __m128i s = MMI_S, v = _mm_add_epi32(s, MMI_T), sg = _mm_set1_epi32((int)0x80000000u);
                    MMI_D(_mm_or_si128(v, _mm_cmpgt_epi32(_mm_xor_si128(s, sg), _mm_xor_si128(v, sg))));
                }
                case 0x12: MMI_D(_mm_unpackhi_epi32(MMI_T, MMI_S));   /* PEXTUW */
                case 0x16: MMI_D(_mm_unpackhi_epi16(MMI_T, MMI_S));   /* PEXTUH */
                case 0x1A: MMI_D(_mm_unpackhi_epi8(MMI_T, MMI_S));    /* PEXTUB */
                case 0x1B: {                                          /* QFSRV */
                    uint8_t b[32];
                    _mm_storeu_si128((__m128i *)b, MMI_T);
                    _mm_storeu_si128((__m128i *)(b + 16), MMI_S);
                    MMI_D(_mm_loadu_si128((const __m128i *)(b + (ctx->sa & 0xFu))));
                }
                default: break;
            }
            break;
        case 0x09:
            switch (sa) {
                case 0x0E: MMI_D(_mm_unpacklo_epi64(MMI_T, MMI_S));   /* PCPYLD */
                case 0x11: {                                          /* PHMADH */
                    __m128i v = _mm_madd_epi16(MMI_S, MMI_T);
                    uint32_t w[4];
                    _mm_storeu_si128((__m128i *)w, v);
                    ctx->lo  = (ctx->lo  & 0xFFFFFFFF00000000ull) | w[0];
                    ctx->hi  = (ctx->hi  & 0xFFFFFFFF00000000ull) | w[1];
                    ctx->lo1 = (ctx->lo1 & 0xFFFFFFFF00000000ull) | w[2];
                    ctx->hi1 = (ctx->hi1 & 0xFFFFFFFF00000000ull) | w[3];
                    MMI_D(v);
                }
                case 0x12: MMI_D(_mm_and_si128(MMI_S, MMI_T));        /* PAND */
                case 0x13: MMI_D(_mm_xor_si128(MMI_S, MMI_T));        /* PXOR */
                case 0x1E: MMI_D(_mm_shuffle_epi32(MMI_T, 0xC6));     /* PEXEW */
                case 0x1F: MMI_D(_mm_shuffle_epi32(MMI_T, 0xC9));     /* PROT3W */
                default: break;
            }
            break;
        case 0x29:
            switch (sa) {
                case 0x0E: MMI_D(_mm_unpackhi_epi64(MMI_S, MMI_T));   /* PCPYUD */
                case 0x12: MMI_D(_mm_or_si128(MMI_S, MMI_T));         /* POR */
                case 0x13: MMI_D(_mm_xor_si128(_mm_or_si128(MMI_S, MMI_T), _mm_set1_epi32(-1))); /* PNOR */
                case 0x1E: MMI_D(_mm_shuffle_epi32(MMI_T, 0xD8));     /* PEXCW */
                default: break;
            }
            break;
        case 0x34: MMI_D(_mm_slli_epi16(MMI_T, (int)(sa & 15u)));     /* PSLLH */
        case 0x36: MMI_D(_mm_srli_epi16(MMI_T, (int)(sa & 15u)));     /* PSRLH */
        case 0x37: MMI_D(_mm_srai_epi16(MMI_T, (int)(sa & 15u)));     /* PSRAH */
        case 0x3C: MMI_D(_mm_slli_epi32(MMI_T, (int)sa));             /* PSLLW */
        case 0x3E: MMI_D(_mm_srli_epi32(MMI_T, (int)sa));             /* PSRLW */
        case 0x3F: MMI_D(_mm_srai_epi32(MMI_T, (int)sa));             /* PSRAW */
        default: break;
    }
    ee_exec_mmi(ctx, pc, word);
#undef MMI_S
#undef MMI_T
#undef MMI_D
}
#endif
