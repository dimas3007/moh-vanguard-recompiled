/* VU0 micro mode: the interpreter of vu1.c built with VU0's memory sizes, plus the glue that shares
 * VF/VI/ACC/Q/I/R and the flags with COP2 macro mode (EEContext and g_vu0_ctl, see ee_cop2.h).
 *
 * Programs run synchronously to the E bit when they are started, so the interlocked transfers
 * (qmfc2.i, cfc2.i ...) never have to wait and VPU_STAT always reads idle. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "ee_mem.h"

#define MOH_VU0 1
#define g_vu1             g_vu0
#define vu1_init          vu0_init
#define vu1_write_code    vu0_write_code
#define vu1_write_data_qw vu0_write_data_qw
#define vu1_run           vu0_run
#define g_vu1_trace_armed g_vu0_trace_armed
#include "vu1.c"
#include "vu0.h"

static Vu1Reg *vu0_qw(uint32_t qw) {
    if (qw & 0x400u) return vu1_reg_window(qw); /* 0x4000..0x43FF: VU1 registers */
    return &g_vu0.mem[qw & 0xFFu];
}

uint32_t *ee_vu0_mem(uint32_t qw_addr) { return vu0_qw(qw_addr)->u; }

/* MOH_VU0_STATS=1: every (start address, caller) pair with its run count, printed at exit and
 * whenever a new pair shows up. */
static struct { uint32_t start, pc, ra; uint64_t n; } g_calls[64];
static int g_ncalls = 0, g_call_stats = -1;

static void vu0_print_calls(void) {
    for (int i = 0; i < g_ncalls; i++)
        printf("[VU0] start=0x%03X from=0x%08X ra=0x%08X runs=%llu\n", g_calls[i].start, g_calls[i].pc,
               g_calls[i].ra, (unsigned long long)g_calls[i].n);
    fflush(stdout);
}

static void vu0_count_call(EEContext *ctx, uint32_t start, uint32_t pc) {
    if (g_call_stats < 0) {
        const char *s = getenv("MOH_VU0_STATS");
        g_call_stats = (s && *s && *s != '0');
        if (g_call_stats) atexit(vu0_print_calls);
    }
    if (!g_call_stats) return;
    for (int i = 0; i < g_ncalls; i++)
        if (g_calls[i].start == start && g_calls[i].pc == pc) { g_calls[i].n++; return; }
    if (g_ncalls == 64) return;
    g_calls[g_ncalls].start = start; g_calls[g_ncalls].pc = pc; g_calls[g_ncalls].ra = ctx->r[31].u32[0];
    g_calls[g_ncalls].n = 1;
    g_ncalls++;
    printf("[VU0] first run of start=0x%03X from=0x%08X ra=0x%08X\n", start, pc, ctx->r[31].u32[0]);
}

void vu0_run_ctx(EEContext *ctx, uint32_t pc, uint32_t start, int is_continue) {
    vu0_count_call(ctx, is_continue ? 0xFFFFu : start, pc);
    memcpy(&g_vu0.vf[1], &ctx->vf[1], 31u * 16u);
    memcpy(&g_vu0.acc, &ctx->vacc, 16);
    for (int i = 1; i < 16; i++) g_vu0.vi[i] = (uint16_t)ctx->vi[i];
    g_vu0.q = ctx->vq;
    g_vu0.i_reg = vuf_u2f(g_vu0_ctl[21]);
    g_vu0.r_reg = g_vu0_ctl[20];
    g_vu0.mac_int = g_vu0.mac_flags = ctx->vu0_mac;
    g_vu0.stat_int = g_vu0.status_flags = vu0_status(ctx);
    g_vu0.clip_int = g_vu0.clip_flags = g_vu0_ctl[18];

    vu0_run(start, is_continue);

    memcpy(&ctx->vf[1], &g_vu0.vf[1], 31u * 16u);
    memcpy(&ctx->vacc, &g_vu0.acc, 16);
    for (int i = 1; i < 16; i++) ctx->vi[i] = g_vu0.vi[i];
    ctx->vq = g_vu0.q;
    memcpy(&g_vu0_ctl[21], &g_vu0.i_reg, 4);
    g_vu0_ctl[20] = g_vu0.r_reg;
    ctx->vu0_mac = g_vu0.mac_flags;
    ctx->vu0_mac_sticky = 0;
    g_vu0_ctl[16] = g_vu0.status_flags & 0xFF0u;
    g_vu0_ctl[18] = g_vu0.clip_flags;
    g_vu0_ctl[26] = g_vu0.pc;
}

void ee_vu0_callms(EEContext *ctx, uint32_t pc, uint32_t start) { vu0_run_ctx(ctx, pc, start, 0); }
