/* VU FMAC / conversion semantics shared by COP2 macro mode (ee_cop2.h) and the micro-mode
 * interpreter (gs/vu1.c, built for VU1 and, through gs/vu0.c, for VU0).
 *
 * Follows PCSX2 (VUops.cpp):
 *  - arithmetic operands: exponent 255 (Inf/NaN patterns, ordinary huge numbers on the PS2) reads
 *    as +/-Fmax; exponent 0 reads as signed zero (host DAZ).
 *  - the product of a MADD/MSUB is rounded on its own; only the final result is clamped to
 *    +/-Fmax. Rounding mode and flush-to-zero come from the host MXCSR.
 *  - MAX/MINI/ABS/MOVE/MR32 work on raw bit patterns. MAX/MINI order them as sign-magnitude ints.
 *  - MAC flags: Z bits 0-3, S 4-7, U 8-11, O 12-15; x is the high bit of each nibble. Lanes
 *    outside dest read 0. U is never set because the host flushes underflow to zero (as PCSX2).
 * Lane 0 = x. dest masks use the opcode layout: bit 3 = x ... bit 0 = w. */
#pragma once
#include <stdint.h>
#include <emmintrin.h>

#define VUF_INLINE static inline __attribute__((always_inline))

VUF_INLINE __m128 vuf_bits(uint32_t u) { return _mm_castsi128_ps(_mm_set1_epi32((int)u)); }

/* exponent 255 -> +/-Fmax (minps returns its second operand when the first is a NaN) */
VUF_INLINE __m128 vuf_clamp(__m128 v) {
    __m128 mag = _mm_min_ps(_mm_and_ps(v, vuf_bits(0x7FFFFFFFu)), vuf_bits(0x7F7FFFFFu));
    return _mm_or_ps(mag, _mm_and_ps(v, vuf_bits(0x80000000u)));
}

VUF_INLINE __m128 vuf_splat(__m128 v, uint32_t lane) {
    switch (lane & 3u) {
        case 0:  return _mm_shuffle_ps(v, v, 0x00);
        case 1:  return _mm_shuffle_ps(v, v, 0x55);
        case 2:  return _mm_shuffle_ps(v, v, 0xAA);
        default: return _mm_shuffle_ps(v, v, 0xFF);
    }
}

VUF_INLINE __m128 vuf_select(__m128i mask, __m128 a, __m128 b) { /* mask ? a : b */
    __m128 m = _mm_castsi128_ps(mask);
    return _mm_or_ps(_mm_and_ps(m, a), _mm_andnot_ps(m, b));
}

/* Lanes selected by dest come from n, the others from old */
VUF_INLINE __m128 vuf_merge(__m128 old, __m128 n, uint32_t dest) {
    if (dest == 0xFu) return n;
    __m128i m = _mm_set_epi32(-(int)(dest & 1u), -(int)((dest >> 1) & 1u), -(int)((dest >> 2) & 1u), -(int)((dest >> 3) & 1u));
    return vuf_select(m, n, old);
}

/* a > b as s32, inverted when both are negative = sign-magnitude ordering */
VUF_INLINE __m128i vuf_gt(__m128 a, __m128 b) {
    __m128i ia = _mm_castps_si128(a), ib = _mm_castps_si128(b);
    return _mm_xor_si128(_mm_cmpgt_epi32(ia, ib), _mm_srai_epi32(_mm_and_si128(ia, ib), 31));
}
VUF_INLINE __m128 vuf_max(__m128 a, __m128 b) { return vuf_select(vuf_gt(a, b), a, b); }
VUF_INLINE __m128 vuf_mini(__m128 a, __m128 b) { return vuf_select(vuf_gt(a, b), b, a); }

/* Operation kinds. The low opcode bits of upper/special1 (fd forms) and special2 (ACC forms)
 * share one numbering. */
enum { VUF_ADD, VUF_SUB, VUF_MADD, VUF_MSUB, VUF_MAX, VUF_MINI, VUF_MUL, VUF_OPM, VUF_NONE };
enum { VUF_SRC_BC, VUF_SRC_Q, VUF_SRC_I, VUF_SRC_FT };

VUF_INLINE int vuf_kind(uint32_t n) { /* n: 0x00..0x2F */
    if (n < 0x1Cu) return (int)(n >> 2); /* broadcast: ADD SUB MADD MSUB MAX MINI MUL */
    switch (n) {
        case 0x20: case 0x22: case 0x28: return VUF_ADD;
        case 0x24: case 0x26: case 0x2C: return VUF_SUB;
        case 0x21: case 0x23: case 0x29: return VUF_MADD;
        case 0x25: case 0x27: case 0x2D: return VUF_MSUB;
        case 0x1D: case 0x2B: return VUF_MAX;
        case 0x1F: case 0x2F: return VUF_MINI;
        case 0x1C: case 0x1E: case 0x2A: return VUF_MUL;
        case 0x2E: return VUF_OPM;
        default: return VUF_NONE;
    }
}
VUF_INLINE int vuf_src(uint32_t n) {
    if (n < 0x1Cu) return VUF_SRC_BC;
    if (n >= 0x28u) return VUF_SRC_FT;
    if (n == 0x1Cu || n == 0x20u || n == 0x21u || n == 0x24u || n == 0x25u) return VUF_SRC_Q;
    return VUF_SRC_I;
}

/* Result before clamping. acc is used by MADD/MSUB and OPMSUB; outer = 1: OPMULA (no acc). */
VUF_INLINE __m128 vuf_arith(int kind, __m128 fs, __m128 b, __m128 acc, int outer) {
    if (kind == VUF_MAX) return vuf_max(fs, b);
    if (kind == VUF_MINI) return vuf_mini(fs, b);
    __m128 a = vuf_clamp(fs);
    b = vuf_clamp(b);
    switch (kind) {
        case VUF_ADD:  return _mm_add_ps(a, b);
        case VUF_SUB:  return _mm_sub_ps(a, b);
        case VUF_MUL:  return _mm_mul_ps(a, b);
        case VUF_MADD: return _mm_add_ps(vuf_clamp(acc), _mm_mul_ps(a, b));
        case VUF_MSUB: return _mm_sub_ps(vuf_clamp(acc), _mm_mul_ps(a, b));
        default: break;
    }
    /* outer product: x = fs.y*ft.z, y = fs.z*ft.x, z = fs.x*ft.y */
    __m128 p = _mm_mul_ps(_mm_shuffle_ps(a, a, _MM_SHUFFLE(3, 0, 2, 1)), _mm_shuffle_ps(b, b, _MM_SHUFFLE(3, 1, 0, 2)));
    return outer ? p : _mm_sub_ps(vuf_clamp(acc), p);
}

VUF_INLINE uint32_t vuf_mac(__m128 r, uint32_t dest) {
    __m128 v = _mm_shuffle_ps(r, r, 0x1B); /* x to bit 3 */
    uint32_t s = (uint32_t)_mm_movemask_ps(v);
    uint32_t z = (uint32_t)_mm_movemask_ps(_mm_cmpeq_ps(v, _mm_setzero_ps()));
    __m128i mag = _mm_and_si128(_mm_castps_si128(v), _mm_set1_epi32(0x7FFFFFFF));
    uint32_t o = (uint32_t)_mm_movemask_ps(_mm_castsi128_ps(_mm_cmpgt_epi32(mag, _mm_set1_epi32(0x7F7FFFFF))));
    return (z | (s << 4) | (o << 12)) & (dest * 0x1111u);
}

/* Status Z/S/U/O (bits 0-3) from a MAC value */
VUF_INLINE uint32_t vuf_mac_status(uint32_t mac) {
    return ((mac & 0x000Fu) ? 1u : 0u) | ((mac & 0x00F0u) ? 2u : 0u) | ((mac & 0x0F00u) ? 4u : 0u) | ((mac & 0xF000u) ? 8u : 0u);
}

VUF_INLINE __m128 vuf_itof(__m128 v, uint32_t mode) {
    __m128 f = _mm_cvtepi32_ps(_mm_castps_si128(v));
    switch (mode & 3u) {
        case 0:  return f;
        case 1:  return _mm_mul_ps(f, _mm_set1_ps(1.0f / 16.0f));
        case 2:  return _mm_mul_ps(f, _mm_set1_ps(1.0f / 4096.0f));
        default: return _mm_mul_ps(f, _mm_set1_ps(1.0f / 32768.0f));
    }
}

/* Truncating, saturating */
VUF_INLINE __m128 vuf_ftoi(__m128 v, uint32_t mode) {
    __m128 f = vuf_clamp(v);
    switch (mode & 3u) {
        case 0:  break;
        case 1:  f = _mm_mul_ps(f, _mm_set1_ps(16.0f)); break;
        case 2:  f = _mm_mul_ps(f, _mm_set1_ps(4096.0f)); break;
        default: f = _mm_mul_ps(f, _mm_set1_ps(32768.0f)); break;
    }
    __m128i i = _mm_cvttps_epi32(f); /* 0x80000000 when out of range */
    return _mm_castsi128_ps(_mm_xor_si128(i, _mm_castps_si128(_mm_cmpge_ps(f, _mm_set1_ps(2147483648.0f)))));
}

/* CLIP judgement bits (+x -x +y -y +z -z). Integer compare; a denormal |w| only loses to normals */
VUF_INLINE uint32_t vuf_clip(const uint32_t fs[4], uint32_t ftw) {
    int32_t w = (ftw & 0x7F800000u) ? (int32_t)(ftw & 0x7FFFFFFFu) : 0x007FFFFF;
    uint32_t c = 0;
    for (int k = 0; k < 3; k++) {
        if ((int32_t)fs[k] > w) c |= 1u << (k * 2);
        if ((int32_t)(fs[k] ^ 0x80000000u) > w) c |= 2u << (k * 2);
    }
    return c;
}

/* FDIV. *st: status I (0x10) / D (0x20). x/0 and overflow give +/-Fmax. */
VUF_INLINE float vuf_u2f(uint32_t u) { float f; __builtin_memcpy(&f, &u, 4); return f; }
VUF_INLINE uint32_t vuf_f2u(float f) { uint32_t u; __builtin_memcpy(&u, &f, 4); return u; }
VUF_INLINE uint32_t vuf_in1(uint32_t u) {
    uint32_t e = u & 0x7F800000u;
    return e == 0 ? (u & 0x80000000u) : e == 0x7F800000u ? ((u & 0x80000000u) | 0x7F7FFFFFu) : u;
}
VUF_INLINE float vuf_sqrt1(float f) { return _mm_cvtss_f32(_mm_sqrt_ss(_mm_set_ss(f))); }
VUF_INLINE float vuf_div1(float a, float b) { return _mm_cvtss_f32(_mm_div_ss(_mm_set_ss(a), _mm_set_ss(b))); }
static inline uint32_t vuf_div(uint32_t fs, uint32_t ft, uint32_t *st) {
    fs = vuf_in1(fs); ft = vuf_in1(ft);
    if ((ft & 0x7FFFFFFFu) == 0) {
        *st = (fs & 0x7FFFFFFFu) ? 0x20u : 0x10u;
        return ((fs ^ ft) & 0x80000000u) | 0x7F7FFFFFu;
    }
    *st = 0;
    return vuf_in1(vuf_f2u(vuf_div1(vuf_u2f(fs), vuf_u2f(ft))));
}
static inline uint32_t vuf_sqrt(uint32_t ft, uint32_t *st) {
    *st = (ft & 0x80000000u) ? 0x10u : 0u; /* -0 included (PCSX2 recompiler) */
    return vuf_f2u(vuf_sqrt1(vuf_u2f(vuf_in1(ft) & 0x7FFFFFFFu)));
}
static inline uint32_t vuf_rsqrt(uint32_t fs, uint32_t ft, uint32_t *st) {
    fs = vuf_in1(fs);
    *st = (ft & 0x80000000u) ? 0x10u : 0u;
    ft = vuf_in1(ft) & 0x7FFFFFFFu;
    if (ft == 0) {
        *st |= (fs & 0x7FFFFFFFu) ? 0x20u : 0x10u;
        return (fs & 0x80000000u) | 0x7F7FFFFFu;
    }
    return vuf_in1(vuf_f2u(vuf_div1(vuf_u2f(fs), vuf_sqrt1(vuf_u2f(ft)))));
}
