#pragma once
/* COP2 (VU0 macro mode) instruction semantics. VF/VI/ACC/Q live in EEContext; the remaining
 * control registers are in g_vu0_ctl. VU0 micro mode, its program/data memory and VIF0 are in
 * gs/vu0.c and gs/vif0.c. */
#include <stdint.h>
#include <string.h>
#include "ee_ctx.h"
#include "vu_fmac.h"

void ee_cop2_warn_unimpl(uint32_t pc, uint32_t word);
void ee_vu0_callms(EEContext *ctx, uint32_t pc, uint32_t start); /* start in instructions */
void ee_vu1_callms(EEContext *ctx, uint32_t start);              /* ctc2 CMSAR1 */
uint32_t *ee_vu0_mem(uint32_t qw_addr);                          /* VU0 data memory (one qword) */

/* VU0 control registers 16..31 that EEContext does not hold: 16 status (D/I and sticky bits only),
 * 18 clip, 20 R, 21 I, 26 TPC, 27 CMSAR0, 28 FBRST. MAC is ctx->vu0_mac, Q is ctx->vq. */
extern uint32_t g_vu0_ctl[32];

VUF_INLINE __m128 vu0_ld(const EEContext *ctx, uint32_t n) {
    if (n == 0) return _mm_castsi128_ps(_mm_set_epi32(0x3F800000, 0, 0, 0)); /* vf0 = (0,0,0,1) */
    return _mm_loadu_ps(ctx->vf[n].f32);
}
VUF_INLINE void vu0_st(EEContext *ctx, uint32_t n, __m128 v, uint32_t dest) {
    if (n == 0 || dest == 0) return;
    _mm_storeu_ps(ctx->vf[n].f32, vuf_merge(_mm_loadu_ps(ctx->vf[n].f32), v, dest));
}
VUF_INLINE uint32_t vu0_ld1(const EEContext *ctx, uint32_t n, uint32_t lane) {
    if (n == 0) return lane == 3u ? 0x3F800000u : 0u;
    return ctx->vf[n].u32[lane];
}

/* Status is folded lazily: vu0_mac gives the current Z/S/U/O, vu0_mac_sticky the pending sticky bits */
static inline uint32_t vu0_status(const EEContext *ctx) {
    return (g_vu0_ctl[16] & 0xFF0u) | vuf_mac_status(ctx->vu0_mac) | (vuf_mac_status(ctx->vu0_mac_sticky) << 6);
}
VUF_INLINE void vu0_div_status(uint32_t st) {
    g_vu0_ctl[16] = (g_vu0_ctl[16] & ~0x30u) | st | (st << 6);
}

static inline uint32_t vu0_cfc2(const EEContext *ctx, uint32_t rd) {
    if (rd == 0) return 0;
    if (rd < 16) return ctx->vi[rd] & 0xFFFFu;
    switch (rd) {
        case 16: return vu0_status(ctx);
        case 17: return ctx->vu0_mac;
        case 18: return g_vu0_ctl[18] & 0xFFFFFFu;
        case 20: return g_vu0_ctl[20] & 0x007FFFFFu;
        case 22: return vuf_f2u(ctx->vq);
        case 29: return 0; /* VPU_STAT: VU0 and VU1 run synchronously, always idle */
        default: return g_vu0_ctl[rd];
    }
}
static inline void vu0_ctc2(EEContext *ctx, uint32_t rd, uint32_t v) {
    if (rd == 0) return;
    if (rd < 16) { ctx->vi[rd] = v & 0xFFFFu; return; }
    switch (rd) {
        case 16: /* only the sticky bits are writable */
            g_vu0_ctl[16] = (v & 0xFC0u) | (g_vu0_ctl[16] & 0x30u);
            ctx->vu0_mac_sticky = 0;
            return;
        case 17: case 26: case 29: return; /* MAC, TPC, VPU_STAT are read-only */
        case 20: g_vu0_ctl[20] = 0x3F800000u | (v & 0x007FFFFFu); return;
        case 22: ctx->vq = vuf_u2f(v); return;
        case 28: g_vu0_ctl[28] = v & 0x0C0Cu; return; /* resets act at once; both VUs are idle */
        case 31: ee_vu1_callms(ctx, v & 0xFFFFu); return;
        default: g_vu0_ctl[rd] = v; return;
    }
}

/* Always inlined at each recompiled call site: pc and word are constants there, so the
 * decode folds away and only the operation itself remains. */
static inline __attribute__((always_inline)) void ee_exec_cop2(EEContext *ctx, uint32_t pc, uint32_t word) {
    uint32_t rs = (word >> 21) & 0x1F;
    uint32_t ft = (word >> 16) & 0x1F;
    uint32_t fs = (word >> 11) & 0x1F;
    if (rs == 0x01) { /* qmfc2 */
        if (ft != 0) _mm_storeu_ps(ctx->r[ft].f32, vu0_ld(ctx, fs));
        return;
    }
    if (rs == 0x05) { /* qmtc2 */
        if (fs != 0) ctx->vf[fs] = ctx->r[ft];
        return;
    }
    if (rs == 0x02) { /* cfc2 */
        if (ft != 0) ctx->r[ft].s64[0] = (int64_t)(int32_t)vu0_cfc2(ctx, fs);
        return;
    }
    if (rs == 0x06) { /* ctc2 */
        vu0_ctc2(ctx, fs, ctx->r[ft].u32[0]);
        return;
    }
    if (rs < 0x10) { ee_cop2_warn_unimpl(pc, word); return; }

    uint32_t dest = rs & 0xF; /* bit3=x, bit2=y, bit1=z, bit0=w */
    uint32_t fsf = dest & 3u, ftf = dest >> 2;
    uint32_t fn = word & 0x3F;
    uint32_t fd = (word >> 6) & 0x1F;
    int special2 = fn >= 0x3Cu;
    uint32_t op = special2 ? (fd << 2) | (fn & 3u) : fn;

    /* FMAC arithmetic, MAX/MINI (fd forms) and the ACC forms */
    if (op < 0x30u && !(special2 && ((op >= 0x10u && op < 0x18u) || op == 0x1Du || op == 0x1Fu || op == 0x2Bu || op == 0x2Fu))) {
        int kind = vuf_kind(op), src = vuf_src(op);
        __m128 b = src == VUF_SRC_BC ? vuf_splat(vu0_ld(ctx, ft), op & 3u)
                 : src == VUF_SRC_Q  ? _mm_set1_ps(ctx->vq)
                 : src == VUF_SRC_I  ? vuf_bits(g_vu0_ctl[21])
                 : vu0_ld(ctx, ft);
        if (kind == VUF_OPM) dest &= 0xEu; /* xyz only */
        __m128 acc = _mm_loadu_ps(ctx->vacc.f32);
        __m128 r = vuf_arith(kind, vu0_ld(ctx, fs), b, acc, special2);
        if (kind != VUF_MAX && kind != VUF_MINI) {
            uint32_t mac = vuf_mac(r, dest);
            ctx->vu0_mac = mac;
            ctx->vu0_mac_sticky |= mac;
            r = vuf_clamp(r);
        }
        if (special2) _mm_storeu_ps(ctx->vacc.f32, vuf_merge(acc, r, dest));
        else vu0_st(ctx, fd, r, dest);
        return;
    }

    if (!special2) {
        uint32_t a = ctx->vi[fs & 15] & 0xFFFFu, b = ctx->vi[ft & 15] & 0xFFFFu, id = fd & 15u, v;
        switch (fn) {
            case 0x30: v = a + b; break;                                       /* viadd */
            case 0x31: v = a - b; break;                                       /* visub */
            case 0x32: v = a + (((fd & 0x1Fu) ^ 0x10u) - 0x10u); id = ft & 15u; break; /* viaddi */
            case 0x34: v = a & b; break;                                       /* viand */
            case 0x35: v = a | b; break;                                       /* vior */
            case 0x38: ee_vu0_callms(ctx, pc, (word >> 6) & 0x7FFFu); return;  /* vcallms */
            case 0x39: ee_vu0_callms(ctx, pc, g_vu0_ctl[27] & 0xFFFFu); return; /* vcallmsr */
            default: ee_cop2_warn_unimpl(pc, word); return;
        }
        if (id != 0) ctx->vi[id] = v & 0xFFFFu;
        return;
    }

    switch (op) {
        case 0x10: case 0x11: case 0x12: case 0x13: vu0_st(ctx, ft, vuf_itof(vu0_ld(ctx, fs), op), dest); return;
        case 0x14: case 0x15: case 0x16: case 0x17: vu0_st(ctx, ft, vuf_ftoi(vu0_ld(ctx, fs), op), dest); return;
        case 0x1D: vu0_st(ctx, ft, _mm_and_ps(vu0_ld(ctx, fs), vuf_bits(0x7FFFFFFFu)), dest); return; /* vabs */
        case 0x1F: { /* vclip */
            uint32_t v[4] = { vu0_ld1(ctx, fs, 0), vu0_ld1(ctx, fs, 1), vu0_ld1(ctx, fs, 2), 0 };
            g_vu0_ctl[18] = ((g_vu0_ctl[18] << 6) | vuf_clip(v, vu0_ld1(ctx, ft, 3))) & 0xFFFFFFu;
            return;
        }
        case 0x2F: case 0x3B: return; /* vnop / vwaitq */
        case 0x30: vu0_st(ctx, ft, vu0_ld(ctx, fs), dest); return; /* vmove */
        case 0x31: { /* vmr32: x=y y=z z=w w=x */
            __m128 v = vu0_ld(ctx, fs);
            vu0_st(ctx, ft, _mm_shuffle_ps(v, v, _MM_SHUFFLE(0, 3, 2, 1)), dest);
            return;
        }
        case 0x34: case 0x36: { /* vlqi (post-increment) / vlqd (pre-decrement) */
            uint32_t is = fs & 15u, a = ctx->vi[is];
            if (op == 0x36) a = is ? (a - 1u) & 0xFFFFu : 0u;
            vu0_st(ctx, ft, _mm_loadu_ps((const float *)ee_vu0_mem(a)), dest);
            if (op == 0x34) a++;
            if (is != 0) ctx->vi[is] = a & 0xFFFFu;
            return;
        }
        case 0x35: case 0x37: { /* vsqi / vsqd */
            uint32_t it = ft & 15u, a = ctx->vi[it];
            if (op == 0x37) a = it ? (a - 1u) & 0xFFFFu : 0u;
            float *m = (float *)ee_vu0_mem(a);
            _mm_storeu_ps(m, vuf_merge(_mm_loadu_ps(m), vu0_ld(ctx, fs), dest));
            if (op == 0x35) a++;
            if (it != 0) ctx->vi[it] = a & 0xFFFFu;
            return;
        }
        case 0x38: { uint32_t st; ctx->vq = vuf_u2f(vuf_div(vu0_ld1(ctx, fs, fsf), vu0_ld1(ctx, ft, ftf), &st)); vu0_div_status(st); return; }
        case 0x39: { uint32_t st; ctx->vq = vuf_u2f(vuf_sqrt(vu0_ld1(ctx, ft, ftf), &st)); vu0_div_status(st); return; }
        case 0x3A: { uint32_t st; ctx->vq = vuf_u2f(vuf_rsqrt(vu0_ld1(ctx, fs, fsf), vu0_ld1(ctx, ft, ftf), &st)); vu0_div_status(st); return; }
        case 0x3C: if (ft & 15u) ctx->vi[ft & 15u] = vu0_ld1(ctx, fs, fsf) & 0xFFFFu; return; /* vmtir */
        case 0x3D: vu0_st(ctx, ft, _mm_castsi128_ps(_mm_set1_epi32((int16_t)ctx->vi[fs & 15u])), dest); return; /* vmfir */
        case 0x3E: { /* vilwr: the last enabled lane (w > z > y > x) wins */
            uint32_t lane = (dest & 1u) ? 3u : (dest & 2u) ? 2u : (dest & 4u) ? 1u : 0u;
            uint32_t v = ee_vu0_mem(ctx->vi[fs & 15u])[lane];
            if (dest && (ft & 15u)) ctx->vi[ft & 15u] = v & 0xFFFFu;
            return;
        }
        case 0x3F: { /* viswr */
            uint32_t *m = ee_vu0_mem(ctx->vi[fs & 15u]);
            for (uint32_t i = 0; i < 4; i++) if (dest & (8u >> i)) m[i] = ctx->vi[ft & 15u] & 0xFFFFu;
            return;
        }
        case 0x40: case 0x41: case 0x42: case 0x43: { /* vrnext / vrget / vrinit / vrxor */
            uint32_t R = g_vu0_ctl[20];
            if (op == 0x40) R = (R << 1) ^ (((R >> 4) ^ (R >> 22)) & 1u);
            else if (op == 0x42) R = vu0_ld1(ctx, fs, fsf);
            else if (op == 0x43) R ^= vu0_ld1(ctx, fs, fsf);
            R = 0x3F800000u | (R & 0x007FFFFFu);
            g_vu0_ctl[20] = R;
            if (op <= 0x41) vu0_st(ctx, ft, vuf_bits(R), dest);
            return;
        }
        default: break;
    }
    ee_cop2_warn_unimpl(pc, word);
}
