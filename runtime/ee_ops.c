#include <stdio.h>
#include <math.h>
#include <string.h>
#include "ee_ctx.h"
#include "ee_mem.h"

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
        ctx->r[rt].u64[0] = 0;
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

/* VU0 control registers 16..31 that EEContext does not hold: 16 status, 17 MAC, 18 clip,
 * 20 R, 21 I, 22 Q (mirrors ctx->vq). ee_exec_cop2 is in ee_cop2.h. */
uint32_t g_vu0_ctl[32] = { [20] = 0x3F800000u };

void ee_cop2_warn_callms(uint32_t pc) {
    static int callms_warn = 0;
    if (callms_warn++ < 4) fprintf(stderr, "[VU0] vcallms @ 0x%08X ignored\n", pc);
}

void ee_cop2_warn_unimpl(uint32_t pc, uint32_t word) {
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
