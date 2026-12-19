#include <stdio.h>
#include <math.h>
#include <string.h>
#include "ee_ctx.h"
#include "ee_mem.h"
#include "ee_fpu.h"
#include <stdlib.h>
#include <xmmintrin.h>

/* PS2 FPU/VU arithmetic rounds toward zero and has no denormals. Match PCSX2's default EE/VU
 * MXCSR (0xFFC0: all exceptions masked, round toward zero, FTZ, DAZ) on the calling host
 * thread/fiber. MOH_FPU_NEAREST=1 keeps the host default (round to nearest) for A/B tests. */
void ee_fpu_set_host_mode(void) {
    static int nearest = -1;
    if (nearest < 0) {
        const char *e = getenv("MOH_FPU_NEAREST");
        nearest = (e && *e && *e != '0') ? 1 : 0;
    }
    if (!nearest) _mm_setcsr(0xFFC0u);
}

void ee_div(EEContext *ctx, int32_t a, int32_t b) {
    if (b == 0) {
        ctx->lo = (uint64_t)(int64_t)(a < 0 ? 1 : -1);
        ctx->hi = (uint64_t)(int64_t)a;
        return;
    }
    if (a == INT32_MIN && b == -1) {
        ctx->lo = (uint64_t)(int64_t)INT32_MIN;
        ctx->hi = 0;
        return;
    }
    ctx->lo = (uint64_t)(int64_t)(a / b);
    ctx->hi = (uint64_t)(int64_t)(a % b);
}

void ee_divu(EEContext *ctx, uint32_t a, uint32_t b) {
    if (b == 0) {
        ctx->lo = (uint64_t)(int64_t)(-1);
        ctx->hi = (uint64_t)(int64_t)(int32_t)a;
        return;
    }
    ctx->lo = (uint64_t)(int64_t)(int32_t)(a / b);
    ctx->hi = (uint64_t)(int64_t)(int32_t)(a % b);
}

volatile int g_moh_ei = 1; /* COP0 Status.EIE as set by di/ei */

void ee_exec_cop0(EEContext *ctx, uint32_t pc, uint32_t word) {
    uint32_t rs = (word >> 21) & 0x1F;
    uint32_t rt = (word >> 16) & 0x1F;
    uint32_t rd = (word >> 11) & 0x1F;
    if (rs == 0 && rt != 0) {
        /* mfc0: return synthetic cycle counter for Count (rd==9) */
        static uint32_t synthetic_count = 0;
        if (rd == 9) {
            synthetic_count += 1000u;
            ctx->r[rt].s64[0] = (int64_t)(int32_t)synthetic_count;
            return;
        }
        if (rd == 12) {
            /* Status: user-mode value with EIE (bit 16) mirroring di/ei. The libkernel/libc
             * critical sections (e.g. DIntr 0x0049FFA8, malloc 0x0049BBC8) test EIE and only
             * disable interrupts when it reads as set; reading 0 left them unprotected against
             * the back-edge IRQ poll / preemption in hle/kernel.c. */
            uint32_t st = 0x70020C11u | (g_moh_ei ? 0x00010000u : 0u);
            ctx->r[rt].s64[0] = (int64_t)(int32_t)st;
            return;
        }
        ctx->r[rt].u64[0] = 0;
        return;
    }
    if (rs == 4 && rd == 12) {
        /* mtc0 Status: only EIE is modelled (0x004A0558 restores the saved EIE this way) */
        g_moh_ei = (ctx->r[rt].u32[0] >> 16) & 1u;
        return;
    }
    /* DI/EI gate interrupt delivery at moh_irq_poll; mtc0 / eret are ignored in user-mode HLE */
    if (word == 0x42000039u) g_moh_ei = 0;      /* di */
    else if (word == 0x42000038u) g_moh_ei = 1; /* ei */
    (void)pc;
}

int ee_cop0_cond(EEContext *ctx) {
    (void)ctx;
    /* DMA/COP0 condition true (DMA idle) */
    return 1;
}

int ee_cop2_cond(EEContext *ctx) {
    (void)ctx;
    return 0;
}

void ee_lqc2(EEContext *ctx, int rt, uint32_t addr) {
    if (rt == 0) return;
    addr &= ~15u;
    uint8_t *p = ee_ptr(ctx, addr);
    if (p) {
        memcpy(&ctx->vf[rt], p, 16);
    }
}

void ee_sqc2(EEContext *ctx, int rt, uint32_t addr) {
    addr &= ~15u;
    uint8_t *p = ee_ptr(ctx, addr);
    if (p) {
        memcpy(p, &ctx->vf[rt], 16);
    }
}

/* VU0 control registers 16..31 that EEContext does not hold: 16 status, 17 MAC, 18 clip,
 * 20 R, 21 I, 22 Q (mirrors ctx->vq). */
static uint32_t g_vu0_ctl[32] = { [20] = 0x3F800000u };
static inline float vu0_i(void) { float f; memcpy(&f, &g_vu0_ctl[21], 4); return f; }
static inline int32_t vu0_ftoi(float f) {
    if (f != f) return 0;
    if (f >= 2147483647.0f) return 0x7FFFFFFF;
    if (f <= -2147483648.0f) return (int32_t)0x80000000u;
    return (int32_t)f;
}
static inline float vu0_fdiv(float num, float den) {
    if (den == 0.0f) {
        uint32_t a, b, r;
        memcpy(&a, &num, 4); memcpy(&b, &den, 4);
        r = ((a ^ b) & 0x80000000u) | 0x7F7FFFFFu;
        float f; memcpy(&f, &r, 4);
        return f;
    }
    return num / den;
}

void ee_exec_cop2(EEContext *ctx, uint32_t pc, uint32_t word) {
    uint32_t rs = (word >> 21) & 0x1F;
    uint32_t rt = (word >> 16) & 0x1F;
    uint32_t rd = (word >> 11) & 0x1F;
    /* qmfc2 / qmtc2 / cfc2 / ctc2 */
    if (rs == 0x01) { /* qmfc2 */
        if (rt != 0) ctx->r[rt] = ctx->vf[rd];
        return;
    }
    if (rs == 0x05) { /* qmtc2 */
        if (rd != 0) ctx->vf[rd] = ctx->r[rt];
        return;
    }
    if (rs == 0x02) { /* cfc2 */
        if (rt != 0) {
            uint32_t v;
            if (rd < 16) v = ctx->vi[rd] & 0xFFFFu;
            else if (rd == 22) memcpy(&v, &ctx->vq, 4);
            else v = g_vu0_ctl[rd];
            ctx->r[rt].s64[0] = (int64_t)(int32_t)v;
        }
        return;
    }
    if (rs == 0x06) { /* ctc2 */
        uint32_t v = ctx->r[rt].u32[0];
        if (rd > 0 && rd < 16) ctx->vi[rd] = v & 0xFFFFu;
        else if (rd == 22) memcpy(&ctx->vq, &v, 4);
        else if (rd == 20) g_vu0_ctl[20] = 0x3F800000u | (v & 0x007FFFFFu);
        else if (rd >= 16) g_vu0_ctl[rd] = v;
        return;
    }
    /* COP2 VU0 macro instructions (rs >= 0x10 -> CO bit set) */
    if (rs >= 0x10) {
        uint32_t dest = rs & 0xF; /* bit3=x, bit2=y, bit1=z, bit0=w */
        uint32_t fn = word & 0x3F;
        uint32_t fd = (word >> 6) & 0x1F;
        uint32_t fs = rd;
        uint32_t ft = rt;
        EEU128 *vf = ctx->vf;
        /* Keep vf[0] constant (0,0,0,1) */
        vf[0].f32[0] = 0.0f; vf[0].f32[1] = 0.0f; vf[0].f32[2] = 0.0f; vf[0].f32[3] = 1.0f;

        if (fn < 0x3C) {
            float res[4];
            int write_fd = 1;
            if (fn <= 0x03) { /* vaddbc */
                float b = vf[ft].f32[fn & 3];
                for (int i = 0; i < 4; i++) res[i] = vf[fs].f32[i] + b;
            } else if (fn <= 0x07) { /* vsubbc */
                float b = vf[ft].f32[fn & 3];
                for (int i = 0; i < 4; i++) res[i] = vf[fs].f32[i] - b;
            } else if (fn <= 0x0B) { /* vmaddbc */
                float b = vf[ft].f32[fn & 3];
                for (int i = 0; i < 4; i++) res[i] = ctx->vacc.f32[i] + vf[fs].f32[i] * b;
            } else if (fn <= 0x0F) { /* vmsubbc */
                float b = vf[ft].f32[fn & 3];
                for (int i = 0; i < 4; i++) res[i] = ctx->vacc.f32[i] - vf[fs].f32[i] * b;
            } else if (fn <= 0x13) { /* vmaxbc */
                float b = vf[ft].f32[fn & 3];
                for (int i = 0; i < 4; i++) res[i] = (vf[fs].f32[i] >= b) ? vf[fs].f32[i] : b;
            } else if (fn <= 0x17) { /* vminibc */
                float b = vf[ft].f32[fn & 3];
                for (int i = 0; i < 4; i++) res[i] = (vf[fs].f32[i] <= b) ? vf[fs].f32[i] : b;
            } else if (fn <= 0x1B) { /* vmulbc */
                float b = vf[ft].f32[fn & 3];
                for (int i = 0; i < 4; i++) res[i] = vf[fs].f32[i] * b;
            } else if (fn == 0x1C) { /* vmulq */
                for (int i = 0; i < 4; i++) res[i] = vf[fs].f32[i] * ctx->vq;
            } else if (fn == 0x1D) { /* vmaxi */
                float b = vu0_i();
                for (int i = 0; i < 4; i++) res[i] = (vf[fs].f32[i] >= b) ? vf[fs].f32[i] : b;
            } else if (fn == 0x1E) { /* vmuli */
                for (int i = 0; i < 4; i++) res[i] = vf[fs].f32[i] * vu0_i();
            } else if (fn == 0x1F) { /* vminii */
                float b = vu0_i();
                for (int i = 0; i < 4; i++) res[i] = (vf[fs].f32[i] <= b) ? vf[fs].f32[i] : b;
            } else if (fn == 0x22) { /* vaddi */
                for (int i = 0; i < 4; i++) res[i] = vf[fs].f32[i] + vu0_i();
            } else if (fn == 0x23) { /* vmaddi */
                for (int i = 0; i < 4; i++) res[i] = ctx->vacc.f32[i] + vf[fs].f32[i] * vu0_i();
            } else if (fn == 0x26) { /* vsubi */
                for (int i = 0; i < 4; i++) res[i] = vf[fs].f32[i] - vu0_i();
            } else if (fn == 0x27) { /* vmsubi */
                for (int i = 0; i < 4; i++) res[i] = ctx->vacc.f32[i] - vf[fs].f32[i] * vu0_i();
            } else if (fn >= 0x30 && fn <= 0x35) { /* viadd / visub / viaddi / viand / vior */
                uint32_t id = fd, is = fs, it = ft;
                uint32_t a = ctx->vi[is & 15] & 0xFFFFu, b = ctx->vi[it & 15] & 0xFFFFu, v;
                if (fn == 0x32) { int32_t imm = (int32_t)(fd & 0x1Fu); if (imm & 0x10) imm -= 32; v = a + (uint32_t)imm; id = it; }
                else if (fn == 0x30) v = a + b;
                else if (fn == 0x31) v = a - b;
                else if (fn == 0x34) v = a & b;
                else if (fn == 0x35) v = a | b;
                else { write_fd = 0; v = 0; id = 0; }
                if (id != 0 && id < 16) ctx->vi[id] = v & 0xFFFFu;
                if (fn != 0x33) return;
            } else if (fn == 0x38 || fn == 0x39) { /* vcallms / vcallmsr: VU0 micro mode not emulated */
                static int callms_warn = 0;
                if (callms_warn++ < 4) fprintf(stderr, "[VU0] vcallms @ 0x%08X ignored\n", pc);
                return;
            } else if (fn == 0x20) { /* vaddq */
                for (int i = 0; i < 4; i++) res[i] = vf[fs].f32[i] + ctx->vq;
            } else if (fn == 0x21) { /* vmaddq */
                for (int i = 0; i < 4; i++) res[i] = ctx->vacc.f32[i] + vf[fs].f32[i] * ctx->vq;
            } else if (fn == 0x24) { /* vsubq */
                for (int i = 0; i < 4; i++) res[i] = vf[fs].f32[i] - ctx->vq;
            } else if (fn == 0x25) { /* vmsubq */
                for (int i = 0; i < 4; i++) res[i] = ctx->vacc.f32[i] - vf[fs].f32[i] * ctx->vq;
            } else if (fn == 0x28) { /* vadd */
                for (int i = 0; i < 4; i++) res[i] = vf[fs].f32[i] + vf[ft].f32[i];
            } else if (fn == 0x29) { /* vmadd */
                for (int i = 0; i < 4; i++) res[i] = ctx->vacc.f32[i] + vf[fs].f32[i] * vf[ft].f32[i];
            } else if (fn == 0x2A) { /* vmul */
                for (int i = 0; i < 4; i++) res[i] = vf[fs].f32[i] * vf[ft].f32[i];
            } else if (fn == 0x2B) { /* vmax */
                for (int i = 0; i < 4; i++) res[i] = (vf[fs].f32[i] >= vf[ft].f32[i]) ? vf[fs].f32[i] : vf[ft].f32[i];
            } else if (fn == 0x2C) { /* vsub */
                for (int i = 0; i < 4; i++) res[i] = vf[fs].f32[i] - vf[ft].f32[i];
            } else if (fn == 0x2D) { /* vmsub */
                for (int i = 0; i < 4; i++) res[i] = ctx->vacc.f32[i] - vf[fs].f32[i] * vf[ft].f32[i];
            } else if (fn == 0x2E) { /* vopmsub */
                res[0] = ctx->vacc.f32[0] - vf[fs].f32[1] * vf[ft].f32[2];
                res[1] = ctx->vacc.f32[1] - vf[fs].f32[2] * vf[ft].f32[0];
                res[2] = ctx->vacc.f32[2] - vf[fs].f32[0] * vf[ft].f32[1];
                res[3] = vf[fd].f32[3];
            } else if (fn == 0x2F) { /* vmini */
                for (int i = 0; i < 4; i++) res[i] = (vf[fs].f32[i] <= vf[ft].f32[i]) ? vf[fs].f32[i] : vf[ft].f32[i];
            } else {
                write_fd = 0;
            }
            if (write_fd) {
                if (fd != 0) {
                    if (dest & 8) vf[fd].f32[0] = res[0];
                    if (dest & 4) vf[fd].f32[1] = res[1];
                    if (dest & 2) vf[fd].f32[2] = res[2];
                    if (dest & 1) vf[fd].f32[3] = res[3];
                }
                return;
            }
        } else {
            uint32_t sub = (fd << 2) | (fn & 3);
            if (sub <= 0x03) { /* vaddabc */
                float b = vf[ft].f32[sub & 3];
                for (int i = 0; i < 4; i++) if (dest & (8 >> i)) ctx->vacc.f32[i] = vf[fs].f32[i] + b;
                return;
            }
            if (sub <= 0x07) { /* vsubabc */
                float b = vf[ft].f32[sub & 3];
                for (int i = 0; i < 4; i++) if (dest & (8 >> i)) ctx->vacc.f32[i] = vf[fs].f32[i] - b;
                return;
            }
            if (sub <= 0x0B) { /* vmaddabc */
                float b = vf[ft].f32[sub & 3];
                for (int i = 0; i < 4; i++) if (dest & (8 >> i)) ctx->vacc.f32[i] += vf[fs].f32[i] * b;
                return;
            }
            if (sub <= 0x0F) { /* vmsubabc */
                float b = vf[ft].f32[sub & 3];
                for (int i = 0; i < 4; i++) if (dest & (8 >> i)) ctx->vacc.f32[i] -= vf[fs].f32[i] * b;
                return;
            }
            if (sub >= 0x10 && sub <= 0x13) { /* vitof0/4/12/15 */
                static const float sc[4] = { 1.0f, 1.0f/16.0f, 1.0f/4096.0f, 1.0f/32768.0f };
                if (ft != 0) for (int i = 0; i < 4; i++) if (dest & (8 >> i)) vf[ft].f32[i] = (float)vf[fs].s32[i] * sc[sub & 3];
                return;
            }
            if (sub >= 0x14 && sub <= 0x17) { /* vftoi0/4/12/15 (saturating) */
                static const float sc[4] = { 1.0f, 16.0f, 4096.0f, 32768.0f };
                if (ft != 0) for (int i = 0; i < 4; i++) if (dest & (8 >> i)) vf[ft].s32[i] = vu0_ftoi(vf[fs].f32[i] * sc[sub & 3]);
                return;
            }
            if (sub == 0x1C || sub == 0x1E || (sub >= 0x20 && sub <= 0x27)) { /* vmulaq/vmulai/vaddaq/.../vmsubai */
                float b = (sub == 0x1C || sub == 0x20 || sub == 0x21 || sub == 0x24 || sub == 0x25) ? ctx->vq : vu0_i();
                for (int i = 0; i < 4; i++) {
                    if (!(dest & (8 >> i))) continue;
                    float a = vf[fs].f32[i];
                    switch (sub) {
                        case 0x1C: case 0x1E: ctx->vacc.f32[i] = a * b; break;
                        case 0x20: case 0x22: ctx->vacc.f32[i] = a + b; break;
                        case 0x21: case 0x23: ctx->vacc.f32[i] += a * b; break;
                        case 0x24: case 0x26: ctx->vacc.f32[i] = a - b; break;
                        default:              ctx->vacc.f32[i] -= a * b; break;
                    }
                }
                return;
            }
            if (sub == 0x1F) { /* vclip */
                float w = fabsf(vf[ft].f32[3]);
                uint32_t c = 0;
                if (vf[fs].f32[0] >  w) c |= 0x01u;
                if (vf[fs].f32[0] < -w) c |= 0x02u;
                if (vf[fs].f32[1] >  w) c |= 0x04u;
                if (vf[fs].f32[1] < -w) c |= 0x08u;
                if (vf[fs].f32[2] >  w) c |= 0x10u;
                if (vf[fs].f32[2] < -w) c |= 0x20u;
                g_vu0_ctl[18] = ((g_vu0_ctl[18] << 6) | c) & 0xFFFFFFu;
                return;
            }
            if (sub == 0x3C) { /* vmtir */
                if (ft != 0 && ft < 16) ctx->vi[ft] = vf[fs].u32[dest & 3] & 0xFFFFu;
                return;
            }
            if (sub == 0x3D) { /* vmfir */
                if (ft != 0) for (int i = 0; i < 4; i++) if (dest & (8 >> i)) vf[ft].s32[i] = (int16_t)(ctx->vi[fs & 15] & 0xFFFFu);
                return;
            }
            if (sub >= 0x40 && sub <= 0x43) { /* vrnext / vrget / vrinit / vrxor */
                uint32_t R = g_vu0_ctl[20];
                if (sub == 0x40) {
                    uint32_t x = (R >> 4) & 1u, y = (R >> 22) & 1u;
                    R = 0x3F800000u | (((R << 1) ^ (x ^ y)) & 0x007FFFFFu);
                } else if (sub == 0x42) {
                    R = 0x3F800000u | (vf[fs].u32[dest & 3] & 0x007FFFFFu);
                } else if (sub == 0x43) {
                    R = 0x3F800000u | ((R ^ vf[fs].u32[dest & 3]) & 0x007FFFFFu);
                }
                g_vu0_ctl[20] = R;
                if ((sub == 0x40 || sub == 0x41) && ft != 0)
                    for (int i = 0; i < 4; i++) if (dest & (8 >> i)) vf[ft].u32[i] = R;
                return;
            }
            if (sub >= 0x18 && sub <= 0x1B) { /* vmulabc */
                float b = vf[ft].f32[sub & 3];
                for (int i = 0; i < 4; i++) if (dest & (8 >> i)) ctx->vacc.f32[i] = vf[fs].f32[i] * b;
                return;
            }
            if (sub == 0x1D) { /* vabs */
                if (ft != 0) for (int i = 0; i < 4; i++) if (dest & (8 >> i)) vf[ft].f32[i] = fabsf(vf[fs].f32[i]);
                return;
            }
            if (sub == 0x28) { /* vadda */
                for (int i = 0; i < 4; i++) if (dest & (8 >> i)) ctx->vacc.f32[i] = vf[fs].f32[i] + vf[ft].f32[i];
                return;
            }
            if (sub == 0x29) { /* vmadda */
                for (int i = 0; i < 4; i++) if (dest & (8 >> i)) ctx->vacc.f32[i] += vf[fs].f32[i] * vf[ft].f32[i];
                return;
            }
            if (sub == 0x2A) { /* vmula */
                for (int i = 0; i < 4; i++) if (dest & (8 >> i)) ctx->vacc.f32[i] = vf[fs].f32[i] * vf[ft].f32[i];
                return;
            }
            if (sub == 0x2C) { /* vsuba */
                for (int i = 0; i < 4; i++) if (dest & (8 >> i)) ctx->vacc.f32[i] = vf[fs].f32[i] - vf[ft].f32[i];
                return;
            }
            if (sub == 0x2D) { /* vmsuba */
                for (int i = 0; i < 4; i++) if (dest & (8 >> i)) ctx->vacc.f32[i] -= vf[fs].f32[i] * vf[ft].f32[i];
                return;
            }
            if (sub == 0x2E) { /* vopmula */
                ctx->vacc.f32[0] = vf[fs].f32[1] * vf[ft].f32[2];
                ctx->vacc.f32[1] = vf[fs].f32[2] * vf[ft].f32[0];
                ctx->vacc.f32[2] = vf[fs].f32[0] * vf[ft].f32[1];
                return;
            }
            if (sub == 0x30) { /* vmove ft, fs */
                if (ft != 0) for (int i = 0; i < 4; i++) if (dest & (8 >> i)) vf[ft].f32[i] = vf[fs].f32[i];
                return;
            }
            if (sub == 0x31) { /* vmr32 ft, fs */
                if (ft != 0) {
                    float x = vf[fs].f32[0], y = vf[fs].f32[1], z = vf[fs].f32[2], w = vf[fs].f32[3];
                    if (dest & 8) vf[ft].f32[0] = y;
                    if (dest & 4) vf[ft].f32[1] = z;
                    if (dest & 2) vf[ft].f32[2] = w;
                    if (dest & 1) vf[ft].f32[3] = x;
                }
                return;
            }
            if (sub == 0x34) { /* vlqi */ if (fs < 16) ctx->vi[fs] = (ctx->vi[fs] + 1u) & 0xFFFFu; return; }
            if (sub == 0x35) { /* vsqi */ if (ft < 16) ctx->vi[ft] = (ctx->vi[ft] + 1u) & 0xFFFFu; return; }
            if (sub == 0x36) { /* vlqd */ if (fs < 16) ctx->vi[fs] = (ctx->vi[fs] - 1u) & 0xFFFFu; return; }
            if (sub == 0x37) { /* vsqd */ if (ft < 16) ctx->vi[ft] = (ctx->vi[ft] - 1u) & 0xFFFFu; return; }
            if (sub == 0x38) { /* vdiv */
                float num = vf[fs].f32[(dest >> 0) & 3];
                float den = vf[ft].f32[(dest >> 2) & 3];
                ctx->vq = vu0_fdiv(num, den);
                return;
            }
            if (sub == 0x39) { /* vsqrt */
                ctx->vq = sqrtf(fabsf(vf[ft].f32[(dest >> 2) & 3]));
                return;
            }
            if (sub == 0x3A) { /* vrsqrt */
                float num = vf[fs].f32[(dest >> 0) & 3];
                float den = sqrtf(fabsf(vf[ft].f32[(dest >> 2) & 3]));
                ctx->vq = vu0_fdiv(num, den);
                return;
            }
            if (sub == 0x3B || sub == 0x2F) { /* vwaitq / vnop */
                return;
            }
        }
    }
    static int vu_warn = 0;
    if (vu_warn++ < 16) {
        fprintf(stderr, "[VU0] unimplemented COP2 op @ 0x%08X: 0x%08X\n", pc, word);
    }
}

/* ee_exec_mmi lives in ee_mmi.c */

void ee_unimpl(EEContext *ctx, uint32_t pc, uint32_t word) {
    (void)ctx;
    static int u_warn = 0;
    if (u_warn++ < 16) {
        fprintf(stderr, "[EE] unimplemented instruction @ 0x%08X: 0x%08X\n", pc, word);
    }
}
