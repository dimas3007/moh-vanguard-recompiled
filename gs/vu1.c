#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include "vu1.h"
#include "gs.h"

Vu1State g_vu1;

void vu1_init(void) {
    memset(&g_vu1, 0, sizeof(g_vu1));
    g_vu1.vf[0].f[0] = 0.0f;
    g_vu1.vf[0].f[1] = 0.0f;
    g_vu1.vf[0].f[2] = 0.0f;
    g_vu1.vf[0].f[3] = 1.0f;
    g_vu1.r_reg = 0x3F800000u;
    g_vu1.q = 1.0f;
}

void vu1_write_code(uint32_t byte_addr, const uint8_t *src, uint32_t bytes) {
    for (uint32_t i = 0; i < bytes; i++) {
        g_vu1.code[(byte_addr + i) & (VU1_CODE_SIZE - 1u)] = src[i];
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

static inline void vu1_enforce_zero(void) {
    g_vu1.vf[0].f[0] = 0.0f;
    g_vu1.vf[0].f[1] = 0.0f;
    g_vu1.vf[0].f[2] = 0.0f;
    g_vu1.vf[0].f[3] = 1.0f;
    g_vu1.vi[0] = 0;
}

static inline void vu1_update_mac(const float res[4], uint32_t dest) {
    uint32_t mac = 0;
    for (int i = 0; i < 4; i++) {
        if (dest & (8u >> i)) {
            if (res[i] == 0.0f) mac |= (1u << (3 - i));
            if (res[i] < 0.0f)  mac |= (1u << (7 - i));
        }
    }
    g_vu1.mac_flags = mac;
}

/* Upper result staged until the lower instruction of the same pair has read its operands:
 * both halves of a VU instruction pair see the register file as it was before the pair. */
typedef struct {
    int      kind;    /* 0 none, 1 vf (float lanes), 2 acc, 3 vf (raw lanes), 4 clip */
    uint32_t idx, dest;
    Vu1Reg   val;
    int      mac;     /* update MAC flags from val.f */
    uint32_t clip;
} Vu1UpperWb;
static Vu1UpperWb g_up_wb;

static void vu1_commit_upper(void) {
    Vu1UpperWb *w = &g_up_wb;
    if (w->kind == 1 || w->kind == 3) {
        if (w->idx != 0)
            for (int i = 0; i < 4; i++) if (w->dest & (8u >> i)) g_vu1.vf[w->idx].u[i] = w->val.u[i];
    } else if (w->kind == 2) {
        for (int i = 0; i < 4; i++) if (w->dest & (8u >> i)) g_vu1.acc.u[i] = w->val.u[i];
    } else if (w->kind == 4) {
        g_vu1.clip_flags = w->clip;
    }
    if (w->mac) vu1_update_mac(w->val.f, w->dest);
    w->kind = 0;
    w->mac = 0;
}

static inline int32_t vu1_ftoi_sat(float f) {
    if (f >= 2147483647.0f) return 0x7FFFFFFF;
    if (f <= -2147483648.0f) return (int32_t)0x80000000u;
    if (f != f) return 0;
    return (int32_t)f;
}

static void vu1_exec_upper(uint32_t up) {
    uint32_t dest = (up >> 21) & 0xFu;
    uint32_t ft   = (up >> 16) & 0x1Fu;
    uint32_t fs   = (up >> 11) & 0x1Fu;
    uint32_t fd   = (up >> 6)  & 0x1Fu;
    uint32_t fn   = up & 0x3Fu;

    float res[4] = {0, 0, 0, 0};
    int write_fd = 1;
    int write_acc = 0;

    if (fn <= 0x03) { /* ADDbc */
        float b = g_vu1.vf[ft].f[fn & 3];
        for (int i = 0; i < 4; i++) res[i] = g_vu1.vf[fs].f[i] + b;
    } else if (fn <= 0x07) { /* SUBbc */
        float b = g_vu1.vf[ft].f[fn & 3];
        for (int i = 0; i < 4; i++) res[i] = g_vu1.vf[fs].f[i] - b;
    } else if (fn <= 0x0B) { /* MADDbc */
        float b = g_vu1.vf[ft].f[fn & 3];
        for (int i = 0; i < 4; i++) res[i] = g_vu1.acc.f[i] + g_vu1.vf[fs].f[i] * b;
    } else if (fn <= 0x0F) { /* MSUBbc */
        float b = g_vu1.vf[ft].f[fn & 3];
        for (int i = 0; i < 4; i++) res[i] = g_vu1.acc.f[i] - g_vu1.vf[fs].f[i] * b;
    } else if (fn <= 0x13) { /* MAXbc */
        float b = g_vu1.vf[ft].f[fn & 3];
        for (int i = 0; i < 4; i++) res[i] = (g_vu1.vf[fs].f[i] >= b) ? g_vu1.vf[fs].f[i] : b;
    } else if (fn <= 0x17) { /* MINIbc */
        float b = g_vu1.vf[ft].f[fn & 3];
        for (int i = 0; i < 4; i++) res[i] = (g_vu1.vf[fs].f[i] <= b) ? g_vu1.vf[fs].f[i] : b;
    } else if (fn <= 0x1B) { /* MULbc */
        float b = g_vu1.vf[ft].f[fn & 3];
        for (int i = 0; i < 4; i++) res[i] = g_vu1.vf[fs].f[i] * b;
    } else if (fn == 0x1C) { /* MULq */
        for (int i = 0; i < 4; i++) res[i] = g_vu1.vf[fs].f[i] * g_vu1.q;
    } else if (fn == 0x1D) { /* MAXi */
        for (int i = 0; i < 4; i++) res[i] = (g_vu1.vf[fs].f[i] >= g_vu1.i_reg) ? g_vu1.vf[fs].f[i] : g_vu1.i_reg;
    } else if (fn == 0x1E) { /* MULi */
        for (int i = 0; i < 4; i++) res[i] = g_vu1.vf[fs].f[i] * g_vu1.i_reg;
    } else if (fn == 0x1F) { /* MINIi */
        for (int i = 0; i < 4; i++) res[i] = (g_vu1.vf[fs].f[i] <= g_vu1.i_reg) ? g_vu1.vf[fs].f[i] : g_vu1.i_reg;
    } else if (fn == 0x20) { /* ADDq */
        for (int i = 0; i < 4; i++) res[i] = g_vu1.vf[fs].f[i] + g_vu1.q;
    } else if (fn == 0x21) { /* MADDq */
        for (int i = 0; i < 4; i++) res[i] = g_vu1.acc.f[i] + g_vu1.vf[fs].f[i] * g_vu1.q;
    } else if (fn == 0x22) { /* ADDi */
        for (int i = 0; i < 4; i++) res[i] = g_vu1.vf[fs].f[i] + g_vu1.i_reg;
    } else if (fn == 0x23) { /* MADDi */
        for (int i = 0; i < 4; i++) res[i] = g_vu1.acc.f[i] + g_vu1.vf[fs].f[i] * g_vu1.i_reg;
    } else if (fn == 0x24) { /* SUBq */
        for (int i = 0; i < 4; i++) res[i] = g_vu1.vf[fs].f[i] - g_vu1.q;
    } else if (fn == 0x25) { /* MSUBq */
        for (int i = 0; i < 4; i++) res[i] = g_vu1.acc.f[i] - g_vu1.vf[fs].f[i] * g_vu1.q;
    } else if (fn == 0x26) { /* SUBi */
        for (int i = 0; i < 4; i++) res[i] = g_vu1.vf[fs].f[i] - g_vu1.i_reg;
    } else if (fn == 0x27) { /* MSUBi */
        for (int i = 0; i < 4; i++) res[i] = g_vu1.acc.f[i] - g_vu1.vf[fs].f[i] * g_vu1.i_reg;
    } else if (fn == 0x28) { /* ADD */
        for (int i = 0; i < 4; i++) res[i] = g_vu1.vf[fs].f[i] + g_vu1.vf[ft].f[i];
    } else if (fn == 0x29) { /* MADD */
        for (int i = 0; i < 4; i++) res[i] = g_vu1.acc.f[i] + g_vu1.vf[fs].f[i] * g_vu1.vf[ft].f[i];
    } else if (fn == 0x2A) { /* MUL */
        for (int i = 0; i < 4; i++) res[i] = g_vu1.vf[fs].f[i] * g_vu1.vf[ft].f[i];
    } else if (fn == 0x2B) { /* MAX */
        for (int i = 0; i < 4; i++) res[i] = (g_vu1.vf[fs].f[i] >= g_vu1.vf[ft].f[i]) ? g_vu1.vf[fs].f[i] : g_vu1.vf[ft].f[i];
    } else if (fn == 0x2C) { /* SUB */
        for (int i = 0; i < 4; i++) res[i] = g_vu1.vf[fs].f[i] - g_vu1.vf[ft].f[i];
    } else if (fn == 0x2D) { /* MSUB */
        for (int i = 0; i < 4; i++) res[i] = g_vu1.acc.f[i] - g_vu1.vf[fs].f[i] * g_vu1.vf[ft].f[i];
    } else if (fn == 0x2E) { /* OPMSUB */
        res[0] = g_vu1.acc.f[0] - g_vu1.vf[fs].f[1] * g_vu1.vf[ft].f[2];
        res[1] = g_vu1.acc.f[1] - g_vu1.vf[fs].f[2] * g_vu1.vf[ft].f[0];
        res[2] = g_vu1.acc.f[2] - g_vu1.vf[fs].f[0] * g_vu1.vf[ft].f[1];
        res[3] = g_vu1.vf[fd].f[3];
    } else if (fn == 0x2F) { /* MINI */
        for (int i = 0; i < 4; i++) res[i] = (g_vu1.vf[fs].f[i] <= g_vu1.vf[ft].f[i]) ? g_vu1.vf[fs].f[i] : g_vu1.vf[ft].f[i];
    } else if (fn >= 0x3C) { /* Special2 */
        uint32_t op2 = ((up >> 6) & 0x1Fu) * 4u + (fn & 3u);
        write_fd = 0;
        if (op2 <= 0x03) { /* ADDA.bc */
            float b = g_vu1.vf[ft].f[op2 & 3];
            for (int i = 0; i < 4; i++) res[i] = g_vu1.vf[fs].f[i] + b;
            write_acc = 1;
        } else if (op2 <= 0x07) { /* SUBA.bc */
            float b = g_vu1.vf[ft].f[op2 & 3];
            for (int i = 0; i < 4; i++) res[i] = g_vu1.vf[fs].f[i] - b;
            write_acc = 1;
        } else if (op2 <= 0x0B) { /* MADDA.bc */
            float b = g_vu1.vf[ft].f[op2 & 3];
            for (int i = 0; i < 4; i++) res[i] = g_vu1.acc.f[i] + g_vu1.vf[fs].f[i] * b;
            write_acc = 1;
        } else if (op2 <= 0x0F) { /* MSUBA.bc */
            float b = g_vu1.vf[ft].f[op2 & 3];
            for (int i = 0; i < 4; i++) res[i] = g_vu1.acc.f[i] - g_vu1.vf[fs].f[i] * b;
            write_acc = 1;
        } else if (op2 == 0x10) { /* ITOF0 */
            g_up_wb.kind = 3; g_up_wb.idx = ft; g_up_wb.dest = dest;
            for (int i = 0; i < 4; i++) g_up_wb.val.f[i] = (float)g_vu1.vf[fs].s[i];
            return;
        } else if (op2 == 0x11) { /* ITOF4 */
            g_up_wb.kind = 3; g_up_wb.idx = ft; g_up_wb.dest = dest;
            for (int i = 0; i < 4; i++) g_up_wb.val.f[i] = (float)g_vu1.vf[fs].s[i] * (1.0f / 16.0f);
            return;
        } else if (op2 == 0x12) { /* ITOF12 */
            g_up_wb.kind = 3; g_up_wb.idx = ft; g_up_wb.dest = dest;
            for (int i = 0; i < 4; i++) g_up_wb.val.f[i] = (float)g_vu1.vf[fs].s[i] * (1.0f / 4096.0f);
            return;
        } else if (op2 == 0x13) { /* ITOF15 */
            g_up_wb.kind = 3; g_up_wb.idx = ft; g_up_wb.dest = dest;
            for (int i = 0; i < 4; i++) g_up_wb.val.f[i] = (float)g_vu1.vf[fs].s[i] * (1.0f / 32768.0f);
            return;
        } else if (op2 == 0x14) { /* FTOI0 */
            g_up_wb.kind = 3; g_up_wb.idx = ft; g_up_wb.dest = dest;
            for (int i = 0; i < 4; i++) g_up_wb.val.s[i] = vu1_ftoi_sat(g_vu1.vf[fs].f[i]);
            return;
        } else if (op2 == 0x15) { /* FTOI4 */
            g_up_wb.kind = 3; g_up_wb.idx = ft; g_up_wb.dest = dest;
            for (int i = 0; i < 4; i++) g_up_wb.val.s[i] = vu1_ftoi_sat(g_vu1.vf[fs].f[i] * 16.0f);
            return;
        } else if (op2 == 0x16) { /* FTOI12 */
            g_up_wb.kind = 3; g_up_wb.idx = ft; g_up_wb.dest = dest;
            for (int i = 0; i < 4; i++) g_up_wb.val.s[i] = vu1_ftoi_sat(g_vu1.vf[fs].f[i] * 4096.0f);
            return;
        } else if (op2 == 0x17) { /* FTOI15 */
            g_up_wb.kind = 3; g_up_wb.idx = ft; g_up_wb.dest = dest;
            for (int i = 0; i < 4; i++) g_up_wb.val.s[i] = vu1_ftoi_sat(g_vu1.vf[fs].f[i] * 32768.0f);
            return;
        } else if (op2 >= 0x18 && op2 <= 0x1B) { /* MULA.bc */
            float b = g_vu1.vf[ft].f[op2 & 3];
            for (int i = 0; i < 4; i++) res[i] = g_vu1.vf[fs].f[i] * b;
            write_acc = 1;
        } else if (op2 == 0x1C) { /* MULAq */
            for (int i = 0; i < 4; i++) res[i] = g_vu1.vf[fs].f[i] * g_vu1.q;
            write_acc = 1;
        } else if (op2 == 0x1D) { /* ABS */
            g_up_wb.kind = 3; g_up_wb.idx = ft; g_up_wb.dest = dest;
            for (int i = 0; i < 4; i++) g_up_wb.val.f[i] = fabsf(g_vu1.vf[fs].f[i]);
            return;
        } else if (op2 == 0x1E) { /* MULAi */
            for (int i = 0; i < 4; i++) res[i] = g_vu1.vf[fs].f[i] * g_vu1.i_reg;
            write_acc = 1;
        } else if (op2 == 0x1F) { /* CLIP */
            float w = fabsf(g_vu1.vf[ft].f[3]);
            uint32_t c = 0;
            if (g_vu1.vf[fs].f[0] >  w) c |= 0x01u;
            if (g_vu1.vf[fs].f[0] < -w) c |= 0x02u;
            if (g_vu1.vf[fs].f[1] >  w) c |= 0x04u;
            if (g_vu1.vf[fs].f[1] < -w) c |= 0x08u;
            if (g_vu1.vf[fs].f[2] >  w) c |= 0x10u;
            if (g_vu1.vf[fs].f[2] < -w) c |= 0x20u;
            g_up_wb.kind = 4;
            g_up_wb.clip = ((g_vu1.clip_flags << 6) | c) & 0xFFFFFFu;
            return;
        } else if (op2 == 0x20) { /* ADDAq */
            for (int i = 0; i < 4; i++) res[i] = g_vu1.vf[fs].f[i] + g_vu1.q;
            write_acc = 1;
        } else if (op2 == 0x21) { /* MADDAq */
            for (int i = 0; i < 4; i++) res[i] = g_vu1.acc.f[i] + g_vu1.vf[fs].f[i] * g_vu1.q;
            write_acc = 1;
        } else if (op2 == 0x22) { /* ADDAi */
            for (int i = 0; i < 4; i++) res[i] = g_vu1.vf[fs].f[i] + g_vu1.i_reg;
            write_acc = 1;
        } else if (op2 == 0x23) { /* MADDAi */
            for (int i = 0; i < 4; i++) res[i] = g_vu1.acc.f[i] + g_vu1.vf[fs].f[i] * g_vu1.i_reg;
            write_acc = 1;
        } else if (op2 == 0x24) { /* SUBAq */
            for (int i = 0; i < 4; i++) res[i] = g_vu1.vf[fs].f[i] - g_vu1.q;
            write_acc = 1;
        } else if (op2 == 0x25) { /* MSUBAq */
            for (int i = 0; i < 4; i++) res[i] = g_vu1.acc.f[i] - g_vu1.vf[fs].f[i] * g_vu1.q;
            write_acc = 1;
        } else if (op2 == 0x26) { /* SUBAi */
            for (int i = 0; i < 4; i++) res[i] = g_vu1.vf[fs].f[i] - g_vu1.i_reg;
            write_acc = 1;
        } else if (op2 == 0x27) { /* MSUBAi */
            for (int i = 0; i < 4; i++) res[i] = g_vu1.acc.f[i] - g_vu1.vf[fs].f[i] * g_vu1.i_reg;
            write_acc = 1;
        } else if (op2 == 0x28) { /* ADDA */
            for (int i = 0; i < 4; i++) res[i] = g_vu1.vf[fs].f[i] + g_vu1.vf[ft].f[i];
            write_acc = 1;
        } else if (op2 == 0x29) { /* MADDA */
            for (int i = 0; i < 4; i++) res[i] = g_vu1.acc.f[i] + g_vu1.vf[fs].f[i] * g_vu1.vf[ft].f[i];
            write_acc = 1;
        } else if (op2 == 0x2A) { /* MULA */
            for (int i = 0; i < 4; i++) res[i] = g_vu1.vf[fs].f[i] * g_vu1.vf[ft].f[i];
            write_acc = 1;
        } else if (op2 == 0x2C) { /* SUBA */
            for (int i = 0; i < 4; i++) res[i] = g_vu1.vf[fs].f[i] - g_vu1.vf[ft].f[i];
            write_acc = 1;
        } else if (op2 == 0x2D) { /* MSUBA */
            for (int i = 0; i < 4; i++) res[i] = g_vu1.acc.f[i] - g_vu1.vf[fs].f[i] * g_vu1.vf[ft].f[i];
            write_acc = 1;
        } else if (op2 == 0x2E) { /* OPMULA */
            res[0] = g_vu1.vf[fs].f[1] * g_vu1.vf[ft].f[2];
            res[1] = g_vu1.vf[fs].f[2] * g_vu1.vf[ft].f[0];
            res[2] = g_vu1.vf[fs].f[0] * g_vu1.vf[ft].f[1];
            res[3] = g_vu1.acc.f[3];
            write_acc = 1;
        } else if (op2 == 0x2F) { /* NOP */
            return;
        }
    } else {
        write_fd = 0;
    }

    if (write_fd) {
        g_up_wb.kind = 1; g_up_wb.idx = fd; g_up_wb.dest = dest; g_up_wb.mac = 1;
        for (int i = 0; i < 4; i++) g_up_wb.val.f[i] = res[i];
    } else if (write_acc) {
        g_up_wb.kind = 2; g_up_wb.dest = dest; g_up_wb.mac = 1;
        for (int i = 0; i < 4; i++) g_up_wb.val.f[i] = res[i];
    }
}

static inline int32_t sext11(uint32_t v) {
    v &= 0x7FFu;
    return (v & 0x400u) ? (int32_t)(v | 0xFFFFF800u) : (int32_t)v;
}

static inline int32_t sext5(uint32_t v) {
    v &= 0x1Fu;
    return (v & 0x10u) ? (int32_t)(v | 0xFFFFFFE0u) : (int32_t)v;
}

static void vu1_xgkick(uint32_t qw_addr) {
    /* Feed GIF packets starting at VU1 data memory qw_addr until EOP=1 */
    uint32_t pos = qw_addr & 0x3FFu;
    uint32_t max_qwc = 1024u - pos;
    if (max_qwc == 0) return;
    g_vu1.xgkick_count++;
    gs_gif_feed_packet((const uint8_t *)&g_vu1.mem[pos], max_qwc);
}

static inline void vu1_q_sync(void) {
    if (g_vu1.q_busy) { g_vu1.q = g_vu1.q_pending; g_vu1.q_busy = 0; }
}
static inline void vu1_p_sync(void) {
    if (g_vu1.p_busy) { g_vu1.p = g_vu1.p_pending; g_vu1.p_busy = 0; }
}
static inline void vu1_q_issue(float v, uint32_t lat) {
    vu1_q_sync(); /* a second FDIV op stalls until the first one has written Q */
    g_vu1.q_pending = v;
    g_vu1.q_ready = g_vu1.cycle + lat;
    g_vu1.q_busy = 1;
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
    return num / den;
}

/* Returns 1 if branch taken (sets *next_pc), 0 otherwise */
static int vu1_exec_lower(uint32_t lo, uint32_t cur_pc, uint32_t *branch_pc) {
    uint32_t op   = (lo >> 25) & 0x7Fu;
    uint32_t dest = (lo >> 21) & 0xFu;
    uint32_t ft   = (lo >> 16) & 0x1Fu;
    uint32_t fs   = (lo >> 11) & 0x1Fu;
    uint32_t fd   = (lo >> 6)  & 0x1Fu;
    uint32_t fn   = lo & 0x3Fu;

    if (lo & 0x80000000u) {
        /* Group 1 (bit 31 = 1) */
        if (op == 0x40) { /* Group 1 special */
            if (fn == 0x30) { /* IADD */
                g_vu1.vi[fd & 15] = (uint16_t)(g_vu1.vi[fs & 15] + g_vu1.vi[ft & 15]);
            } else if (fn == 0x31) { /* ISUB */
                g_vu1.vi[fd & 15] = (uint16_t)(g_vu1.vi[fs & 15] - g_vu1.vi[ft & 15]);
            } else if (fn == 0x32) { /* IADDI */
                g_vu1.vi[ft & 15] = (uint16_t)((int32_t)g_vu1.vi[fs & 15] + sext5(fd));
            } else if (fn == 0x34) { /* IAND */
                g_vu1.vi[fd & 15] = g_vu1.vi[fs & 15] & g_vu1.vi[ft & 15];
            } else if (fn == 0x35) { /* IOR */
                g_vu1.vi[fd & 15] = g_vu1.vi[fs & 15] | g_vu1.vi[ft & 15];
            } else if (fn >= 0x3C) {
                uint32_t op2 = ((lo >> 6) & 0x1Fu) * 4u + (fn & 3u);
                switch (op2) {
                    case 0x30: /* MOVE */
                        if (ft != 0) for (int i = 0; i < 4; i++) if (dest & (8u >> i)) g_vu1.vf[ft].u[i] = g_vu1.vf[fs].u[i];
                        break;
                    case 0x31: /* MR32 */
                        if (ft != 0) {
                            uint32_t tmp[4] = { g_vu1.vf[fs].u[1], g_vu1.vf[fs].u[2], g_vu1.vf[fs].u[3], g_vu1.vf[fs].u[0] };
                            for (int i = 0; i < 4; i++) if (dest & (8u >> i)) g_vu1.vf[ft].u[i] = tmp[i];
                        }
                        break;
                    case 0x34: { /* LQI */
                        uint32_t addr = g_vu1.vi[fs & 15] & 0x3FFu;
                        if (ft != 0) for (int i = 0; i < 4; i++) if (dest & (8u >> i)) g_vu1.vf[ft].u[i] = g_vu1.mem[addr].u[i];
                        g_vu1.vi[fs & 15]++;
                        break;
                    }
                    case 0x35: { /* SQI */
                        uint32_t addr = g_vu1.vi[ft & 15] & 0x3FFu;
                        for (int i = 0; i < 4; i++) if (dest & (8u >> i)) g_vu1.mem[addr].u[i] = g_vu1.vf[fs].u[i];
                        g_vu1.vi[ft & 15]++;
                        break;
                    }
                    case 0x36: { /* LQD */
                        g_vu1.vi[fs & 15]--;
                        uint32_t addr = g_vu1.vi[fs & 15] & 0x3FFu;
                        if (ft != 0) for (int i = 0; i < 4; i++) if (dest & (8u >> i)) g_vu1.vf[ft].u[i] = g_vu1.mem[addr].u[i];
                        break;
                    }
                    case 0x37: { /* SQD */
                        g_vu1.vi[ft & 15]--;
                        uint32_t addr = g_vu1.vi[ft & 15] & 0x3FFu;
                        for (int i = 0; i < 4; i++) if (dest & (8u >> i)) g_vu1.mem[addr].u[i] = g_vu1.vf[fs].u[i];
                        break;
                    }
                    case 0x38: { /* DIV */
                        float num = g_vu1.vf[fs].f[(lo >> 21) & 3u];
                        float den = g_vu1.vf[ft].f[(lo >> 23) & 3u];
                        vu1_q_issue(vu1_fdiv(num, den), 7);
                        break;
                    }
                    case 0x39: { /* SQRT */
                        float v = fabsf(g_vu1.vf[ft].f[(lo >> 23) & 3u]);
                        vu1_q_issue(sqrtf(v), 7);
                        break;
                    }
                    case 0x3A: { /* RSQRT */
                        float num = g_vu1.vf[fs].f[(lo >> 21) & 3u];
                        float den = fabsf(g_vu1.vf[ft].f[(lo >> 23) & 3u]);
                        vu1_q_issue(vu1_fdiv(num, sqrtf(den)), 13);
                        break;
                    }
                    case 0x3B: /* WAITQ */
                        vu1_q_sync();
                        break;
                    case 0x3C: /* MTIR */
                        g_vu1.vi[ft & 15] = (uint16_t)(g_vu1.vf[fs].u[(lo >> 21) & 3u] & 0xFFFFu);
                        break;
                    case 0x3D: /* MFIR */
                        if (ft != 0) {
                            int32_t sx = (int16_t)g_vu1.vi[fs & 15];
                            for (int i = 0; i < 4; i++) if (dest & (8u >> i)) g_vu1.vf[ft].s[i] = sx;
                        }
                        break;
                    case 0x3E: { /* ILWR */
                        uint32_t addr = g_vu1.vi[fs & 15] & 0x3FFu;
                        int lane = (dest & 8) ? 0 : (dest & 4) ? 1 : (dest & 2) ? 2 : 3;
                        g_vu1.vi[ft & 15] = (uint16_t)(g_vu1.mem[addr].u[lane] & 0xFFFFu);
                        break;
                    }
                    case 0x3F: { /* ISWR */
                        uint32_t addr = g_vu1.vi[fs & 15] & 0x3FFu;
                        for (int i = 0; i < 4; i++) if (dest & (8u >> i)) g_vu1.mem[addr].u[i] = g_vu1.vi[ft & 15];
                        break;
                    }
                    case 0x40: { /* RNEXT */
                        uint32_t x = (g_vu1.r_reg >> 4) & 1u;
                        uint32_t y = (g_vu1.r_reg >> 22) & 1u;
                        g_vu1.r_reg = 0x3F800000u | (((g_vu1.r_reg << 1) ^ (x ^ y)) & 0x007FFFFFu);
                        if (ft != 0) for (int i = 0; i < 4; i++) if (dest & (8u >> i)) g_vu1.vf[ft].u[i] = g_vu1.r_reg;
                        break;
                    }
                    case 0x41: /* RGET */
                        if (ft != 0) for (int i = 0; i < 4; i++) if (dest & (8u >> i)) g_vu1.vf[ft].u[i] = g_vu1.r_reg;
                        break;
                    case 0x42: /* RINIT */
                        g_vu1.r_reg = 0x3F800000u | (g_vu1.vf[fs].u[(lo >> 21) & 3u] & 0x007FFFFFu);
                        break;
                    case 0x43: /* RXOR */
                        g_vu1.r_reg = 0x3F800000u | ((g_vu1.r_reg ^ g_vu1.vf[fs].u[(lo >> 21) & 3u]) & 0x007FFFFFu);
                        break;
                    case 0x64: /* MFP */
                        if (ft != 0) for (int i = 0; i < 4; i++) if (dest & (8u >> i)) g_vu1.vf[ft].f[i] = g_vu1.p;
                        break;
                    case 0x68: /* XTOP */
                        g_vu1.vi[ft & 15] = (uint16_t)g_vu1.top;
                        break;
                    case 0x69: /* XITOP */
                        g_vu1.vi[ft & 15] = (uint16_t)g_vu1.itop;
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
                        vu1_p_issue(vu1_fdiv(1.0f, g_vu1.vf[fs].f[(lo >> 21) & 3u]), 12);
                        break;
                    case 0x78: /* ESQRT */
                        vu1_p_issue(sqrtf(fabsf(g_vu1.vf[fs].f[(lo >> 21) & 3u])), 12);
                        break;
                    case 0x79: /* ERSQRT */ {
                        float v = fabsf(g_vu1.vf[fs].f[(lo >> 21) & 3u]);
                        vu1_p_issue(vu1_fdiv(1.0f, sqrtf(v)), 18);
                        break;
                    }
                    case 0x7A: /* ESIN */
                        vu1_p_issue(sinf(g_vu1.vf[fs].f[(lo >> 21) & 3u]), 29);
                        break;
                    case 0x7D: /* EATAN */
                        vu1_p_issue(atanf(g_vu1.vf[fs].f[(lo >> 21) & 3u]), 54);
                        break;
                    case 0x74: /* EATANxy */
                        vu1_p_issue(atan2f(g_vu1.vf[fs].f[1], g_vu1.vf[fs].f[0]), 54);
                        break;
                    case 0x75: /* EATANxz */
                        vu1_p_issue(atan2f(g_vu1.vf[fs].f[2], g_vu1.vf[fs].f[0]), 54);
                        break;
                    case 0x7E: /* EEXP */
                        vu1_p_issue(expf(-g_vu1.vf[fs].f[(lo >> 21) & 3u]), 44);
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

    /* Group 2 (bit 31 = 0) */
    switch (op) {
        case 0x00: { /* LQ */
            uint32_t addr = (uint32_t)((int32_t)g_vu1.vi[fs & 15] + sext11(lo)) & 0x3FFu;
            if (ft != 0) for (int i = 0; i < 4; i++) if (dest & (8u >> i)) g_vu1.vf[ft].u[i] = g_vu1.mem[addr].u[i];
            break;
        }
        case 0x01: { /* SQ */
            uint32_t addr = (uint32_t)((int32_t)g_vu1.vi[ft & 15] + sext11(lo)) & 0x3FFu;
            for (int i = 0; i < 4; i++) if (dest & (8u >> i)) g_vu1.mem[addr].u[i] = g_vu1.vf[fs].u[i];
            break;
        }
        case 0x04: { /* ILW */
            uint32_t addr = (uint32_t)((int32_t)g_vu1.vi[fs & 15] + sext11(lo)) & 0x3FFu;
            int lane = (dest & 8) ? 0 : (dest & 4) ? 1 : (dest & 2) ? 2 : 3;
            g_vu1.vi[ft & 15] = (uint16_t)(g_vu1.mem[addr].u[lane] & 0xFFFFu);
            break;
        }
        case 0x05: { /* ISW */
            uint32_t addr = (uint32_t)((int32_t)g_vu1.vi[fs & 15] + sext11(lo)) & 0x3FFu;
            for (int i = 0; i < 4; i++) if (dest & (8u >> i)) g_vu1.mem[addr].u[i] = g_vu1.vi[ft & 15];
            break;
        }
        case 0x08: { /* IADDIU */
            uint32_t imm = (lo & 0x7FFu) | ((lo & 0x01E00000u) >> 10);
            g_vu1.vi[ft & 15] = (uint16_t)(g_vu1.vi[fs & 15] + imm);
            break;
        }
        case 0x09: { /* ISUBIU */
            uint32_t imm = (lo & 0x7FFu) | ((lo & 0x01E00000u) >> 10);
            g_vu1.vi[ft & 15] = (uint16_t)(g_vu1.vi[fs & 15] - imm);
            break;
        }
        case 0x10: /* FCEQ */
            g_vu1.vi[1] = ((g_vu1.clip_flags & 0xFFFFFFu) == (lo & 0xFFFFFFu)) ? 1 : 0;
            break;
        case 0x11: /* FCSET */
            g_vu1.clip_flags = lo & 0xFFFFFFu;
            break;
        case 0x12: /* FCAND */
            g_vu1.vi[1] = ((g_vu1.clip_flags & (lo & 0xFFFFFFu)) != 0) ? 1 : 0;
            break;
        case 0x13: /* FCOR */
            g_vu1.vi[1] = (((g_vu1.clip_flags | (lo & 0xFFFFFFu)) & 0xFFFFFFu) == 0xFFFFFFu) ? 1 : 0;
            break;
        case 0x14: /* FSEQ */
            g_vu1.vi[ft & 15] = ((g_vu1.status_flags & 0xFFFu) == (lo & 0xFFFu)) ? 1 : 0;
            break;
        case 0x15: /* FSSET */
            g_vu1.status_flags = (g_vu1.status_flags & 0x3Fu) | (lo & 0xFC0u);
            break;
        case 0x16: /* FSAND */
            g_vu1.vi[ft & 15] = (uint16_t)(g_vu1.status_flags & (lo & 0xFFFu));
            break;
        case 0x17: /* FSOR */
            g_vu1.vi[ft & 15] = (uint16_t)(g_vu1.status_flags | (lo & 0xFFFu));
            break;
        case 0x18: /* FMEQ */
            g_vu1.vi[ft & 15] = ((g_vu1.mac_flags & 0xFFFFu) == g_vu1.vi[fs & 15]) ? 1 : 0;
            break;
        case 0x1A: /* FMAND */
            g_vu1.vi[ft & 15] = (uint16_t)(g_vu1.mac_flags & g_vu1.vi[fs & 15]);
            break;
        case 0x1B: /* FMOR */
            g_vu1.vi[ft & 15] = (uint16_t)(g_vu1.mac_flags | g_vu1.vi[fs & 15]);
            break;
        case 0x1C: /* FCGET */
            g_vu1.vi[ft & 15] = (uint16_t)(g_vu1.clip_flags & 0xFFFu);
            break;
        case 0x20: /* B */
            *branch_pc = (uint32_t)((int32_t)(cur_pc + 1) + sext11(lo)) & 0x7FFu;
            return 1;
        case 0x21: /* BAL */
            g_vu1.vi[ft & 15] = (uint16_t)((cur_pc + 2) & 0x7FFu);
            *branch_pc = (uint32_t)((int32_t)(cur_pc + 1) + sext11(lo)) & 0x7FFu;
            return 1;
        case 0x24: /* JR */
            *branch_pc = g_vu1.vi[fs & 15] & 0x7FFu;
            return 1;
        case 0x25: /* JALR */
            g_vu1.vi[ft & 15] = (uint16_t)((cur_pc + 2) & 0x7FFu);
            *branch_pc = g_vu1.vi[fs & 15] & 0x7FFu;
            return 1;
        case 0x28: /* IBEQ */
            if (g_vu1.vi[fs & 15] == g_vu1.vi[ft & 15]) {
                *branch_pc = (uint32_t)((int32_t)(cur_pc + 1) + sext11(lo)) & 0x7FFu;
                return 1;
            }
            break;
        case 0x29: /* IBNE */
            if (g_vu1.vi[fs & 15] != g_vu1.vi[ft & 15]) {
                *branch_pc = (uint32_t)((int32_t)(cur_pc + 1) + sext11(lo)) & 0x7FFu;
                return 1;
            }
            break;
        case 0x2C: /* IBLTZ */
            if ((int16_t)g_vu1.vi[fs & 15] < 0) {
                *branch_pc = (uint32_t)((int32_t)(cur_pc + 1) + sext11(lo)) & 0x7FFu;
                return 1;
            }
            break;
        case 0x2D: /* IBGTZ */
            if ((int16_t)g_vu1.vi[fs & 15] > 0) {
                *branch_pc = (uint32_t)((int32_t)(cur_pc + 1) + sext11(lo)) & 0x7FFu;
                return 1;
            }
            break;
        case 0x2E: /* IBLEZ */
            if ((int16_t)g_vu1.vi[fs & 15] <= 0) {
                *branch_pc = (uint32_t)((int32_t)(cur_pc + 1) + sext11(lo)) & 0x7FFu;
                return 1;
            }
            break;
        case 0x2F: /* IBGEZ */
            if ((int16_t)g_vu1.vi[fs & 15] >= 0) {
                *branch_pc = (uint32_t)((int32_t)(cur_pc + 1) + sext11(lo)) & 0x7FFu;
                return 1;
            }
            break;
        default:
            break;
    }
    return 0;
}

void vu1_run(uint32_t start_pc, int is_continue) {
    if (!is_continue) g_vu1.pc = start_pc & 0x7FFu;
    g_vu1.exec_count++;

    int branch_pending = 0;
    uint32_t branch_target = 0;
    int e_bit_delay = 0;

    for (uint32_t steps = 0; steps < 65536u; steps++) {
        uint32_t pc = g_vu1.pc & 0x7FFu;
        uint32_t lo, up;
        memcpy(&lo, g_vu1.code + pc * 8u, 4);
        memcpy(&up, g_vu1.code + pc * 8u + 4u, 4);

        int i_bit = (int)((up >> 31) & 1u);
        int e_bit = (int)((up >> 30) & 1u);

        g_vu1.cycle++;
        if (g_vu1.q_busy && g_vu1.cycle >= g_vu1.q_ready) vu1_q_sync();
        if (g_vu1.p_busy && g_vu1.cycle >= g_vu1.p_ready) vu1_p_sync();

        vu1_exec_upper(up);

        int took_branch = 0;
        uint32_t next_b = 0;
        if (i_bit) {
            g_vu1.i_reg = vu1_as_f(lo);
        } else {
            took_branch = vu1_exec_lower(lo, pc, &next_b);
        }
        vu1_commit_upper();
        vu1_enforce_zero();

        if (branch_pending) {
            g_vu1.pc = branch_target;
            branch_pending = 0;
        } else {
            g_vu1.pc = (pc + 1u) & 0x7FFu;
        }
        if (took_branch) {
            branch_pending = 1;
            branch_target = next_b;
        }

        if (e_bit_delay) {
            break;
        }
        if (e_bit) {
            e_bit_delay = 1; /* Execute 1 delay-slot instruction after E-bit */
        }
    }
}
