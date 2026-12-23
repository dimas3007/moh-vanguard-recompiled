#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <xmmintrin.h>
#include "vu1.h"
#include "gs.h"
#include "vu_fmac.h"

/* This file is the micro-mode interpreter of both vector units. gs/vu0.c includes it with
 * MOH_VU0=1, which renames the state and entry points and selects VU0's memory sizes. */
#ifndef MOH_VU0
#define MOH_VU0 0
#endif
#if MOH_VU0
#define VU_PC_MASK 0x1FFu                        /* 4 KB program memory */
#define VU_CODE_MASK 0xFFFu
#define VU_QW_MASK 0xFFFFu                       /* reduced in vu0_qw(): bit 10 selects VU1's registers */
static Vu1Reg *vu0_qw(uint32_t qw);
#define VU_MEM(qw) (*vu0_qw(qw))
#define VU_STAT_TAG "[VU0STAT]"
#else
#define VU_PC_MASK 0x7FFu
#define VU_CODE_MASK (VU1_CODE_SIZE - 1u)
#define VU_QW_MASK 0x3FFu
#define VU_MEM(qw) (g_vu1.mem[qw])
#define VU_STAT_TAG "[VUSTAT]"
#endif

Vu1State g_vu1;

/* ---------------------------------------------------------------------------------------------
 * Debug: MOH_VU_STATS=1 prints an opcode / event histogram every 65536 microprogram runs.
 *        MOH_VU_TRACE=n dumps n XGKICK packets (GIF tag + decoded registers) to stdout,
 *        starting after MOH_VU_TRACE_AFTER=k kicks (default 0), every MOH_VU_TRACE_EVERY=m-th
 *        kick. Tracing is armed by VIF1 once the game UI state (0x004F0654) equals
 *        MOH_VU_TRACE_UI (default 3 = in level; negative = from boot). Lines are prefixed [VUTR].
 * ------------------------------------------------------------------------------------------- */
static int      g_vu_dbg_init = 0;
static int      g_vu_stats = 0;
/* MXCSR rounding for VU1 math. Default round-to-nearest: chop (PCSX2's VU default, MOH_VU_ROUND=chop)
 * shifts sprite edges of the menu logo/text by 1/16 px and makes them visibly jagged in the software GS. */
static unsigned g_vu_csr_rc = MOH_VU0 ? 0x6000u : 0; /* VU0 chops, like macro mode */
static uint64_t g_vu_trace_n = 0, g_vu_trace_after = 0, g_vu_trace_base = 0, g_vu_trace_every = 1, g_vu_trace_done = 0;
int g_vu1_trace_armed = 0;
#if !MOH_VU0
#include "ee_ctx.h"
/* VU1 registers as seen in VU0's address space at qword 0x400 (32 VF, then VI, then the control
 * registers). VI/control reads are copies: VU0 programs that write VU1's integer registers this
 * way are not supported. */
Vu1Reg *vu1_reg_window(uint32_t idx) {
    static Vu1Reg tmp;
    idx &= 0x3Fu;
    if (idx < 32u) return &g_vu1.vf[idx];
    memset(&tmp, 0, sizeof(tmp));
    if (idx < 48u) tmp.u[0] = g_vu1.vi[idx - 32u];
    else if (idx == 48u) tmp.u[0] = g_vu1.status_flags;
    else if (idx == 49u) tmp.u[0] = g_vu1.mac_flags;
    else if (idx == 50u) tmp.u[0] = g_vu1.clip_flags;
    else if (idx == 52u) tmp.u[0] = g_vu1.r_reg;
    else if (idx == 53u) tmp.f[0] = g_vu1.i_reg;
    else if (idx == 54u) tmp.f[0] = g_vu1.q;
    else if (idx == 55u) tmp.f[0] = g_vu1.p;
    else if (idx == 58u) tmp.u[0] = g_vu1.pc;
    return &tmp;
}
/* ctc2 $31 (CMSAR1) starts a VU1 program from VU0 macro mode */
void ee_vu1_callms(EEContext *ctx, uint32_t start) { (void)ctx; vu1_run(start, 0); }
#endif

static uint64_t g_st_up[64 + 128];
static uint64_t g_st_lo[0x180];
enum { EV_STALL_CYC, EV_STALLS, EV_VIBAK, EV_VIBAK_DIFF, EV_DSLOT_BR, EV_EBIT_BR, EV_XG_WRAP, EV_DTBIT,
       EV_GUARD, EV_QREAD_BUSY, EV_FLAGREAD, EV_FLAG_STALE, EV_CLAMP, EV_LOWER_DISCARD, EV_MAX };
static uint64_t g_st_ev[EV_MAX];
static const char *g_ev_names[EV_MAX] = { "stall_cycles", "stalls", "vi_backup_reads", "vi_backup_differs",
    "branch_in_delay_slot", "branch_in_ebit_slot", "xgkick_wrap", "d_or_t_bit", "runaway_guard",
    "q_read_while_div_busy", "flag_reads", "flag_read_differs_from_immediate", "fmac_clamped", "lower_discarded" };

static void vu1_dbg_init(void) {
    if (g_vu_dbg_init) return;
    g_vu_dbg_init = 1;
    const char *s = getenv("MOH_VU_STATS");
    g_vu_stats = (s && *s && *s != '0');
    s = getenv("MOH_VU_ROUND");
    if (s && (s[0] == 'c' || s[0] == 'C' || s[0] == 'z' || s[0] == 'Z')) g_vu_csr_rc = 0x6000u;
    s = getenv("MOH_VU_TRACE");
    if (s) g_vu_trace_n = strtoull(s, NULL, 0);
    s = getenv("MOH_VU_TRACE_AFTER");
    if (s) g_vu_trace_after = strtoull(s, NULL, 0);
    s = getenv("MOH_VU_TRACE_EVERY");
    if (s && strtoull(s, NULL, 0) > 0) g_vu_trace_every = strtoull(s, NULL, 0);
}

static void vu1_print_stats(void) {
    printf(VU_STAT_TAG " runs=%llu cycles=%llu xgkicks=%llu\n", (unsigned long long)g_vu1.exec_count,
           (unsigned long long)g_vu1.cycle, (unsigned long long)g_vu1.xgkick_count);
    printf(VU_STAT_TAG " upper:");
    for (int i = 0; i < 64 + 128; i++) if (g_st_up[i]) printf(" %s%02X=%llu", i < 64 ? "f" : "s", i < 64 ? i : i - 64, (unsigned long long)g_st_up[i]);
    printf("\n" VU_STAT_TAG " lower:");
    for (int i = 0; i < 0x180; i++) if (g_st_lo[i]) printf(" %s%02X=%llu", i < 0x80 ? "g2_" : i < 0x100 ? "g1_" : "sp_", i & 0x7F, (unsigned long long)g_st_lo[i]);
    printf("\n" VU_STAT_TAG " events:");
    for (int i = 0; i < EV_MAX; i++) printf(" %s=%llu", g_ev_names[i], (unsigned long long)g_st_ev[i]);
    printf("\n");
    fflush(stdout);
}

/* Operand analysis of each instruction pair, valid until its program word is rewritten */
static uint8_t g_reads_valid[VU_PC_MASK + 1u];

void vu1_init(void) {
    memset(&g_vu1, 0, sizeof(g_vu1));
    memset(g_reads_valid, 0, sizeof(g_reads_valid));
    g_vu1.vf[0].f[0] = 0.0f;
    g_vu1.vf[0].f[1] = 0.0f;
    g_vu1.vf[0].f[2] = 0.0f;
    g_vu1.vf[0].f[3] = 1.0f;
    g_vu1.r_reg = 0x3F800000u;
    g_vu1.q = 1.0f;
    vu1_dbg_init();
}

void vu1_write_code(uint32_t byte_addr, const uint8_t *src, uint32_t bytes) {
    for (uint32_t a = byte_addr & ~7u; a < byte_addr + bytes; a += 8u) g_reads_valid[(a >> 3) & VU_PC_MASK] = 0;
    for (uint32_t i = 0; i < bytes; i++) {
        g_vu1.code[(byte_addr + i) & VU_CODE_MASK] = src[i];
    }
}

void vu1_write_data_qw(uint32_t qw_addr, uint32_t x, uint32_t y, uint32_t z, uint32_t w) {
    uint32_t idx = qw_addr & 0x3FFu;
    g_vu1.mem[idx].u[0] = x;
    g_vu1.mem[idx].u[1] = y;
    g_vu1.mem[idx].u[2] = z;
    g_vu1.mem[idx].u[3] = w;
}

static inline float vu1_as_f(uint32_t u) {
    float f;
    memcpy(&f, &u, 4);
    return f;
}

static inline uint32_t vu1_as_u(float f) {
    uint32_t u;
    memcpy(&u, &f, 4);
    return u;
}

/* Masked register / memory copy with whole-vector stores: lane stores followed by a vector load
 * of the same register defeat store forwarding. */
static inline void vu1_copy(Vu1Reg *dst, const float *src, uint32_t dest) {
#define L(b) { (b) & 8 ? -1 : 0, (b) & 4 ? -1 : 0, (b) & 2 ? -1 : 0, (b) & 1 ? -1 : 0 }
    static const int32_t mask[16][4] = { L(0), L(1), L(2), L(3), L(4), L(5), L(6), L(7),
                                         L(8), L(9), L(10), L(11), L(12), L(13), L(14), L(15) };
#undef L
    __m128i m = _mm_loadu_si128((const __m128i *)(const void *)mask[dest & 15u]);
    _mm_storeu_ps(dst->f, vuf_select(m, _mm_loadu_ps(src), _mm_loadu_ps(dst->f)));
}

static inline void vu1_enforce_zero(void) {
    _mm_storeu_ps(g_vu1.vf[0].f, _mm_set_ps(1.0f, 0.0f, 0.0f, 0.0f));
    g_vu1.vi[0] = 0;
}

/* ---- flag pipeline ------------------------------------------------------------------------ */

static inline void vu1_flags_push(void) {
    uint32_t n = g_vu1.flag_cnt;
    if (n == VU1_FLAG_PIPE) { /* cannot happen with 4-cycle latency; drop the oldest */
        Vu1FlagEntry *o = &g_vu1.flag_pipe[g_vu1.flag_head];
        g_vu1.mac_flags = o->mac; g_vu1.status_flags = o->stat; g_vu1.clip_flags = o->clip;
        g_vu1.flag_head = (g_vu1.flag_head + 1u) % VU1_FLAG_PIPE;
        n--;
    }
    Vu1FlagEntry *e = &g_vu1.flag_pipe[(g_vu1.flag_head + n) % VU1_FLAG_PIPE];
    e->ready = g_vu1.cycle + 4u;
    e->mac = g_vu1.mac_int;
    e->stat = g_vu1.stat_int;
    e->clip = g_vu1.clip_int;
    g_vu1.flag_cnt = n + 1u;
}

static inline void vu1_flags_flush(int all) {
    while (g_vu1.flag_cnt) {
        Vu1FlagEntry *e = &g_vu1.flag_pipe[g_vu1.flag_head];
        if (!all && e->ready > g_vu1.cycle) break;
        g_vu1.mac_flags = e->mac;
        g_vu1.status_flags = e->stat;
        g_vu1.clip_flags = e->clip;
        g_vu1.flag_head = (g_vu1.flag_head + 1u) % VU1_FLAG_PIPE;
        g_vu1.flag_cnt--;
    }
}

/* FDIV delivers D/I with Q, outside the FMAC pipe: patch pending snapshots too. */
static void vu1_flags_patch_stat(uint32_t keep_mask, uint32_t set_bits) {
    g_vu1.stat_int = (g_vu1.stat_int & keep_mask) | set_bits;
    g_vu1.status_flags = (g_vu1.status_flags & keep_mask) | set_bits;
    for (uint32_t k = 0; k < g_vu1.flag_cnt; k++) {
        Vu1FlagEntry *e = &g_vu1.flag_pipe[(g_vu1.flag_head + k) % VU1_FLAG_PIPE];
        e->stat = (e->stat & keep_mask) | set_bits;
    }
}

/* MAC flags from the unclamped result, then clamp it. Status Z/S/U/O = OR over lanes, sticky
 * bits 6..9 accumulate, D/I (4,5) and their sticky bits are preserved. */
static inline void vu1_mac_clamp(Vu1Reg *v, uint32_t dest) {
    __m128 r = _mm_loadu_ps(v->f);
    uint32_t mac = vuf_mac(r, dest);
    uint32_t st = vuf_mac_status(mac);
    if (mac & 0xF000u) g_st_ev[EV_CLAMP]++;
    _mm_storeu_ps(v->f, vuf_clamp(r));
    g_vu1.mac_int = mac;
    g_vu1.stat_int = (g_vu1.stat_int & 0xFF0u) | st | (st << 6);
}

/* Upper result staged until the lower instruction of the same pair has read its operands:
 * both halves of a VU instruction pair see the register file as it was before the pair. */
typedef struct {
    int      kind;    /* 0 none, 1 vf (float lanes), 2 acc, 3 vf (raw lanes), 4 clip */
    uint32_t idx, dest;
    Vu1Reg   val;
    int      mac;     /* update MAC/status flags from val (FMAC arithmetic only) */
    uint32_t clip;
} Vu1UpperWb;
static Vu1UpperWb g_up_wb;

static void vu1_commit_upper(void) {
    Vu1UpperWb *w = &g_up_wb;
    if (w->mac) {
        vu1_mac_clamp(&w->val, w->dest);
        vu1_flags_push();
    }
    if (w->kind == 1 || w->kind == 3) {
        if (w->idx != 0) {
            uint64_t rdy = g_vu1.cycle + 4u;
            vu1_copy(&g_vu1.vf[w->idx], w->val.f, w->dest);
            for (int i = 0; i < 4; i++) if (w->dest & (8u >> i)) {
                g_vu1.vf_ready[w->idx][i] = rdy;
            }
        }
    } else if (w->kind == 2) {
        vu1_copy(&g_vu1.acc, w->val.f, w->dest);
    } else if (w->kind == 4) {
        g_vu1.clip_int = w->clip;
        vu1_flags_push();
    }
    w->kind = 0;
    w->mac = 0;
}

/* ---- stall analysis ------------------------------------------------------------------------ */

typedef struct {
    uint8_t  vf[3];     /* VF registers read */
    uint8_t  vfm[3];    /* lane masks (bit3 = x) */
    uint8_t  nvf;
    uint8_t  vi[2];     /* VI registers read */
    uint8_t  nvi;
    uint8_t  qwait;     /* needs FDIV unit idle (DIV/SQRT/RSQRT/WAITQ) */
    uint8_t  pwait;     /* needs EFU idle */
    uint8_t  drop_vf;   /* VF register written by both halves (0 = none): the lower write is dropped */
    uint8_t  lower_nop; /* MOVE with an empty dest or to vf0 */
} Vu1Reads;

static inline void rd_vf(Vu1Reads *r, uint32_t reg, uint32_t mask) {
    if (reg == 0 || mask == 0) return;
    r->vf[r->nvf] = (uint8_t)reg; r->vfm[r->nvf] = (uint8_t)mask; r->nvf++;
}
static inline void rd_vi(Vu1Reads *r, uint32_t reg) {
    reg &= 15u;
    if (reg == 0) return;
    r->vi[r->nvi++] = (uint8_t)reg;
}

static void vu1_upper_reads(uint32_t up, Vu1Reads *r) {
    uint32_t dest = (up >> 21) & 0xFu;
    uint32_t ft   = (up >> 16) & 0x1Fu;
    uint32_t fs   = (up >> 11) & 0x1Fu;
    uint32_t fn   = up & 0x3Fu;
    if (fn < 0x1C) { rd_vf(r, fs, dest); rd_vf(r, ft, 8u >> (fn & 3u)); }
    else if (fn < 0x28) rd_vf(r, fs, dest);
    else if (fn == 0x2E) { rd_vf(r, fs, 0xE); rd_vf(r, ft, 0xE); }
    else if (fn < 0x30) { rd_vf(r, fs, dest); rd_vf(r, ft, dest); }
    else if (fn >= 0x3C) {
        uint32_t op2 = ((up >> 6) & 0x1Fu) * 4u + (fn & 3u);
        if (op2 < 0x10 || (op2 >= 0x18 && op2 <= 0x1B)) { rd_vf(r, fs, dest); rd_vf(r, ft, 8u >> (op2 & 3u)); }
        else if (op2 < 0x1F || (op2 >= 0x20 && op2 <= 0x27)) rd_vf(r, fs, dest);
        else if (op2 == 0x1F) { rd_vf(r, fs, 0xE); rd_vf(r, ft, 0x1); }
        else if (op2 == 0x2E) { rd_vf(r, fs, 0xE); rd_vf(r, ft, 0xE); }
        else if (op2 >= 0x28 && op2 <= 0x2D) { rd_vf(r, fs, dest); rd_vf(r, ft, dest); }
    }
}

static void vu1_lower_reads(uint32_t lo, Vu1Reads *r) {
    uint32_t op   = (lo >> 25) & 0x7Fu;
    uint32_t dest = (lo >> 21) & 0xFu;
    uint32_t ft   = (lo >> 16) & 0x1Fu;
    uint32_t fs   = (lo >> 11) & 0x1Fu;
    uint32_t fn   = lo & 0x3Fu;
    uint32_t fsf  = 8u >> ((lo >> 21) & 3u);
    uint32_t ftf  = 8u >> ((lo >> 23) & 3u);
    if (lo & 0x80000000u) {
        if (op != 0x40) return;
        if (fn == 0x30 || fn == 0x31 || fn == 0x34 || fn == 0x35) { rd_vi(r, fs); rd_vi(r, ft); return; }
        if (fn == 0x32) { rd_vi(r, fs); return; }
        if (fn < 0x3C) return;
        uint32_t op2 = ((lo >> 6) & 0x1Fu) * 4u + (fn & 3u);
        switch (op2) {
            case 0x30: rd_vf(r, fs, dest); break;                                   /* MOVE */
            case 0x31: rd_vf(r, fs, ((dest >> 1) | (dest << 3)) & 0xFu); break;     /* MR32: lane i reads i+1 */
            case 0x34: case 0x36: rd_vi(r, fs); break;                              /* LQI/LQD */
            case 0x35: case 0x37: rd_vf(r, fs, dest); rd_vi(r, ft); break;          /* SQI/SQD */
            case 0x38: case 0x3A: rd_vf(r, fs, fsf); rd_vf(r, ft, ftf); r->qwait = 1; break;
            case 0x39: rd_vf(r, ft, ftf); r->qwait = 1; break;
            case 0x3B: r->qwait = 1; break;
            case 0x3C: case 0x42: case 0x43: rd_vf(r, fs, fsf); break;               /* MTIR/RINIT/RXOR */
            case 0x3D: case 0x3E: rd_vi(r, fs); break;                              /* MFIR/ILWR */
            case 0x3F: rd_vi(r, fs); rd_vi(r, ft); break;                           /* ISWR */
            case 0x6C: rd_vi(r, fs); break;                                         /* XGKICK */
            case 0x70: case 0x71: case 0x72: case 0x73: rd_vf(r, fs, 0xE); r->pwait = 1; break;
            case 0x74: rd_vf(r, fs, 0xC); r->pwait = 1; break;
            case 0x75: rd_vf(r, fs, 0xA); r->pwait = 1; break;
            case 0x7C: rd_vf(r, fs, 0xF); r->pwait = 1; break;
            case 0x76: case 0x78: case 0x79: case 0x7A: case 0x7D: case 0x7E: rd_vf(r, fs, fsf); r->pwait = 1; break;
            case 0x7B: r->pwait = 1; break;
            default: break;
        }
        return;
    }
    switch (op) {
        case 0x00: case 0x04: case 0x08: case 0x09: case 0x1A: case 0x18: case 0x1B:
        case 0x24: case 0x25: case 0x2C: case 0x2D: case 0x2E: case 0x2F:
            rd_vi(r, fs); break;
        case 0x01: rd_vf(r, fs, dest); rd_vi(r, ft); break;
        case 0x05: case 0x28: case 0x29: rd_vi(r, fs); rd_vi(r, ft); break;
        default: break;
    }
}

/* ---- XGKICK ------------------------------------------------------------------------------ */

/* Length (in qw) of the GIF packet starting at VU memory qw 'pos', following tags until EOP. */
static uint32_t vu1_gif_packet_len(uint32_t pos) {
    uint32_t n = 0;
    while (n < 1024u) {
        const Vu1Reg *t = &g_vu1.mem[(pos + n) & 0x3FFu];
        uint32_t nloop = t->u[0] & 0x7FFFu;
        uint32_t eop   = (t->u[0] >> 15) & 1u;
        uint32_t flg   = (t->u[1] >> 26) & 3u;
        uint32_t nreg  = (t->u[1] >> 28) & 0xFu;
        if (nreg == 0) nreg = 16;
        n++;
        if (flg == 0) n += nloop * nreg;
        else if (flg == 1) n += (nloop * nreg + 1u) / 2u;
        else n += nloop;
        if (eop) break;
    }
    return n > 1024u ? 1024u : n;
}

static void vu1_trace_packet(const Vu1Reg *pk, uint32_t len, uint32_t addr) {
    printf("[VUTR] kick=%llu run=%llu frame=%llu addr=%u len=%u\n", (unsigned long long)g_vu1.xgkick_count,
           (unsigned long long)g_vu1.exec_count, (unsigned long long)gs_get_kick_count(), addr, len);
    uint32_t p = 0;
    while (p < len) {
        const Vu1Reg *t = &pk[p++];
        uint64_t regs = (uint64_t)t->u[2] | ((uint64_t)t->u[3] << 32);
        uint32_t nloop = t->u[0] & 0x7FFFu;
        uint32_t eop   = (t->u[0] >> 15) & 1u;
        uint32_t pre   = (t->u[1] >> 14) & 1u;
        uint32_t prim  = (t->u[1] >> 15) & 0x7FFu;
        uint32_t flg   = (t->u[1] >> 26) & 3u;
        uint32_t nreg  = (t->u[1] >> 28) & 0xFu;
        if (nreg == 0) nreg = 16;
        printf("[VUTR]  tag nloop=%u eop=%u pre=%u prim=0x%03X flg=%u nreg=%u regs=%016llX\n",
               nloop, eop, pre, prim, flg, nreg, (unsigned long long)regs);
        if (flg != 0) { p += (flg == 1) ? (nloop * nreg + 1u) / 2u : nloop; if (eop) break; continue; }
        for (uint32_t l = 0; l < nloop && p < len; l++) {
            char line[512];
            int o = snprintf(line, sizeof(line), "[VUTR]   ");
            for (uint32_t r = 0; r < nreg && p < len; r++) {
                const Vu1Reg *d = &pk[p++];
                uint32_t reg = (uint32_t)((regs >> (r * 4u)) & 0xFu);
                if (o > 440) continue;
                switch (reg) {
                    case 0x0: o += snprintf(line + o, sizeof(line) - o, "PRIM=%03X ", d->u[0] & 0x7FFu); break;
                    case 0x1: o += snprintf(line + o, sizeof(line) - o, "RGBA=%u,%u,%u,%u ", d->u[0] & 0xFF, d->u[1] & 0xFF, d->u[2] & 0xFF, d->u[3] & 0xFF); break;
                    case 0x2: o += snprintf(line + o, sizeof(line) - o, "ST=%.4g,%.4g,%.4g ", d->f[0], d->f[1], d->f[2]); break;
                    case 0x3: o += snprintf(line + o, sizeof(line) - o, "UV=%.2f,%.2f ", (d->u[0] & 0x3FFF) / 16.0, (d->u[1] & 0x3FFF) / 16.0); break;
                    case 0x4: o += snprintf(line + o, sizeof(line) - o, "XYZF2=%.2f,%.2f,%u,f%u%s ", (d->u[0] & 0xFFFF) / 16.0, (d->u[1] & 0xFFFF) / 16.0,
                                            (d->u[2] >> 4) & 0xFFFFFFu, (d->u[3] >> 4) & 0xFFu, (d->u[3] & 0x8000u) ? ",ADC" : ""); break;
                    case 0x5: o += snprintf(line + o, sizeof(line) - o, "XYZ2=%.2f,%.2f,%u%s ", (d->u[0] & 0xFFFF) / 16.0, (d->u[1] & 0xFFFF) / 16.0,
                                            d->u[2], (d->u[3] & 0x8000u) ? ",ADC" : ""); break;
                    case 0xA: o += snprintf(line + o, sizeof(line) - o, "FOG=%u ", (d->u[3] >> 4) & 0xFFu); break;
                    case 0xE: o += snprintf(line + o, sizeof(line) - o, "AD[%02X]=%08X%08X ", d->u[2] & 0xFFu, d->u[1], d->u[0]); break;
                    case 0xF: o += snprintf(line + o, sizeof(line) - o, "NOP "); break;
                    default:  o += snprintf(line + o, sizeof(line) - o, "R%X=%08X,%08X,%08X,%08X ", reg, d->u[0], d->u[1], d->u[2], d->u[3]); break;
                }
            }
            printf("%s\n", line);
        }
        if (eop) break;
    }
    fflush(stdout);
}

static Vu1Reg g_xg_linear[1024];

static void vu1_xgkick(uint32_t qw_addr) {
#if MOH_VU0
    (void)qw_addr; /* VU0 has no path to the GIF */
#else
    /* Feed exactly one GIF packet (up to EOP) from VU1 data memory; the address wraps at 1024 qw. */
    uint32_t pos = qw_addr & 0x3FFu;
    uint32_t len = vu1_gif_packet_len(pos);
    const Vu1Reg *src = &g_vu1.mem[pos];
    if (pos + len > 1024u) {
        uint32_t first = 1024u - pos;
        memcpy(g_xg_linear, &g_vu1.mem[pos], first * sizeof(Vu1Reg));
        memcpy(g_xg_linear + first, &g_vu1.mem[0], (len - first) * sizeof(Vu1Reg));
        src = g_xg_linear;
        g_st_ev[EV_XG_WRAP]++;
    }
    g_vu1.xgkick_count++;
    if (g_vu_trace_n && g_vu1_trace_armed) {
        if (g_vu_trace_base == 0) g_vu_trace_base = g_vu1.xgkick_count;
        uint64_t k = g_vu1.xgkick_count - g_vu_trace_base;
        if (k >= g_vu_trace_after && (k % g_vu_trace_every) == 0 && g_vu_trace_done < g_vu_trace_n) {
            g_vu_trace_done++;
            vu1_trace_packet(src, len, pos);
        }
    }
    gs_gif_feed_packet((const uint8_t *)src, len);
#endif
}

/* ---- Q / P units --------------------------------------------------------------------------- */

static inline void vu1_q_sync(void) {
    if (g_vu1.q_busy) {
        g_vu1.q = g_vu1.q_pending;
        g_vu1.q_busy = 0;
        /* D (bit5) / I (bit4) replace the previous D/I; sticky DS/IS accumulate */
        vu1_flags_patch_stat(~0x30u, g_vu1.q_stat);
        if (g_vu1.q_stat) vu1_flags_patch_stat(0xFFFu, g_vu1.q_stat << 6);
    }
}
static inline void vu1_p_sync(void) {
    if (g_vu1.p_busy) { g_vu1.p = g_vu1.p_pending; g_vu1.p_busy = 0; }
}
static inline void vu1_q_issue(float v, uint32_t lat, uint32_t stat) {
    vu1_q_sync(); /* (the stall analysis already waited for the previous divide) */
    g_vu1.q_pending = v;
    g_vu1.q_ready = g_vu1.cycle + lat;
    g_vu1.q_busy = 1;
    g_vu1.q_stat = stat;
}
static inline void vu1_p_issue(float v, uint32_t lat) {
    vu1_p_sync();
    g_vu1.p_pending = v;
    g_vu1.p_ready = g_vu1.cycle + lat;
    g_vu1.p_busy = 1;
}
/* PS2 FDIV: x/0 gives +-max float, not inf */
static inline float vu1_fdiv(float num, float den) {
    if (den == 0.0f) {
        uint32_t sign = (vu1_as_u(num) ^ vu1_as_u(den)) & 0x80000000u;
        return vu1_as_f(sign | 0x7F7FFFFFu);
    }
    float r = num / den;
    uint32_t u = vu1_as_u(r);
    if (((u >> 23) & 0xFFu) == 0xFFu) r = vu1_as_f((u & 0x80000000u) | 0x7F7FFFFFu);
    return r;
}

/* ---- upper ---------------------------------------------------------------------------------- */

static void vu1_exec_upper(uint32_t up) {
    uint32_t dest = (up >> 21) & 0xFu;
    uint32_t ft   = (up >> 16) & 0x1Fu;
    uint32_t fs   = (up >> 11) & 0x1Fu;
    uint32_t fd   = (up >> 6)  & 0x1Fu;
    uint32_t fn   = up & 0x3Fu;
    int special2  = fn >= 0x3Cu;
    uint32_t op   = special2 ? fd * 4u + (fn & 3u) : fn;

    if (g_vu_stats) g_st_up[special2 ? 64 + op : fn] += 1;

    __m128 a = _mm_loadu_ps(g_vu1.vf[fs].f);
    if (special2) {
        if (op >= 0x10u && op <= 0x17u) { /* ITOF0/4/12/15, FTOI0/4/12/15 */
            g_up_wb.kind = 3; g_up_wb.idx = ft; g_up_wb.dest = dest;
            _mm_storeu_ps(g_up_wb.val.f, op < 0x14u ? vuf_itof(a, op) : vuf_ftoi(a, op));
            return;
        }
        if (op == 0x1Du) { /* ABS */
            g_up_wb.kind = 3; g_up_wb.idx = ft; g_up_wb.dest = dest;
            _mm_storeu_ps(g_up_wb.val.f, _mm_and_ps(a, vuf_bits(0x7FFFFFFFu)));
            return;
        }
        if (op == 0x1Fu) { /* CLIP */
            g_up_wb.kind = 4;
            g_up_wb.clip = ((g_vu1.clip_int << 6) | vuf_clip(g_vu1.vf[fs].u, g_vu1.vf[ft].u[3])) & 0xFFFFFFu;
            return;
        }
        if (op == 0x2Bu || op >= 0x2Fu) return; /* NOP / undefined */
    } else if (fn >= 0x30u) {
        return; /* undefined */
    }

    int kind = vuf_kind(op);
    __m128 b;
    switch (vuf_src(op)) {
        case VUF_SRC_BC: b = vuf_bits(g_vu1.vf[ft].u[op & 3u]); break;
        case VUF_SRC_Q:
            if (g_vu_stats && g_vu1.q_busy) g_st_ev[EV_QREAD_BUSY]++;
            b = _mm_set1_ps(g_vu1.q);
            break;
        case VUF_SRC_I:  b = _mm_set1_ps(g_vu1.i_reg); break;
        default:         b = _mm_loadu_ps(g_vu1.vf[ft].f); break;
    }
    __m128 r;
    __m128 acc = _mm_loadu_ps(g_vu1.acc.f);
    switch (kind) { /* one constant kind per call, so each case is a single operation */
        case VUF_ADD:  r = vuf_arith(VUF_ADD, a, b, acc, 0); break;
        case VUF_SUB:  r = vuf_arith(VUF_SUB, a, b, acc, 0); break;
        case VUF_MADD: r = vuf_arith(VUF_MADD, a, b, acc, 0); break;
        case VUF_MSUB: r = vuf_arith(VUF_MSUB, a, b, acc, 0); break;
        case VUF_MAX:  r = vuf_max(a, b); break;
        case VUF_MINI: r = vuf_mini(a, b); break;
        case VUF_MUL:  r = vuf_arith(VUF_MUL, a, b, acc, 0); break;
        default:       r = vuf_arith(VUF_OPM, a, b, acc, special2); dest &= 0xEu; break; /* OPMULA / OPMSUB: xyz only */
    }
    _mm_storeu_ps(g_up_wb.val.f, r);
    g_up_wb.dest = dest;
    if (special2) {
        g_up_wb.kind = 2; g_up_wb.mac = 1;
    } else {
        g_up_wb.kind = 1; g_up_wb.idx = fd;
        g_up_wb.mac = kind != VUF_MAX && kind != VUF_MINI; /* MAX/MINI do not touch the flags */
    }
}

/* ---- lower ---------------------------------------------------------------------------------- */

static inline int32_t sext11(uint32_t v) {
    v &= 0x7FFu;
    return (v & 0x400u) ? (int32_t)(v | 0xFFFFF800u) : (int32_t)v;
}

static inline int32_t sext5(uint32_t v) {
    v &= 0x1Fu;
    return (v & 0x10u) ? (int32_t)(v | 0xFFFFFFE0u) : (int32_t)v;
}

/* Record the pre-write value of an integer register for the branch-after-IALU quirk. */
static inline void vu1_backup_vi(uint32_t reg) {
    reg &= 15u;
    if (g_vu1.vi_bak_cycles && g_vu1.vi_bak_reg == reg) { g_vu1.vi_bak_cycles = 2; return; }
    g_vu1.vi_bak_cycles = 2;
    g_vu1.vi_bak_reg = reg;
    g_vu1.vi_bak_val = g_vu1.vi[reg];
}

/* Value of VI[reg] as seen by a conditional branch. */
static inline uint16_t vu1_branch_vi(uint32_t reg) {
    reg &= 15u;
    if (g_vu1.vi_bak_cycles && g_vu1.vi_bak_reg == reg && reg != 0) {
        if (g_vu_stats) {
            g_st_ev[EV_VIBAK]++;
            if (g_vu1.vi_bak_val != g_vu1.vi[reg]) g_st_ev[EV_VIBAK_DIFF]++;
        }
        return g_vu1.vi_bak_val;
    }
    return g_vu1.vi[reg];
}

static inline void vu1_vf_written(uint32_t reg, uint32_t dest) {
    uint64_t rdy = g_vu1.cycle + 4u;
    for (int i = 0; i < 4; i++) if (dest & (8u >> i)) g_vu1.vf_ready[reg][i] = rdy;
}

static inline uint32_t vu1_fsimm12(uint32_t lo) { return ((lo >> 10) & 0x800u) | (lo & 0x7FFu); }

/* VF register a lower instruction writes (0 = none). */
static uint32_t vu1_lower_vf_write(uint32_t lo) {
    uint32_t ft = (lo >> 16) & 0x1Fu;
    if (!(lo & 0x80000000u)) return ((lo >> 25) & 0x7Fu) == 0x00 ? ft : 0u; /* LQ */
    if (((lo >> 25) & 0x7Fu) != 0x40 || (lo & 0x3Fu) < 0x3C) return 0;
    switch (((lo >> 6) & 0x1Fu) * 4u + (lo & 3u)) {
        case 0x30: case 0x31: case 0x34: case 0x36: case 0x3D: case 0x40: case 0x41: case 0x64: return ft;
        default: return 0;
    }
}

/* VF register an upper instruction writes (0 = none). */
static uint32_t vu1_upper_vf_write(uint32_t up) {
    uint32_t fn = up & 0x3Fu;
    if (fn < 0x30u) return (up >> 6) & 0x1Fu;
    if (fn < 0x3Cu) return 0;
    uint32_t op = ((up >> 6) & 0x1Fu) * 4u + (fn & 3u);
    return ((op >= 0x10u && op <= 0x17u) || op == 0x1Du) ? (up >> 16) & 0x1Fu : 0u; /* ITOF/FTOI/ABS */
}

/* Returns 1 if a branch is taken (target in *branch_pc). link = value BAL/JALR store. */
static int vu1_exec_lower(uint32_t lo, uint32_t cur_pc, uint32_t link, uint32_t *branch_pc) {
    uint32_t op   = (lo >> 25) & 0x7Fu;
    uint32_t dest = (lo >> 21) & 0xFu;
    uint32_t ft   = (lo >> 16) & 0x1Fu;
    uint32_t fs   = (lo >> 11) & 0x1Fu;
    uint32_t fd   = (lo >> 6)  & 0x1Fu;
    uint32_t fn   = lo & 0x3Fu;

    if (lo & 0x80000000u) {
        /* Group 1 (bit 31 = 1) */
        if (op == 0x40) { /* Group 1 special */
            if (g_vu_stats) g_st_lo[fn < 0x3C ? 0x80 + fn : 0x100 + ((lo >> 6) & 0x1Fu) * 4u + (fn & 3u)]++;
            if (fn == 0x30) { /* IADD */
                vu1_backup_vi(fd);
                g_vu1.vi[fd & 15] = (uint16_t)(g_vu1.vi[fs & 15] + g_vu1.vi[ft & 15]);
            } else if (fn == 0x31) { /* ISUB */
                vu1_backup_vi(fd);
                g_vu1.vi[fd & 15] = (uint16_t)(g_vu1.vi[fs & 15] - g_vu1.vi[ft & 15]);
            } else if (fn == 0x32) { /* IADDI */
                vu1_backup_vi(ft);
                g_vu1.vi[ft & 15] = (uint16_t)((int32_t)g_vu1.vi[fs & 15] + sext5(fd));
            } else if (fn == 0x34) { /* IAND */
                vu1_backup_vi(fd);
                g_vu1.vi[fd & 15] = g_vu1.vi[fs & 15] & g_vu1.vi[ft & 15];
            } else if (fn == 0x35) { /* IOR */
                vu1_backup_vi(fd);
                g_vu1.vi[fd & 15] = g_vu1.vi[fs & 15] | g_vu1.vi[ft & 15];
            } else if (fn >= 0x3C) {
                uint32_t op2 = ((lo >> 6) & 0x1Fu) * 4u + (fn & 3u);
                uint32_t fsf = (lo >> 21) & 3u;
                uint32_t ftf = (lo >> 23) & 3u;
                switch (op2) {
                    case 0x30: /* MOVE */
                        if (ft != 0) { vu1_copy(&g_vu1.vf[ft], g_vu1.vf[fs].f, dest); vu1_vf_written(ft, dest); }
                        break;
                    case 0x31: /* MR32 */
                        if (ft != 0) {
                            uint32_t tmp[4] = { g_vu1.vf[fs].u[1], g_vu1.vf[fs].u[2], g_vu1.vf[fs].u[3], g_vu1.vf[fs].u[0] };
                            for (int i = 0; i < 4; i++) if (dest & (8u >> i)) g_vu1.vf[ft].u[i] = tmp[i];
                            vu1_vf_written(ft, dest);
                        }
                        break;
                    case 0x34: { /* LQI */
                        uint32_t addr = g_vu1.vi[fs & 15] & VU_QW_MASK;
                        if (ft != 0) { vu1_copy(&g_vu1.vf[ft], VU_MEM(addr).f, dest); vu1_vf_written(ft, dest); }
                        vu1_backup_vi(fs);
                        g_vu1.vi[fs & 15]++;
                        break;
                    }
                    case 0x35: { /* SQI */
                        uint32_t addr = g_vu1.vi[ft & 15] & VU_QW_MASK;
                        vu1_copy(&VU_MEM(addr), g_vu1.vf[fs].f, dest);
                        vu1_backup_vi(ft);
                        g_vu1.vi[ft & 15]++;
                        break;
                    }
                    case 0x36: { /* LQD */
                        vu1_backup_vi(fs);
                        g_vu1.vi[fs & 15]--;
                        if ((fs & 15) == 0) g_vu1.vi[0] = 0;
                        uint32_t addr = g_vu1.vi[fs & 15] & VU_QW_MASK;
                        if (ft != 0) { vu1_copy(&g_vu1.vf[ft], VU_MEM(addr).f, dest); vu1_vf_written(ft, dest); }
                        break;
                    }
                    case 0x37: { /* SQD */
                        vu1_backup_vi(ft);
                        g_vu1.vi[ft & 15]--;
                        if ((ft & 15) == 0) g_vu1.vi[0] = 0;
                        uint32_t addr = g_vu1.vi[ft & 15] & VU_QW_MASK;
                        vu1_copy(&VU_MEM(addr), g_vu1.vf[fs].f, dest);
                        break;
                    }
                    case 0x38: { /* DIV */
                        uint32_t st, q = vuf_div(g_vu1.vf[fs].u[fsf], g_vu1.vf[ft].u[ftf], &st);
                        vu1_q_issue(vu1_as_f(q), 7, st);
                        break;
                    }
                    case 0x39: { /* SQRT: I flag for any negative operand, -0 included (PCSX2) */
                        uint32_t st, q = vuf_sqrt(g_vu1.vf[ft].u[ftf], &st);
                        vu1_q_issue(vu1_as_f(q), 7, st);
                        break;
                    }
                    case 0x3A: { /* RSQRT: x/0 -> sign(x)*max; I for negative, D for x!=0 over 0 */
                        uint32_t st, q = vuf_rsqrt(g_vu1.vf[fs].u[fsf], g_vu1.vf[ft].u[ftf], &st);
                        vu1_q_issue(vu1_as_f(q), 13, st);
                        break;
                    }
                    case 0x3B: /* WAITQ (stall analysis already waited) */
                        vu1_q_sync();
                        break;
                    case 0x3C: /* MTIR */
                        vu1_backup_vi(ft);
                        g_vu1.vi[ft & 15] = (uint16_t)(g_vu1.vf[fs].u[fsf] & 0xFFFFu);
                        break;
                    case 0x3D: /* MFIR */
                        if (ft != 0) {
                            int32_t sx = (int16_t)g_vu1.vi[fs & 15];
                            for (int i = 0; i < 4; i++) if (dest & (8u >> i)) g_vu1.vf[ft].s[i] = sx;
                            vu1_vf_written(ft, dest);
                        }
                        break;
                    case 0x3E: { /* ILWR: last enabled lane (w > z > y > x) wins */
                        uint32_t addr = g_vu1.vi[fs & 15] & VU_QW_MASK;
                        int lane = (dest & 1) ? 3 : (dest & 2) ? 2 : (dest & 4) ? 1 : 0;
                        if (dest) g_vu1.vi[ft & 15] = (uint16_t)(VU_MEM(addr).u[lane] & 0xFFFFu);
                        g_vu1.vi_ready[ft & 15] = g_vu1.cycle + 4u;
                        break;
                    }
                    case 0x3F: { /* ISWR */
                        uint32_t addr = g_vu1.vi[fs & 15] & VU_QW_MASK;
                        for (int i = 0; i < 4; i++) if (dest & (8u >> i)) VU_MEM(addr).u[i] = g_vu1.vi[ft & 15];
                        break;
                    }
                    case 0x40: { /* RNEXT */
                        uint32_t x = (g_vu1.r_reg >> 4) & 1u;
                        uint32_t y = (g_vu1.r_reg >> 22) & 1u;
                        g_vu1.r_reg = 0x3F800000u | (((g_vu1.r_reg << 1) ^ (x ^ y)) & 0x007FFFFFu);
                        if (ft != 0) { for (int i = 0; i < 4; i++) if (dest & (8u >> i)) g_vu1.vf[ft].u[i] = g_vu1.r_reg; vu1_vf_written(ft, dest); }
                        break;
                    }
                    case 0x41: /* RGET */
                        if (ft != 0) { for (int i = 0; i < 4; i++) if (dest & (8u >> i)) g_vu1.vf[ft].u[i] = g_vu1.r_reg; vu1_vf_written(ft, dest); }
                        break;
                    case 0x42: /* RINIT */
                        g_vu1.r_reg = 0x3F800000u | (g_vu1.vf[fs].u[fsf] & 0x007FFFFFu);
                        break;
                    case 0x43: /* RXOR */
                        g_vu1.r_reg = 0x3F800000u | ((g_vu1.r_reg ^ g_vu1.vf[fs].u[fsf]) & 0x007FFFFFu);
                        break;
                    case 0x64: /* MFP */
                        if (ft != 0) { for (int i = 0; i < 4; i++) if (dest & (8u >> i)) g_vu1.vf[ft].f[i] = g_vu1.p; vu1_vf_written(ft, dest); }
                        break;
                    case 0x68: /* XTOP */
                        g_vu1.vi[ft & 15] = (uint16_t)(g_vu1.top & 0x3FFu);
                        break;
                    case 0x69: /* XITOP */
                        g_vu1.vi[ft & 15] = (uint16_t)(g_vu1.itop & 0x3FFu);
                        break;
                    case 0x6C: /* XGKICK */
                        vu1_xgkick(g_vu1.vi[fs & 15]);
                        break;
                    case 0x70: /* ESADD */
                        vu1_p_issue(g_vu1.vf[fs].f[0]*g_vu1.vf[fs].f[0] + g_vu1.vf[fs].f[1]*g_vu1.vf[fs].f[1] + g_vu1.vf[fs].f[2]*g_vu1.vf[fs].f[2], 11);
                        break;
                    case 0x71: /* ERSADD */ {
                        float s = g_vu1.vf[fs].f[0]*g_vu1.vf[fs].f[0] + g_vu1.vf[fs].f[1]*g_vu1.vf[fs].f[1] + g_vu1.vf[fs].f[2]*g_vu1.vf[fs].f[2];
                        vu1_p_issue(vu1_fdiv(1.0f, s), 18);
                        break;
                    }
                    case 0x72: /* ELENG */
                        vu1_p_issue(sqrtf(g_vu1.vf[fs].f[0]*g_vu1.vf[fs].f[0] + g_vu1.vf[fs].f[1]*g_vu1.vf[fs].f[1] + g_vu1.vf[fs].f[2]*g_vu1.vf[fs].f[2]), 18);
                        break;
                    case 0x73: /* ERLENG */ {
                        float l = sqrtf(g_vu1.vf[fs].f[0]*g_vu1.vf[fs].f[0] + g_vu1.vf[fs].f[1]*g_vu1.vf[fs].f[1] + g_vu1.vf[fs].f[2]*g_vu1.vf[fs].f[2]);
                        vu1_p_issue(vu1_fdiv(1.0f, l), 24);
                        break;
                    }
                    case 0x76: /* ERCPR */
                        vu1_p_issue(vu1_fdiv(1.0f, g_vu1.vf[fs].f[fsf]), 12);
                        break;
                    case 0x78: /* ESQRT */
                        vu1_p_issue(sqrtf(fabsf(g_vu1.vf[fs].f[fsf])), 12);
                        break;
                    case 0x79: /* ERSQRT */ {
                        float v = fabsf(g_vu1.vf[fs].f[fsf]);
                        vu1_p_issue(vu1_fdiv(1.0f, sqrtf(v)), 18);
                        break;
                    }
                    case 0x7A: /* ESIN */
                        vu1_p_issue(sinf(g_vu1.vf[fs].f[fsf]), 29);
                        break;
                    case 0x7D: /* EATAN */
                        vu1_p_issue(atanf(g_vu1.vf[fs].f[fsf]), 54);
                        break;
                    case 0x74: /* EATANxy */
                        vu1_p_issue(atan2f(g_vu1.vf[fs].f[1], g_vu1.vf[fs].f[0]), 54);
                        break;
                    case 0x75: /* EATANxz */
                        vu1_p_issue(atan2f(g_vu1.vf[fs].f[2], g_vu1.vf[fs].f[0]), 54);
                        break;
                    case 0x7E: /* EEXP */
                        vu1_p_issue(expf(-g_vu1.vf[fs].f[fsf]), 44);
                        break;
                    case 0x7C: /* ESUM */
                        vu1_p_issue(g_vu1.vf[fs].f[0] + g_vu1.vf[fs].f[1] + g_vu1.vf[fs].f[2] + g_vu1.vf[fs].f[3], 12);
                        break;
                    case 0x7B: /* WAITP */
                        vu1_p_sync();
                        break;
                    default:
                        break;
                }
            }
        }
        return 0;
    }

    if (g_vu_stats) g_st_lo[op]++;
    /* Group 2 (bit 31 = 0) */
    switch (op) {
        case 0x00: { /* LQ */
            uint32_t addr = (uint32_t)((int32_t)g_vu1.vi[fs & 15] + sext11(lo)) & VU_QW_MASK;
            if (ft != 0) { vu1_copy(&g_vu1.vf[ft], VU_MEM(addr).f, dest); vu1_vf_written(ft, dest); }
            break;
        }
        case 0x01: { /* SQ */
            uint32_t addr = (uint32_t)((int32_t)g_vu1.vi[ft & 15] + sext11(lo)) & VU_QW_MASK;
            vu1_copy(&VU_MEM(addr), g_vu1.vf[fs].f, dest);
            break;
        }
        case 0x04: { /* ILW: last enabled lane (w > z > y > x) wins */
            uint32_t addr = (uint32_t)((int32_t)g_vu1.vi[fs & 15] + sext11(lo)) & VU_QW_MASK;
            int lane = (dest & 1) ? 3 : (dest & 2) ? 2 : (dest & 4) ? 1 : 0;
            if (dest) g_vu1.vi[ft & 15] = (uint16_t)(VU_MEM(addr).u[lane] & 0xFFFFu);
            g_vu1.vi_ready[ft & 15] = g_vu1.cycle + 4u;
            break;
        }
        case 0x05: { /* ISW */
            uint32_t addr = (uint32_t)((int32_t)g_vu1.vi[fs & 15] + sext11(lo)) & VU_QW_MASK;
            for (int i = 0; i < 4; i++) if (dest & (8u >> i)) VU_MEM(addr).u[i] = g_vu1.vi[ft & 15];
            break;
        }
        case 0x08: { /* IADDIU: imm15 = bits 21..24 : 0..10 */
            uint32_t imm = (lo & 0x7FFu) | ((lo & 0x01E00000u) >> 10);
            vu1_backup_vi(ft);
            g_vu1.vi[ft & 15] = (uint16_t)(g_vu1.vi[fs & 15] + imm);
            break;
        }
        case 0x09: { /* ISUBIU */
            uint32_t imm = (lo & 0x7FFu) | ((lo & 0x01E00000u) >> 10);
            vu1_backup_vi(ft);
            g_vu1.vi[ft & 15] = (uint16_t)(g_vu1.vi[fs & 15] - imm);
            break;
        }
        case 0x10: /* FCEQ */
            g_st_ev[EV_FLAGREAD]++;
            g_vu1.vi[1] = ((g_vu1.clip_flags & 0xFFFFFFu) == (lo & 0xFFFFFFu)) ? 1 : 0;
            break;
        case 0x11: /* FCSET: goes through the FMAC pipe, visible 4 cycles later (PCSX2 _vuRegsFCSET) */
            g_vu1.clip_int = lo & 0xFFFFFFu;
            vu1_flags_push();
            break;
        case 0x12: /* FCAND */
            g_st_ev[EV_FLAGREAD]++;
            if (g_vu_stats && (((g_vu1.clip_flags & lo & 0xFFFFFFu) != 0) != ((g_vu1.clip_int & lo & 0xFFFFFFu) != 0))) g_st_ev[EV_FLAG_STALE]++;
            g_vu1.vi[1] = ((g_vu1.clip_flags & (lo & 0xFFFFFFu)) != 0) ? 1 : 0;
            break;
        case 0x13: /* FCOR */
            g_st_ev[EV_FLAGREAD]++;
            g_vu1.vi[1] = (((g_vu1.clip_flags | (lo & 0xFFFFFFu)) & 0xFFFFFFu) == 0xFFFFFFu) ? 1 : 0;
            break;
        case 0x14: /* FSEQ */
            g_st_ev[EV_FLAGREAD]++;
            g_vu1.vi[ft & 15] = ((g_vu1.status_flags & 0xFFFu) == vu1_fsimm12(lo)) ? 1 : 0;
            break;
        case 0x15: /* FSSET: sticky bits 6..11, through the FMAC pipe like FCSET */
            g_vu1.stat_int = (g_vu1.stat_int & 0x3Fu) | (vu1_fsimm12(lo) & 0xFC0u);
            vu1_flags_push();
            break;
        case 0x16: /* FSAND */
            g_st_ev[EV_FLAGREAD]++;
            g_vu1.vi[ft & 15] = (uint16_t)(g_vu1.status_flags & vu1_fsimm12(lo));
            break;
        case 0x17: /* FSOR */
            g_st_ev[EV_FLAGREAD]++;
            g_vu1.vi[ft & 15] = (uint16_t)((g_vu1.status_flags & 0xFFFu) | vu1_fsimm12(lo));
            break;
        case 0x18: /* FMEQ */
            g_st_ev[EV_FLAGREAD]++;
            g_vu1.vi[ft & 15] = ((g_vu1.mac_flags & 0xFFFFu) == g_vu1.vi[fs & 15]) ? 1 : 0;
            break;
        case 0x1A: /* FMAND */
            g_st_ev[EV_FLAGREAD]++;
            if (g_vu_stats && ((g_vu1.mac_flags & g_vu1.vi[fs & 15]) != (g_vu1.mac_int & g_vu1.vi[fs & 15]))) g_st_ev[EV_FLAG_STALE]++;
            g_vu1.vi[ft & 15] = (uint16_t)(g_vu1.mac_flags & g_vu1.vi[fs & 15]);
            break;
        case 0x1B: /* FMOR */
            g_st_ev[EV_FLAGREAD]++;
            g_vu1.vi[ft & 15] = (uint16_t)((g_vu1.mac_flags & 0xFFFFu) | g_vu1.vi[fs & 15]);
            break;
        case 0x1C: /* FCGET */
            g_st_ev[EV_FLAGREAD]++;
            g_vu1.vi[ft & 15] = (uint16_t)(g_vu1.clip_flags & 0xFFFu);
            break;
        case 0x20: /* B */
            *branch_pc = (uint32_t)((int32_t)(cur_pc + 1) + sext11(lo)) & VU_PC_MASK;
            return 1;
        case 0x21: /* BAL */
            g_vu1.vi[ft & 15] = (uint16_t)(link & VU_PC_MASK);
            *branch_pc = (uint32_t)((int32_t)(cur_pc + 1) + sext11(lo)) & VU_PC_MASK;
            return 1;
        case 0x24: /* JR */
            *branch_pc = g_vu1.vi[fs & 15] & VU_PC_MASK;
            return 1;
        case 0x25: /* JALR */
            *branch_pc = g_vu1.vi[fs & 15] & VU_PC_MASK;
            g_vu1.vi[ft & 15] = (uint16_t)(link & VU_PC_MASK);
            return 1;
        case 0x28: /* IBEQ */
            if (vu1_branch_vi(fs) == vu1_branch_vi(ft)) {
                *branch_pc = (uint32_t)((int32_t)(cur_pc + 1) + sext11(lo)) & VU_PC_MASK;
                return 1;
            }
            break;
        case 0x29: /* IBNE */
            if (vu1_branch_vi(fs) != vu1_branch_vi(ft)) {
                *branch_pc = (uint32_t)((int32_t)(cur_pc + 1) + sext11(lo)) & VU_PC_MASK;
                return 1;
            }
            break;
        case 0x2C: /* IBLTZ */
            if ((int16_t)vu1_branch_vi(fs) < 0) {
                *branch_pc = (uint32_t)((int32_t)(cur_pc + 1) + sext11(lo)) & VU_PC_MASK;
                return 1;
            }
            break;
        case 0x2D: /* IBGTZ */
            if ((int16_t)vu1_branch_vi(fs) > 0) {
                *branch_pc = (uint32_t)((int32_t)(cur_pc + 1) + sext11(lo)) & VU_PC_MASK;
                return 1;
            }
            break;
        case 0x2E: /* IBLEZ */
            if ((int16_t)vu1_branch_vi(fs) <= 0) {
                *branch_pc = (uint32_t)((int32_t)(cur_pc + 1) + sext11(lo)) & VU_PC_MASK;
                return 1;
            }
            break;
        case 0x2F: /* IBGEZ */
            if ((int16_t)vu1_branch_vi(fs) >= 0) {
                *branch_pc = (uint32_t)((int32_t)(cur_pc + 1) + sext11(lo)) & VU_PC_MASK;
                return 1;
            }
            break;
        default:
            break;
    }
    return 0;
}

/* ---- main loop ------------------------------------------------------------------------------ */

static void vu1_flush_all(void) {
    if (g_vu1.q_busy) { if (g_vu1.cycle < g_vu1.q_ready) g_vu1.cycle = g_vu1.q_ready; vu1_q_sync(); }
    if (g_vu1.p_busy) { if (g_vu1.cycle < g_vu1.p_ready) g_vu1.cycle = g_vu1.p_ready; vu1_p_sync(); }
    g_vu1.cycle += 4u; /* all FMAC/load results have landed */
    vu1_flags_flush(1);
    g_vu1.vi_bak_cycles = 0;
}

void vu1_run(uint32_t start_pc, int is_continue) {
    if (!g_vu_dbg_init) { /* vu1_init() is not called by the runtime: set power-on values once */
        vu1_dbg_init();
        g_vu1.vf[0].f[3] = 1.0f;
        if (!MOH_VU0) g_vu1.r_reg = 0x3F800000u; /* VU0: R was just loaded from g_vu0_ctl */
    }
    if (!is_continue) g_vu1.pc = start_pc & VU_PC_MASK;
    g_vu1.exec_count++;

    /* PS2 FPU semantics on the host: denormals are zero / flush to zero (rounding: g_vu_csr_rc) */
    unsigned int saved_csr = _mm_getcsr();
    _mm_setcsr((saved_csr & ~0x6000u) | g_vu_csr_rc | 0x8000u | 0x0040u);

    int      branch = 0;          /* 2 = taken this instruction, 1 = delay slot executing */
    uint32_t branch_pc = 0;
    int      take_delay = 0;      /* branch issued inside a delay slot */
    uint32_t delay_pc = 0;
    int      ebit = 0;

    for (uint32_t steps = 0; ; steps++) {
        if (steps >= (1u << 20)) { g_st_ev[EV_GUARD]++; break; }
        uint32_t pc = g_vu1.pc & VU_PC_MASK;
        uint32_t lo, up;
        memcpy(&lo, g_vu1.code + pc * 8u, 4);
        memcpy(&up, g_vu1.code + pc * 8u + 4u, 4);
        g_vu1.pc = (pc + 1u) & VU_PC_MASK; /* TPC */

        int i_bit = (int)((up >> 31) & 1u);
        if (up & 0x40000000u) ebit = 2;
        if (g_vu_stats && (up & 0x18000000u)) g_st_ev[EV_DTBIT]++; /* D/T: only act with FBRST DE/TE, ignored */

        /* Issue: one cycle, plus stalls for operands still in the FMAC / load pipeline */
        static Vu1Reads cache[VU_PC_MASK + 1u];
        Vu1Reads *rp = &cache[pc];
        uint64_t before = g_vu1.cycle;
        g_vu1.cycle++;
        {
            if (!g_reads_valid[pc]) {
                memset(rp, 0, sizeof(*rp));
                vu1_upper_reads(up, rp);
                if (!i_bit) {
                    uint32_t uvf = vu1_upper_vf_write(up);
                    vu1_lower_reads(lo, rp);
                    if (uvf != 0 && vu1_lower_vf_write(lo) == uvf) rp->drop_vf = (uint8_t)uvf;
                    rp->lower_nop = (lo & 0xFE0007FFu) == 0x8000033Cu && ((lo & 0x01E00000u) == 0 || (lo & 0x001F0000u) == 0);
                }
                g_reads_valid[pc] = 1;
            }
            uint64_t need = g_vu1.cycle;
            for (int k = 0; k < rp->nvf; k++)
                for (int l = 0; l < 4; l++) {
                    uint64_t t = (rp->vfm[k] & (8u >> l)) ? g_vu1.vf_ready[rp->vf[k]][l] : 0;
                    need = t > need ? t : need;
                }
            for (int k = 0; k < rp->nvi; k++)
                if (g_vu1.vi_ready[rp->vi[k]] > need) need = g_vu1.vi_ready[rp->vi[k]];
            if (rp->qwait && g_vu1.q_busy && g_vu1.q_ready > need) need = g_vu1.q_ready;
            if (rp->pwait && g_vu1.p_busy && g_vu1.p_ready > need) need = g_vu1.p_ready;
            if (need > g_vu1.cycle) {
                if (g_vu_stats) { g_st_ev[EV_STALLS]++; g_st_ev[EV_STALL_CYC] += need - g_vu1.cycle; }
                g_vu1.cycle = need;
            }
        }
        if (g_vu1.q_busy && g_vu1.cycle >= g_vu1.q_ready) vu1_q_sync();
        if (g_vu1.p_busy && g_vu1.cycle >= g_vu1.p_ready) vu1_p_sync();
        if (g_vu1.flag_cnt) vu1_flags_flush(0);
        {
            uint64_t el = g_vu1.cycle - before;
            g_vu1.vi_bak_cycles = (el >= g_vu1.vi_bak_cycles) ? 0u : g_vu1.vi_bak_cycles - (uint32_t)el;
        }

        vu1_exec_upper(up);

        if (i_bit) {
            g_vu1.i_reg = vu1_as_f(lo);
        } else if (!rp->lower_nop) {
            /* Upper and lower write the same VF: the lower VF write is dropped, other effects of
             * the lower instruction (LQI/LQD VI update) remain (PCSX2 microVU noWriteVF) */
            uint32_t uvf = rp->drop_vf;
            int nowrite = uvf != 0;
            Vu1Reg keep_vf;
            uint64_t keep_rdy[4];
            if (nowrite) {
                keep_vf = g_vu1.vf[uvf];
                memcpy(keep_rdy, g_vu1.vf_ready[uvf], sizeof(keep_rdy));
                if (g_vu_stats) g_st_ev[EV_LOWER_DISCARD]++;
            }
            uint32_t target = 0;
            /* BAL/JALR link = TPC + 1 (instruction after the delay slot); inside a delay slot it is
             * relative to the pending branch target */
            uint32_t link = (branch == 1) ? branch_pc + 1u : pc + 2u;
            if (vu1_exec_lower(lo, pc, link, &target)) {
                if (branch == 1) { /* branch in a delay slot: runs one instruction at the first target */
                    take_delay = 1;
                    delay_pc = target;
                    if (g_vu_stats) g_st_ev[EV_DSLOT_BR]++;
                } else {
                    branch = 2;
                    branch_pc = target;
                }
                if (g_vu_stats && ebit == 1) g_st_ev[EV_EBIT_BR]++;
            }
            if (nowrite) {
                g_vu1.vf[uvf] = keep_vf;
                memcpy(g_vu1.vf_ready[uvf], keep_rdy, sizeof(keep_rdy));
            }
        }
        vu1_commit_upper();
        vu1_enforce_zero();

        if (branch > 0) {
            if (branch == 1) {
                g_vu1.pc = branch_pc;
                if (take_delay) {
                    branch = 2;
                    branch_pc = delay_pc;
                    take_delay = 0;
                }
            }
            branch--;
        }
        if (ebit > 0) {
            if (ebit == 1) {
                if (branch > 0) g_vu1.pc = branch_pc; /* pending branch from the E-bit delay slot */
                break;
            }
            ebit--;
        }
    }

    vu1_flush_all();
    _mm_setcsr(saved_csr);

    if (g_vu_stats && (g_vu1.exec_count & 0xFFFFu) == 0) vu1_print_stats();
}
