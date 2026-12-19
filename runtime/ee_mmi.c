/* EE MMI (opcode 0x1C) interpreter: multimedia 128-bit integer SIMD, the second multiply
 * pipeline (MULT1/DIV1/MADD1 on HI1/LO1), and the 128-bit HI/LO transfer ops.
 *
 * HI and LO are 128 bits wide on the R5900: their low doubleword is ctx->hi / ctx->lo and the
 * high doubleword is ctx->hi1 / ctx->lo1. Word i of LO (i = 0..3) is therefore
 * lo.u32[0], lo.u32[1], lo1.u32[0], lo1.u32[1]. */
#include <stdio.h>
#include <string.h>
#include "ee_ctx.h"

typedef union { uint64_t d[2]; uint32_t w[4]; int32_t sw[4]; uint16_t h[8]; int16_t sh[8]; } Q128;

static inline Q128 get_lo(const EEContext *c) { Q128 q; q.d[0] = c->lo; q.d[1] = c->lo1; return q; }
static inline Q128 get_hi(const EEContext *c) { Q128 q; q.d[0] = c->hi; q.d[1] = c->hi1; return q; }
static inline void set_lo(EEContext *c, Q128 q) { c->lo = q.d[0]; c->lo1 = q.d[1]; }
static inline void set_hi(EEContext *c, Q128 q) { c->hi = q.d[0]; c->hi1 = q.d[1]; }

static inline int32_t sat32(int64_t v) {
    return v > INT32_MAX ? INT32_MAX : v < INT32_MIN ? INT32_MIN : (int32_t)v;
}
static inline int16_t sat16(int32_t v) {
    return v > 32767 ? 32767 : v < -32768 ? -32768 : (int16_t)v;
}
static inline int8_t sat8(int32_t v) {
    return v > 127 ? 127 : v < -128 ? -128 : (int8_t)v;
}
static inline uint64_t sext32(uint32_t v) { return (uint64_t)(int64_t)(int32_t)v; }

/* Word-pair multiply-accumulate into one 64-bit LO/HI lane (lane 0 = hi/lo, lane 1 = hi1/lo1) */
static inline void lane_store(EEContext *c, int lane, int64_t v) {
    if (lane == 0) { c->lo = sext32((uint32_t)v); c->hi = sext32((uint32_t)((uint64_t)v >> 32)); }
    else           { c->lo1 = sext32((uint32_t)v); c->hi1 = sext32((uint32_t)((uint64_t)v >> 32)); }
}
static inline int64_t lane_load(const EEContext *c, int lane) {
    uint32_t lo = (uint32_t)(lane == 0 ? c->lo : c->lo1);
    uint32_t hi = (uint32_t)(lane == 0 ? c->hi : c->hi1);
    return (int64_t)(((uint64_t)hi << 32) | lo);
}

static void mmi0(EEContext *ctx, uint32_t sa, Q128 s, Q128 t, Q128 *d, int *wr) {
    *wr = 1;
    switch (sa) {
        case 0x00: for (int i = 0; i < 4; i++) d->w[i] = s.w[i] + t.w[i]; break;                 /* PADDW */
        case 0x01: for (int i = 0; i < 4; i++) d->w[i] = s.w[i] - t.w[i]; break;                 /* PSUBW */
        case 0x02: for (int i = 0; i < 4; i++) d->w[i] = s.sw[i] > t.sw[i] ? ~0u : 0u; break;    /* PCGTW */
        case 0x03: for (int i = 0; i < 4; i++) d->sw[i] = s.sw[i] > t.sw[i] ? s.sw[i] : t.sw[i]; break; /* PMAXW */
        case 0x04: for (int i = 0; i < 8; i++) d->h[i] = (uint16_t)(s.h[i] + t.h[i]); break;     /* PADDH */
        case 0x05: for (int i = 0; i < 8; i++) d->h[i] = (uint16_t)(s.h[i] - t.h[i]); break;     /* PSUBH */
        case 0x06: for (int i = 0; i < 8; i++) d->h[i] = s.sh[i] > t.sh[i] ? 0xFFFFu : 0u; break; /* PCGTH */
        case 0x07: for (int i = 0; i < 8; i++) d->sh[i] = s.sh[i] > t.sh[i] ? s.sh[i] : t.sh[i]; break; /* PMAXH */
        case 0x08: { uint8_t *a = (uint8_t *)&s, *b = (uint8_t *)&t, *o = (uint8_t *)d;           /* PADDB */
                     for (int i = 0; i < 16; i++) o[i] = (uint8_t)(a[i] + b[i]); break; }
        case 0x09: { uint8_t *a = (uint8_t *)&s, *b = (uint8_t *)&t, *o = (uint8_t *)d;           /* PSUBB */
                     for (int i = 0; i < 16; i++) o[i] = (uint8_t)(a[i] - b[i]); break; }
        case 0x0A: { int8_t *a = (int8_t *)&s, *b = (int8_t *)&t; uint8_t *o = (uint8_t *)d;      /* PCGTB */
                     for (int i = 0; i < 16; i++) o[i] = a[i] > b[i] ? 0xFFu : 0u; break; }
        case 0x10: for (int i = 0; i < 4; i++) d->sw[i] = sat32((int64_t)s.sw[i] + t.sw[i]); break; /* PADDSW */
        case 0x11: for (int i = 0; i < 4; i++) d->sw[i] = sat32((int64_t)s.sw[i] - t.sw[i]); break; /* PSUBSW */
        case 0x12: d->w[0] = t.w[0]; d->w[1] = s.w[0]; d->w[2] = t.w[1]; d->w[3] = s.w[1]; break;   /* PEXTLW */
        case 0x13: d->w[0] = t.w[0]; d->w[1] = t.w[2]; d->w[2] = s.w[0]; d->w[3] = s.w[2]; break;   /* PPACW */
        case 0x14: for (int i = 0; i < 8; i++) d->sh[i] = sat16((int32_t)s.sh[i] + t.sh[i]); break; /* PADDSH */
        case 0x15: for (int i = 0; i < 8; i++) d->sh[i] = sat16((int32_t)s.sh[i] - t.sh[i]); break; /* PSUBSH */
        case 0x16: for (int i = 0; i < 4; i++) { d->h[2*i] = t.h[i]; d->h[2*i+1] = s.h[i]; } break;  /* PEXTLH */
        case 0x17: for (int i = 0; i < 4; i++) { d->h[i] = t.h[2*i]; d->h[4+i] = s.h[2*i]; } break;  /* PPACH */
        case 0x18: { int8_t *a = (int8_t *)&s, *b = (int8_t *)&t, *o = (int8_t *)d;               /* PADDSB */
                     for (int i = 0; i < 16; i++) o[i] = sat8((int32_t)a[i] + b[i]); break; }
        case 0x19: { int8_t *a = (int8_t *)&s, *b = (int8_t *)&t, *o = (int8_t *)d;               /* PSUBSB */
                     for (int i = 0; i < 16; i++) o[i] = sat8((int32_t)a[i] - b[i]); break; }
        case 0x1A: { uint8_t *a = (uint8_t *)&s, *b = (uint8_t *)&t, *o = (uint8_t *)d;           /* PEXTLB */
                     for (int i = 0; i < 8; i++) { o[2*i] = b[i]; o[2*i+1] = a[i]; } break; }
        case 0x1B: { uint8_t *a = (uint8_t *)&s, *b = (uint8_t *)&t, *o = (uint8_t *)d;           /* PPACB */
                     for (int i = 0; i < 8; i++) { o[i] = b[2*i]; o[8+i] = a[2*i]; } break; }
        case 0x1E: for (int i = 0; i < 4; i++) {                                                    /* PEXT5 */
                       uint32_t h = t.w[i] & 0xFFFFu;
                       d->w[i] = ((h & 0x1Fu) << 3) | (((h >> 5) & 0x1Fu) << 11) |
                                 (((h >> 10) & 0x1Fu) << 19) | (((h >> 15) & 1u) << 31);
                   } break;
        case 0x1F: for (int i = 0; i < 4; i++) {                                                    /* PPAC5 */
                       uint32_t w = t.w[i];
                       d->w[i] = ((w >> 3) & 0x1Fu) | (((w >> 11) & 0x1Fu) << 5) |
                                 (((w >> 19) & 0x1Fu) << 10) | (((w >> 31) & 1u) << 15);
                   } break;
        default: *wr = -1; break;
    }
}

static void mmi1(EEContext *ctx, uint32_t sa, Q128 s, Q128 t, Q128 *d, int *wr) {
    *wr = 1;
    switch (sa) {
        case 0x01: for (int i = 0; i < 4; i++)                                                      /* PABSW */
                       d->sw[i] = t.sw[i] == INT32_MIN ? INT32_MAX : (t.sw[i] < 0 ? -t.sw[i] : t.sw[i]);
                   break;
        case 0x02: for (int i = 0; i < 4; i++) d->w[i] = s.w[i] == t.w[i] ? ~0u : 0u; break;      /* PCEQW */
        case 0x03: for (int i = 0; i < 4; i++) d->sw[i] = s.sw[i] < t.sw[i] ? s.sw[i] : t.sw[i]; break; /* PMINW */
        case 0x04: for (int i = 0; i < 4; i++) d->h[i] = (uint16_t)(s.h[i] - t.h[i]);             /* PADSBH */
                   for (int i = 4; i < 8; i++) d->h[i] = (uint16_t)(s.h[i] + t.h[i]);
                   break;
        case 0x05: for (int i = 0; i < 8; i++)                                                      /* PABSH */
                       d->sh[i] = t.sh[i] == -32768 ? 32767 : (int16_t)(t.sh[i] < 0 ? -t.sh[i] : t.sh[i]);
                   break;
        case 0x06: for (int i = 0; i < 8; i++) d->h[i] = s.h[i] == t.h[i] ? 0xFFFFu : 0u; break;  /* PCEQH */
        case 0x07: for (int i = 0; i < 8; i++) d->sh[i] = s.sh[i] < t.sh[i] ? s.sh[i] : t.sh[i]; break; /* PMINH */
        case 0x0A: { uint8_t *a = (uint8_t *)&s, *b = (uint8_t *)&t, *o = (uint8_t *)d;           /* PCEQB */
                     for (int i = 0; i < 16; i++) o[i] = a[i] == b[i] ? 0xFFu : 0u; break; }
        case 0x10: for (int i = 0; i < 4; i++) {                                                    /* PADDUW */
                       uint64_t v = (uint64_t)s.w[i] + t.w[i]; d->w[i] = v > 0xFFFFFFFFull ? 0xFFFFFFFFu : (uint32_t)v;
                   } break;
        case 0x11: for (int i = 0; i < 4; i++) d->w[i] = s.w[i] > t.w[i] ? s.w[i] - t.w[i] : 0u; break; /* PSUBUW */
        case 0x12: d->w[0] = t.w[2]; d->w[1] = s.w[2]; d->w[2] = t.w[3]; d->w[3] = s.w[3]; break;   /* PEXTUW */
        case 0x14: for (int i = 0; i < 8; i++) {                                                    /* PADDUH */
                       uint32_t v = (uint32_t)s.h[i] + t.h[i]; d->h[i] = v > 0xFFFFu ? 0xFFFFu : (uint16_t)v;
                   } break;
        case 0x15: for (int i = 0; i < 8; i++) d->h[i] = s.h[i] > t.h[i] ? (uint16_t)(s.h[i] - t.h[i]) : 0u; break; /* PSUBUH */
        case 0x16: for (int i = 0; i < 4; i++) { d->h[2*i] = t.h[4+i]; d->h[2*i+1] = s.h[4+i]; } break; /* PEXTUH */
        case 0x18: { uint8_t *a = (uint8_t *)&s, *b = (uint8_t *)&t, *o = (uint8_t *)d;           /* PADDUB */
                     for (int i = 0; i < 16; i++) { uint32_t v = (uint32_t)a[i] + b[i]; o[i] = v > 255u ? 255u : (uint8_t)v; }
                     break; }
        case 0x19: { uint8_t *a = (uint8_t *)&s, *b = (uint8_t *)&t, *o = (uint8_t *)d;           /* PSUBUB */
                     for (int i = 0; i < 16; i++) o[i] = a[i] > b[i] ? (uint8_t)(a[i] - b[i]) : 0u;
                     break; }
        case 0x1A: { uint8_t *a = (uint8_t *)&s, *b = (uint8_t *)&t, *o = (uint8_t *)d;           /* PEXTUB */
                     for (int i = 0; i < 8; i++) { o[2*i] = b[8+i]; o[2*i+1] = a[8+i]; } break; }
        case 0x1B: { /* QFSRV: rd = low 128 bits of (rs:rt) >> SA bytes */
            uint8_t buf[32];
            memcpy(buf, &t, 16);
            memcpy(buf + 16, &s, 16);
            uint32_t sh = ctx->sa & 0xFu;
            memcpy(d, buf + sh, 16);
            break;
        }
        default: *wr = -1; break;
    }
}

static void mmi2(EEContext *ctx, uint32_t sa, Q128 s, Q128 t, Q128 *d, int *wr) {
    *wr = 1;
    switch (sa) {
        case 0x00: case 0x04: { /* PMADDW / PMSUBW */
            for (int l = 0; l < 2; l++) {
                int64_t p = (int64_t)s.sw[2*l] * (int64_t)t.sw[2*l];
                int64_t v = sa == 0x00 ? lane_load(ctx, l) + p : lane_load(ctx, l) - p;
                lane_store(ctx, l, v);
                d->d[l] = (uint64_t)v;
            }
            break;
        }
        case 0x02: /* PSLLVW */
            d->d[0] = sext32(t.w[0] << (s.w[0] & 31u));
            d->d[1] = sext32(t.w[2] << (s.w[2] & 31u));
            break;
        case 0x03: /* PSRLVW */
            d->d[0] = sext32(t.w[0] >> (s.w[0] & 31u));
            d->d[1] = sext32(t.w[2] >> (s.w[2] & 31u));
            break;
        case 0x08: *d = get_hi(ctx); break; /* PMFHI */
        case 0x09: *d = get_lo(ctx); break; /* PMFLO */
        case 0x0A: for (int i = 0; i < 4; i++) { d->h[2*i] = t.h[i]; d->h[2*i+1] = s.h[4+i]; } break; /* PINTH */
        case 0x0C: /* PMULTW */
            for (int l = 0; l < 2; l++) {
                int64_t p = (int64_t)s.sw[2*l] * (int64_t)t.sw[2*l];
                lane_store(ctx, l, p);
                d->d[l] = (uint64_t)p;
            }
            break;
        case 0x0D: /* PDIVW */
            *wr = 0;
            for (int l = 0; l < 2; l++) {
                int32_t a = s.sw[2*l], b = t.sw[2*l];
                int32_t q, r;
                if (b == 0) { q = a < 0 ? 1 : -1; r = a; }
                else if (a == INT32_MIN && b == -1) { q = INT32_MIN; r = 0; }
                else { q = a / b; r = a % b; }
                if (l == 0) { ctx->lo = sext32((uint32_t)q); ctx->hi = sext32((uint32_t)r); }
                else        { ctx->lo1 = sext32((uint32_t)q); ctx->hi1 = sext32((uint32_t)r); }
            }
            break;
        case 0x0E: d->d[0] = t.d[0]; d->d[1] = s.d[0]; break; /* PCPYLD */
        case 0x10: case 0x14: case 0x1C: { /* PMADDH / PMSUBH / PMULTH */
            Q128 lo = get_lo(ctx), hi = get_hi(ctx);
            int32_t p[8];
            for (int i = 0; i < 8; i++) p[i] = (int32_t)s.sh[i] * (int32_t)t.sh[i];
            /* product i goes to LO/HI word: 0,1 -> LO0,LO1; 2,3 -> HI0,HI1; 4,5 -> LO2,LO3; 6,7 -> HI2,HI3 */
            static const int is_hi[8] = { 0, 0, 1, 1, 0, 0, 1, 1 };
            static const int widx[8]  = { 0, 1, 0, 1, 2, 3, 2, 3 };
            for (int i = 0; i < 8; i++) {
                Q128 *dst = is_hi[i] ? &hi : &lo;
                if (sa == 0x1C) dst->sw[widx[i]] = p[i];
                else if (sa == 0x10) dst->sw[widx[i]] = (int32_t)((uint32_t)dst->sw[widx[i]] + (uint32_t)p[i]);
                else dst->sw[widx[i]] = (int32_t)((uint32_t)dst->sw[widx[i]] - (uint32_t)p[i]);
            }
            set_lo(ctx, lo); set_hi(ctx, hi);
            d->w[0] = lo.w[0]; d->w[1] = hi.w[0]; d->w[2] = lo.w[2]; d->w[3] = hi.w[2];
            break;
        }
        case 0x11: case 0x15: { /* PHMADH / PHMSBH */
            Q128 lo = get_lo(ctx), hi = get_hi(ctx);
            int32_t v[4];
            for (int k = 0; k < 4; k++) {
                int32_t a = (int32_t)s.sh[2*k+1] * t.sh[2*k+1];
                int32_t b = (int32_t)s.sh[2*k] * t.sh[2*k];
                v[k] = (int32_t)(sa == 0x11 ? (uint32_t)a + (uint32_t)b : (uint32_t)a - (uint32_t)b);
            }
            lo.sw[0] = v[0]; hi.sw[0] = v[1]; lo.sw[2] = v[2]; hi.sw[2] = v[3];
            set_lo(ctx, lo); set_hi(ctx, hi);
            d->sw[0] = v[0]; d->sw[1] = v[1]; d->sw[2] = v[2]; d->sw[3] = v[3];
            break;
        }
        case 0x12: d->d[0] = s.d[0] & t.d[0]; d->d[1] = s.d[1] & t.d[1]; break; /* PAND */
        case 0x13: d->d[0] = s.d[0] ^ t.d[0]; d->d[1] = s.d[1] ^ t.d[1]; break; /* PXOR */
        case 0x1A: /* PEXEH */
            d->h[0] = t.h[2]; d->h[1] = t.h[1]; d->h[2] = t.h[0]; d->h[3] = t.h[3];
            d->h[4] = t.h[6]; d->h[5] = t.h[5]; d->h[6] = t.h[4]; d->h[7] = t.h[7];
            break;
        case 0x1B: /* PREVH */
            d->h[0] = t.h[3]; d->h[1] = t.h[2]; d->h[2] = t.h[1]; d->h[3] = t.h[0];
            d->h[4] = t.h[7]; d->h[5] = t.h[6]; d->h[6] = t.h[5]; d->h[7] = t.h[4];
            break;
        case 0x1D: { /* PDIVBW */
            *wr = 0;
            Q128 lo, hi;
            int32_t b = t.sh[0];
            for (int i = 0; i < 4; i++) {
                int32_t a = s.sw[i];
                if (b == 0) { lo.sw[i] = a < 0 ? 1 : -1; hi.sw[i] = a; }
                else if (a == INT32_MIN && b == -1) { lo.sw[i] = INT32_MIN; hi.sw[i] = 0; }
                else { lo.sw[i] = a / b; hi.sw[i] = (int16_t)(a % b); }
            }
            set_lo(ctx, lo); set_hi(ctx, hi);
            break;
        }
        case 0x1E: d->w[0] = t.w[2]; d->w[1] = t.w[1]; d->w[2] = t.w[0]; d->w[3] = t.w[3]; break; /* PEXEW */
        case 0x1F: d->w[0] = t.w[1]; d->w[1] = t.w[2]; d->w[2] = t.w[0]; d->w[3] = t.w[3]; break; /* PROT3W */
        default: *wr = -1; break;
    }
}

static void mmi3(EEContext *ctx, uint32_t sa, Q128 s, Q128 t, Q128 *d, int *wr) {
    *wr = 1;
    switch (sa) {
        case 0x00: /* PMADDUW */
            for (int l = 0; l < 2; l++) {
                uint64_t acc = (uint64_t)lane_load(ctx, l);
                uint64_t v = acc + (uint64_t)s.w[2*l] * (uint64_t)t.w[2*l];
                lane_store(ctx, l, (int64_t)v);
                d->d[l] = v;
            }
            break;
        case 0x03: /* PSRAVW */
            d->d[0] = sext32((uint32_t)(t.sw[0] >> (s.w[0] & 31u)));
            d->d[1] = sext32((uint32_t)(t.sw[2] >> (s.w[2] & 31u)));
            break;
        case 0x08: *wr = 0; set_hi(ctx, s); break; /* PMTHI */
        case 0x09: *wr = 0; set_lo(ctx, s); break; /* PMTLO */
        case 0x0A: for (int i = 0; i < 4; i++) { d->h[2*i] = t.h[2*i]; d->h[2*i+1] = s.h[2*i]; } break; /* PINTEH */
        case 0x0C: /* PMULTUW */
            for (int l = 0; l < 2; l++) {
                uint64_t p = (uint64_t)s.w[2*l] * (uint64_t)t.w[2*l];
                lane_store(ctx, l, (int64_t)p);
                d->d[l] = p;
            }
            break;
        case 0x0D: /* PDIVUW */
            *wr = 0;
            for (int l = 0; l < 2; l++) {
                uint32_t a = s.w[2*l], b = t.w[2*l];
                uint32_t q = b ? a / b : 0xFFFFFFFFu, r = b ? a % b : a;
                if (l == 0) { ctx->lo = sext32(q); ctx->hi = sext32(r); }
                else        { ctx->lo1 = sext32(q); ctx->hi1 = sext32(r); }
            }
            break;
        case 0x0E: d->d[0] = s.d[1]; d->d[1] = t.d[1]; break; /* PCPYUD */
        case 0x12: d->d[0] = s.d[0] | t.d[0]; d->d[1] = s.d[1] | t.d[1]; break; /* POR */
        case 0x13: d->d[0] = ~(s.d[0] | t.d[0]); d->d[1] = ~(s.d[1] | t.d[1]); break; /* PNOR */
        case 0x1A: /* PEXCH */
            d->h[0] = t.h[0]; d->h[1] = t.h[2]; d->h[2] = t.h[1]; d->h[3] = t.h[3];
            d->h[4] = t.h[4]; d->h[5] = t.h[6]; d->h[6] = t.h[5]; d->h[7] = t.h[7];
            break;
        case 0x1B: for (int i = 0; i < 4; i++) { d->h[i] = t.h[0]; d->h[4+i] = t.h[4]; } break; /* PCPYH */
        case 0x1E: d->w[0] = t.w[0]; d->w[1] = t.w[2]; d->w[2] = t.w[1]; d->w[3] = t.w[3]; break; /* PEXCW */
        default: *wr = -1; break;
    }
}

void ee_exec_mmi(EEContext *ctx, uint32_t pc, uint32_t word) {
    uint32_t rs = (word >> 21) & 0x1F;
    uint32_t rt = (word >> 16) & 0x1F;
    uint32_t rd = (word >> 11) & 0x1F;
    uint32_t sa = (word >> 6) & 0x1F;
    uint32_t fn = word & 0x3F;
    EEU128 *r = ctx->r;
    Q128 s, t, d;
    memcpy(&s, &r[rs], 16);
    memcpy(&t, &r[rt], 16);
    memset(&d, 0, sizeof(d));
    int wr = 0; /* 1: write d to rd (full 128 bits); 0: no GPR result; -1: unknown op */

    switch (fn) {
        case 0x00: case 0x01: case 0x20: case 0x21: { /* MADD / MADDU / MADD1 / MADDU1 */
            int lane = (fn >= 0x20) ? 1 : 0;
            int64_t p = (fn & 1) ? (int64_t)((uint64_t)s.w[0] * (uint64_t)t.w[0])
                                 : (int64_t)s.sw[0] * (int64_t)t.sw[0];
            int64_t v = lane_load(ctx, lane) + p;
            lane_store(ctx, lane, v);
            if (rd) r[rd].u64[0] = lane ? ctx->lo1 : ctx->lo;
            return;
        }
        case 0x04: /* PLZCW: leading bits equal to the sign bit, minus one, per low word */
            for (int w = 0; w < 2; w++) {
                uint32_t v = s.w[w];
                if (v & 0x80000000u) v = ~v;
                uint32_t cnt = 0;
                for (int b = 30; b >= 0 && !(v & (1u << b)); b--) cnt++;
                d.w[w] = cnt;
            }
            if (rd) r[rd].u64[0] = d.d[0];
            return;
        case 0x08: mmi0(ctx, sa, s, t, &d, &wr); break;
        case 0x09: mmi2(ctx, sa, s, t, &d, &wr); break;
        case 0x10: if (rd) r[rd].u64[0] = ctx->hi1; return; /* MFHI1 */
        case 0x11: ctx->hi1 = s.d[0]; return;              /* MTHI1 */
        case 0x12: if (rd) r[rd].u64[0] = ctx->lo1; return; /* MFLO1 */
        case 0x13: ctx->lo1 = s.d[0]; return;              /* MTLO1 */
        case 0x18: { /* MULT1 */
            int64_t p = (int64_t)s.sw[0] * (int64_t)t.sw[0];
            lane_store(ctx, 1, p);
            if (rd) r[rd].u64[0] = ctx->lo1;
            return;
        }
        case 0x19: { /* MULTU1 */
            uint64_t p = (uint64_t)s.w[0] * (uint64_t)t.w[0];
            lane_store(ctx, 1, (int64_t)p);
            if (rd) r[rd].u64[0] = ctx->lo1;
            return;
        }
        case 0x1A: { /* DIV1 */
            int32_t a = s.sw[0], b = t.sw[0];
            if (b == 0) { ctx->lo1 = (uint64_t)(int64_t)(a < 0 ? 1 : -1); ctx->hi1 = sext32((uint32_t)a); }
            else if (a == INT32_MIN && b == -1) { ctx->lo1 = sext32(0x80000000u); ctx->hi1 = 0; }
            else { ctx->lo1 = sext32((uint32_t)(a / b)); ctx->hi1 = sext32((uint32_t)(a % b)); }
            return;
        }
        case 0x1B: { /* DIVU1 */
            uint32_t a = s.w[0], b = t.w[0];
            if (b == 0) { ctx->lo1 = ~0ull; ctx->hi1 = sext32(a); }
            else { ctx->lo1 = sext32(a / b); ctx->hi1 = sext32(a % b); }
            return;
        }
        case 0x28: mmi1(ctx, sa, s, t, &d, &wr); break;
        case 0x29: mmi3(ctx, sa, s, t, &d, &wr); break;
        case 0x30: { /* PMFHL */
            Q128 lo = get_lo(ctx), hi = get_hi(ctx);
            wr = 1;
            switch (sa) {
                case 0: d.w[0] = lo.w[0]; d.w[1] = hi.w[0]; d.w[2] = lo.w[2]; d.w[3] = hi.w[2]; break; /* .LW */
                case 1: d.w[0] = lo.w[1]; d.w[1] = hi.w[1]; d.w[2] = lo.w[3]; d.w[3] = hi.w[3]; break; /* .UW */
                case 2: /* .SLW */
                    for (int l = 0; l < 2; l++) {
                        int64_t v = (int64_t)(((uint64_t)hi.w[2*l] << 32) | lo.w[2*l]);
                        d.d[l] = (uint64_t)(int64_t)sat32(v);
                    }
                    break;
                case 3: /* .LH */
                    d.h[0] = lo.h[0]; d.h[1] = lo.h[2]; d.h[2] = hi.h[0]; d.h[3] = hi.h[2];
                    d.h[4] = lo.h[4]; d.h[5] = lo.h[6]; d.h[6] = hi.h[4]; d.h[7] = hi.h[6];
                    break;
                case 4: /* .SH */
                    d.sh[0] = sat16(lo.sw[0]); d.sh[1] = sat16(lo.sw[1]); d.sh[2] = sat16(hi.sw[0]); d.sh[3] = sat16(hi.sw[1]);
                    d.sh[4] = sat16(lo.sw[2]); d.sh[5] = sat16(lo.sw[3]); d.sh[6] = sat16(hi.sw[2]); d.sh[7] = sat16(hi.sw[3]);
                    break;
                default: wr = -1; break;
            }
            break;
        }
        case 0x31: { /* PMTHL.LW */
            Q128 lo = get_lo(ctx), hi = get_hi(ctx);
            if (sa == 0) {
                lo.w[0] = s.w[0]; hi.w[0] = s.w[1]; lo.w[2] = s.w[2]; hi.w[2] = s.w[3];
                set_lo(ctx, lo); set_hi(ctx, hi);
                return;
            }
            wr = -1;
            break;
        }
        case 0x34: wr = 1; for (int i = 0; i < 8; i++) d.h[i] = (uint16_t)(t.h[i] << (sa & 15u)); break;  /* PSLLH */
        case 0x36: wr = 1; for (int i = 0; i < 8; i++) d.h[i] = (uint16_t)(t.h[i] >> (sa & 15u)); break;  /* PSRLH */
        case 0x37: wr = 1; for (int i = 0; i < 8; i++) d.sh[i] = (int16_t)(t.sh[i] >> (sa & 15u)); break; /* PSRAH */
        case 0x3C: wr = 1; for (int i = 0; i < 4; i++) d.w[i] = t.w[i] << sa; break;                    /* PSLLW */
        case 0x3E: wr = 1; for (int i = 0; i < 4; i++) d.w[i] = t.w[i] >> sa; break;                    /* PSRLW */
        case 0x3F: wr = 1; for (int i = 0; i < 4; i++) d.sw[i] = t.sw[i] >> sa; break;                  /* PSRAW */
        default: wr = -1; break;
    }

    if (wr == 1) {
        if (rd) memcpy(&r[rd], &d, 16);
    } else if (wr < 0) {
        static int mmi_warn = 0;
        if (mmi_warn++ < 32)
            fprintf(stderr, "[MMI] unimplemented op @ 0x%08X: 0x%08X (fn=0x%02X sa=0x%02X)\n", pc, word, fn, sa);
    }
}
