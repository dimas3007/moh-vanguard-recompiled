/* VU1 block JIT: microprograms -> x86-64 (AVX) code, bit-identical to the interpreter in gs/vu1.c.
 *
 * Why it can be static: nothing that decides the VU1's timing depends on data. Every run starts with
 * an empty pipeline, latencies are fixed (FMAC/load 4, FDIV 7/13, EFU 11..54), and the interpreter
 * does not model a busy GIF. So a block is compiled for one start address *and* one pipeline state
 * (St: cycles left for each VF lane, VI register, Q, P, flag snapshot). Stalls, the instruction at
 * which Q, P and each flag snapshot become visible, and the integer branch-delay quirk are all
 * resolved at compile time; a block ends with a direct jump to the next (address, state) block.
 *
 * Flags: a MAC flag value is kept as the FMAC result vector itself (lanes outside dest read 1.0),
 * and only turned into bits when an instruction reads it. Sticky status bits are three running
 * vectors: OR of the results (sign), unsigned max/min of the results shifted left (overflow/zero).
 *
 * Program memory is rewritten many times per frame. A context holds the blocks of one entry address
 * together with the instruction words they were compiled from, and is used again whenever those
 * words are back in memory, so each program is compiled once per address it is loaded at.
 *
 * Handed to the interpreter for the rest of the run: status flag instructions (FSSET/FSAND/FSEQ/
 * FSOR), branches in delay slots or next to an E bit, and runs that reach the runaway guard.
 *
 * MOH_VU_JIT=0       interpreter only
 * MOH_VU_JIT_CHECK=1 run everything on both and report differences
 * MOH_VU_JIT_STATS=1 print statistics every 65536 runs */
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <emmintrin.h>
#include <cpuid.h>
#include "vu1_int.h"
#include "gs.h"
#include "vu_fmac.h"

#define PCM         0x7FFu
#define CODE_BYTES  (48u << 20)
#define CODE_MARGIN (64u << 10)   /* one block never needs more */
#define MAX_INS     48
#define MAX_PUSH    (2 * MAX_INS + 12)

/* ---- pipeline state between blocks --------------------------------------------------------- */

/* Times are relative to the cycle of the last instruction: 1 = ready for the next one. */
typedef struct {
    uint8_t vf[32];            /* 2 bits per lane (x lowest): 0 = ready, else cycles left - 1 */
    uint8_t vi[16];            /* 0 = ready, else cycles left (2..4) */
    uint8_t q, p;              /* 0 = idle, else cycles until the result lands */
    uint8_t nmac, nclip;       /* flag snapshots in flight, oldest first */
    uint8_t mac[4], clip[4];   /* cycles left (1..4) */
    uint8_t bak, bak_reg;      /* 2 = the last instruction wrote VI bak_reg (old value in J.bak) */
} St;

typedef struct Block {
    struct Block *next; uint32_t pc; St st; uint8_t *code;
#ifdef VUJIT_PROFILE
    struct Block *all; uint64_t count; uint32_t pairs, bytes;
#endif
} Block;

#define CTX_HASH 256
typedef struct Ctx {
    struct Ctx *next;
    uint32_t checked_gen;                /* g_vu1_code_gen at which this context was last valid */
    uint32_t touched[64];                /* pairs the blocks depend on */
    int      nrange, ranges_ok;
    struct { uint16_t at, n; } range[1024];
    uint64_t code[2048];
    Block   *hash[CTX_HASH];
} Ctx;

enum { EX_LINK, EX_DYN, EX_END, EX_HANDOFF, EX_GUARD };
typedef struct { uint8_t kind; uint32_t pc; St st; Ctx *ctx; uint8_t *patch; void **table; uint8_t *stub; } Exit;

/* Data the generated code addresses through rbp */
typedef struct {
    __m128  one, sign, abs, fmax, nfmax, zero, two31, norm, scale_i[4], scale_f[4];
    __m128  mac_vis, mac_pend[8], mac_tmp[MAX_PUSH];
    uint32_t clip_pend[8], clip_tmp[MAX_PUSH];
    uint32_t q_stat, di, di_sticky, bak, cond;
    int32_t  steps;
    __m128  acc_or, acc_max, acc_min; /* sticky status accumulators (xmm13..15 while running) */
} JData;
static JData J __attribute__((aligned(64)));

static uint8_t *g_buf, *g_out, *g_out_end, *g_common_exit, *g_code_start;
static uint32_t (*g_enter)(const uint8_t *code);
static Ctx  *g_ctx[2048];
static Exit *g_ex; static uint32_t g_nex, g_capex;
static int g_on = -1, g_check, g_stats;
static uint64_t g_n_runs, g_n_blocks, g_n_pairs, g_n_ctx, g_n_handoff, g_n_flush, g_n_miss, g_n_interp, g_n_bad, g_n_steps;

/* Block arena: freed as a whole */
typedef struct Arena { struct Arena *next; size_t used; char data[1 << 20]; } Arena;
static Arena *g_arena;
static void *arena_alloc(size_t n) {
    n = (n + 15u) & ~(size_t)15u;
    if (!g_arena || g_arena->used + n > sizeof(g_arena->data)) {
        Arena *a = malloc(sizeof(Arena));
        if (!a) { fprintf(stderr, "[VUJIT] out of memory\n"); abort(); }
        a->next = g_arena; a->used = 0; g_arena = a;
    }
    void *p = g_arena->data + g_arena->used;
    g_arena->used += n;
    return p;
}

/* ---- x86-64 emitter -------------------------------------------------------------------------- */

enum { RAX, RCX, RDX, RBX, RSP, RBP, RSI, RDI, R8, R9, R10, R11, R12, R13, R14, R15 };
#define XS 13 /* sticky sign */
#define XH 14 /* sticky overflow */
#define XL 15 /* sticky zero */
typedef struct { int base, index; int32_t disp; } M;

/* rbx points into the VF array (vf0..vf15 in disp8 range), rbp to J */
#define RBX_OFF ((int32_t)offsetof(Vu1State, vf) + 128)
#define GM(field) ((M){ RBX, -1, (int32_t)offsetof(Vu1State, field) - RBX_OFF })
#define JM(field) ((M){ RBP, -1, (int32_t)offsetof(JData, field) - 128 })
static inline M madd(M m, int32_t d) { m.disp += d; return m; }

static inline void e8(uint32_t v) { *g_out++ = (uint8_t)v; }
static inline void e32(uint32_t v) { memcpy(g_out, &v, 4); g_out += 4; }
static inline void e64(uint64_t v) { memcpy(g_out, &v, 8); g_out += 8; }
static void modrm_m(int reg, M m) {
    int sib = m.index >= 0 || (m.base & 7) == RSP;
    int mod = (m.disp == 0 && (m.base & 7) != RBP) ? 0 : (m.disp >= -128 && m.disp <= 127) ? 1 : 2;
    e8((uint32_t)(mod << 6 | (reg & 7) << 3 | (sib ? 4 : (m.base & 7))));
    if (sib) e8((uint32_t)((m.index >= 0 ? (m.index & 7) : 4) << 3 | (m.base & 7)));
    if (mod == 1) e8((uint32_t)m.disp); else if (mod == 2) e32((uint32_t)m.disp);
}
static void vex(int r, int x, int b, int map, int pp, int v) {
    if (!x && !b && map == 1) { e8(0xC5); e8((uint32_t)((r ? 0 : 0x80) | ((~v & 15) << 3) | pp)); return; }
    e8(0xC4); e8((uint32_t)((r ? 0 : 0x80) | (x ? 0 : 0x40) | (b ? 0 : 0x20) | map)); e8((uint32_t)(((~v & 15) << 3) | pp));
}
/* op = map << 12 | pp << 8 | opcode; map 1 = 0F, 2 = 0F38, 3 = 0F3A; pp 1 = 66, 2 = F3, 3 = F2 */
static void vrr(uint32_t op, int reg, int v, int rm) {
    vex(reg >> 3, 0, rm >> 3, (int)(op >> 12), (int)(op >> 8 & 15), v);
    e8(op); e8((uint32_t)(0xC0 | (reg & 7) << 3 | (rm & 7)));
}
static void vrm(uint32_t op, int reg, int v, M m) {
    vex(reg >> 3, m.index >= 8, m.base >> 3, (int)(op >> 12), (int)(op >> 8 & 15), v);
    e8(op); modrm_m(reg, m);
}
enum {
    V_MOVAPS = 0x1028, V_MOVAPS_ST = 0x1029, V_ADDPS = 0x1058, V_MULPS = 0x1059, V_SUBPS = 0x105C, V_MINPS = 0x105D, V_MAXPS = 0x105F,
    V_ANDPS = 0x1054, V_ORPS = 0x1056, V_XORPS = 0x1057, V_CMPPS = 0x10C2, V_SHUFPS = 0x10C6, V_MOVMSKPS = 0x1050,
    V_UNPCKLPS = 0x1014, V_UNPCKHPS = 0x1015, V_CVTDQ2PS = 0x105B, V_CVTTPS2DQ = 0x125B,
    V_PADDD = 0x11FE, V_PAND = 0x11DB, V_PXOR = 0x11EF, V_PCMPGTD = 0x1166, V_PSRAD_I = 0x1172, V_PSHUFD = 0x1170,
    V_MOVD_XR = 0x116E, V_MOVD_RX = 0x117E, V_PEXTRW = 0x11C5,
    V_PMINSD = 0x2139, V_PMINUD = 0x213B, V_PMAXSD = 0x213D, V_PMAXUD = 0x213F, V_BROADCASTSS = 0x2118,
    V_PERMILPS = 0x3104, V_BLENDPS = 0x310C, V_BLENDVPS = 0x314A, V_EXTRACTPS = 0x3117,
    V_MOVSS_LD = 0x1210, V_MOVSS_ST = 0x1211, V_MOVLPS_ST = 0x1013, V_MOVHPS_ST = 0x1017,
    V_DIVSS = 0x125E, V_SQRTSS = 0x1251, V_MINSS = 0x125D, V_MAXSS = 0x125F, V_UCOMISS = 0x102E
};
static void vrri(uint32_t op, int reg, int v, int rm, int imm) { vrr(op, reg, v, rm); e8((uint32_t)imm); }
static void vrmi(uint32_t op, int reg, int v, M m, int imm) { vrm(op, reg, v, m); e8((uint32_t)imm); }

/* 32-bit integer instructions */
static void rexo(int r, int x, int b) { int v = (r >> 3) << 2 | (x >= 8 ? 2 : 0) | (b >> 3); if (v) e8((uint32_t)(0x40 | v)); }
static void grr(uint32_t op, int reg, int rm) {
    rexo(reg, -1, rm);
    if (op > 0xFF) e8(op >> 8);
    e8(op); e8((uint32_t)(0xC0 | (reg & 7) << 3 | (rm & 7)));
}
static void grm(uint32_t op, int reg, M m) {
    rexo(reg, m.index, m.base);
    if (op > 0xFF) e8(op >> 8);
    e8(op); modrm_m(reg, m);
}
enum { G_ADD = 0x03, G_OR = 0x0B, G_AND = 0x23, G_SUB = 0x2B, G_XOR = 0x33, G_CMP = 0x3B, G_MOV = 0x8B, G_MOV_ST = 0x89, G_OR_ST = 0x09,
       G_MOVZXW = 0x0FB7, G_MOVSXW = 0x0FBF, G_LEA = 0x8D };
enum { I_ADD, I_OR, I_AND = 4, I_SUB, I_XOR, I_CMP };
static void gri(int op, int reg, int32_t imm) {
    rexo(0, -1, reg);
    int s = imm >= -128 && imm <= 127;
    e8(s ? 0x83 : 0x81); e8((uint32_t)(0xC0 | op << 3 | (reg & 7)));
    if (s) e8((uint32_t)imm); else e32((uint32_t)imm);
}
static void gshift(int left, int reg, int n) { rexo(0, -1, reg); e8(0xC1); e8((uint32_t)(0xC0 | (left ? 4 : 5) << 3 | (reg & 7))); e8((uint32_t)n); }
static void gmovi(int reg, uint32_t v) {
    if (v == 0) { grr(G_XOR, reg, reg); return; }
    rexo(0, -1, reg); e8(0xB8u | (uint32_t)(reg & 7)); e32(v);
}
static void gmemi(M m, uint32_t v) { rexo(0, m.index, m.base); e8(0xC7); modrm_m(0, m); e32(v); }
static void gst16(M m, int reg) { e8(0x66); rexo(reg, m.index, m.base); e8(0x89); modrm_m(reg, m); }
static void call_c(const void *fn) { e8(0x48); e8(0xB8); e64((uint64_t)(uintptr_t)fn); e8(0xFF); e8(0xD0); }
static uint8_t *jcc(int cc) { e8(0x0F); e8(0x80u | (uint32_t)cc); e32(0); return g_out - 4; }
static uint8_t *jmp(void) { e8(0xE9); e32(0); return g_out - 4; }
static void link_to(uint8_t *at, const uint8_t *to) { int32_t d = (int32_t)(to - (at + 4)); memcpy(at, &d, 4); }

/* ---- register cache --------------------------------------------------------------------------- */

/* XMM entities: 0..31 VF, 32 ACC, 64+n = VF/ACC n with exponent 255 clamped. GPR entities: VI 0..15, 16 = clip flags. */
#define E_ACC   32
#define E_CL    64
#define E_CLIP  16
#define E_NONE  (-1)
#define E_TEMP  (-2)
#define NX      13
typedef struct { int8_t ent, dirty, pin; uint32_t use; } Slot;
static Slot   g_x[NX], g_g[16];
static int8_t g_xloc[E_CL + 33], g_gloc[17];
static uint8_t g_clean[33];             /* lanes (dest mask layout) known to have no exponent 255 */
static uint32_t g_use;
static const uint8_t k_gprs[] = { RSI, RDI, R12, R13, R14, R15, R8, R9, R10, R11 };

static M xhome(int ent) { return ent == E_ACC ? GM(acc) : madd(GM(vf), ent * 16); }
static M ghome(int ent) { return ent == E_CLIP ? GM(clip_int) : madd(GM(vi), ent * 2); }

static void cache_reset(void) {
    memset(g_x, 0, sizeof(g_x)); memset(g_g, 0, sizeof(g_g));
    for (int i = 0; i < NX; i++) g_x[i].ent = E_NONE;
    for (int i = 0; i < 16; i++) g_g[i].ent = E_NONE;
    memset(g_xloc, -1, sizeof(g_xloc)); memset(g_gloc, -1, sizeof(g_gloc));
    memset(g_clean, 0, sizeof(g_clean));
    g_clean[0] = g_clean[E_ACC] = 15;
    g_use = 0;
}
static void unpin_all(void) {
    for (int i = 0; i < NX; i++) { g_x[i].pin = 0; if (g_x[i].ent == E_TEMP) g_x[i].ent = E_NONE; }
    for (int i = 0; i < 16; i++) { g_g[i].pin = 0; if (g_g[i].ent == E_TEMP) g_g[i].ent = E_NONE; }
}
static void xclean_slot(int r) { if (g_x[r].dirty) { vrm(V_MOVAPS_ST, r, 0, xhome(g_x[r].ent)); g_x[r].dirty = 0; } }
static void gclean_slot(int r) {
    if (!g_g[r].dirty) return;
    if (g_g[r].ent == E_CLIP) grm(G_MOV_ST, r, ghome(E_CLIP)); else gst16(ghome(g_g[r].ent), r);
    g_g[r].dirty = 0;
}
static int xtemp(void) {
    int best = -1;
    for (int i = 0; i < NX; i++) {
        if (g_x[i].pin) continue;
        if (g_x[i].ent == E_NONE) { best = i; break; }
        if (best < 0 || g_x[i].use < g_x[best].use) best = i;
    }
    if (best < 0) { fprintf(stderr, "[VUJIT] out of xmm registers\n"); abort(); }
    if (g_x[best].ent >= 0) { xclean_slot(best); g_xloc[g_x[best].ent] = -1; }
    g_x[best] = (Slot){ E_TEMP, 0, 1, ++g_use };
    return best;
}
static void xfree(int r) { if (g_x[r].ent == E_TEMP) g_x[r] = (Slot){ E_NONE, 0, 0, 0 }; }
static void xdrop(int ent) { int r = g_xloc[ent]; if (r >= 0) { g_x[r].ent = g_x[r].pin ? E_TEMP : E_NONE; g_x[r].dirty = 0; g_xloc[ent] = -1; } }
static void xbind(int ent, int r, int dirty) { /* r is a temp */
    xdrop(ent);
    if (ent < E_CL) xdrop(E_CL + ent);
    g_x[r].ent = (int8_t)ent; g_x[r].dirty = (int8_t)dirty; g_x[r].use = ++g_use; g_xloc[ent] = (int8_t)r;
}
static int xget(int ent) {
    int r = g_xloc[ent];
    if (r < 0) { r = xtemp(); vrm(V_MOVAPS, r, 0, xhome(ent)); g_x[r].ent = (int8_t)ent; g_xloc[ent] = (int8_t)r; }
    g_x[r].use = ++g_use; g_x[r].pin = 1;
    return r;
}
/* Value whose given lanes are clamped to +-Fmax (PCSX2's vuf_clamp; integer min keeps NaN signs) */
static int xclamped(int ent, uint32_t lanes) {
    if ((g_clean[ent] & lanes) == lanes) return xget(ent);
    int r = g_xloc[E_CL + ent];
    if (r < 0) {
        int s = xget(ent);
        r = xtemp();
        vrm(V_PMINSD, r, s, JM(fmax));
        vrm(V_PMINUD, r, r, JM(nfmax));
        g_x[r].ent = (int8_t)(E_CL + ent); g_xloc[E_CL + ent] = (int8_t)r;
    }
    g_x[r].use = ++g_use; g_x[r].pin = 1;
    return r;
}
static int gtemp(void) {
    int best = -1;
    for (unsigned k = 0; k < sizeof(k_gprs); k++) {
        int i = k_gprs[k];
        if (g_g[i].pin) continue;
        if (g_g[i].ent == E_NONE) { best = i; break; }
        if (best < 0 || g_g[i].use < g_g[best].use) best = i;
    }
    if (g_g[best].ent >= 0) { gclean_slot(best); g_gloc[g_g[best].ent] = -1; }
    g_g[best] = (Slot){ E_TEMP, 0, 1, ++g_use };
    return best;
}
static void gbind(int ent, int r) {
    int o = g_gloc[ent];
    if (o >= 0) { g_g[o].ent = g_g[o].pin ? E_TEMP : E_NONE; g_g[o].dirty = 0; }
    g_g[r].ent = (int8_t)ent; g_g[r].dirty = 1; g_g[r].use = ++g_use; g_gloc[ent] = (int8_t)r;
}
static int gget(int ent) {
    int r = g_gloc[ent];
    if (r < 0) {
        r = gtemp();
        if (ent == E_CLIP) grm(G_MOV, r, ghome(ent)); else grm(G_MOVZXW, r, ghome(ent));
        g_g[r].ent = (int8_t)ent; g_gloc[ent] = (int8_t)r;
    }
    g_g[r].use = ++g_use; g_g[r].pin = 1;
    return r;
}
static void writeback_all(void) {
    for (int i = 0; i < NX; i++) if (g_x[i].ent >= 0) xclean_slot(i);
    for (int i = 0; i < 16; i++) if (g_g[i].ent >= 0) gclean_slot(i);
}
/* Before a C call: registers the Win64 ABI does not preserve. Pinned temporaries among them would be
 * lost, so the callers keep none there (see keep_temp). */
static void spill_volatile(void) {
    for (int i = 0; i < 6; i++) if (g_x[i].ent >= 0) { xclean_slot(i); g_xloc[g_x[i].ent] = -1; g_x[i] = (Slot){ E_NONE, 0, 0, 0 }; }
    for (int i = R8; i <= R11; i++) if (g_g[i].ent >= 0) { gclean_slot(i); g_gloc[g_g[i].ent] = -1; g_g[i] = (Slot){ E_NONE, 0, 0, 0 }; }
}

/* ---- decoded block ---------------------------------------------------------------------------- */

typedef struct {
    uint32_t pc, lo, up;
    Vu1Dec   d;
    int      cyc;
    uint8_t  qland, pland;
    int8_t   mac_id, clip_id_lo, clip_id_up;  /* flag snapshots pushed here (-1 = none) */
    int8_t   mac_vis, clip_vis;               /* newest landed snapshot (-1 = the block's entry value) */
    uint8_t  bak_new, bak_store, bak_use;
} Ins;

typedef struct { int rdy, ins, land; uint8_t store; M loc; } Push;

typedef struct {
    Push    p[MAX_PUSH];
    int     n, nin, landed;      /* nin: in flight at entry; landed: newest visible id */
} Chain;

static Ins   g_in[MAX_INS + 2];
static int   g_nin;
static Chain g_mc, g_cc;         /* MAC, clip */
static St    g_end;              /* state after the block */

#define F_DEST(i) (((i) >> 21) & 15u)
#define F_T(i)    (((i) >> 16) & 31u)
#define F_S(i)    (((i) >> 11) & 31u)
#define F_D(i)    (((i) >> 6) & 31u)

enum { UP_NONE, UP_VF, UP_ACC, UP_CLIP };
typedef struct { int out, special2; uint32_t op, reg, dest; int mac; } UpInfo;

static UpInfo up_info(const Ins *in) {
    UpInfo u = { UP_NONE, 0, in->up & 0x3Fu, 0, F_DEST(in->up), 0 };
    if (!in->d.ufn) return u;
    if (u.op >= 0x3Cu) {
        u.special2 = 1;
        u.op = F_D(in->up) * 4u + (u.op & 3u);
        if ((u.op >= 0x10u && u.op <= 0x17u) || u.op == 0x1Du) { u.out = UP_VF; u.reg = F_T(in->up); }
        else if (u.op == 0x1Fu) u.out = UP_CLIP;
        else { u.out = UP_ACC; u.mac = 1; if (vuf_kind(u.op) == VUF_OPM) u.dest &= 14u; }
    } else {
        int k = vuf_kind(u.op);
        u.out = UP_VF; u.reg = F_D(in->up);
        u.mac = k != VUF_MAX && k != VUF_MINI;
        if (k == VUF_OPM) u.dest &= 14u;
    }
    return u;
}

/* Lower opcode: 0x00..0x7F with bit 31 clear, 0x80 + fn, or 0x100 + special2. -1 = NOP */
static int lo_op(const Ins *in) {
    if (!in->d.lfn) return -1;
    if (!(in->lo & 0x80000000u)) return (int)(in->lo >> 25);
    uint32_t fn = in->lo & 0x3Fu;
    return fn < 0x3Cu ? 0x80 + (int)fn : 0x100 + (int)(F_D(in->lo) * 4u + (fn & 3u));
}
static int is_branch_word(uint32_t lo, uint32_t up) { uint32_t op = lo >> 25; return !(up >> 31) && op >= 0x20 && op <= 0x2F && op != 0x22 && op != 0x23 && op != 0x26 && op != 0x27 && op != 0x2A && op != 0x2B; }
static int is_cond(int op) { return op == 0x28 || op == 0x29 || (op >= 0x2C && op <= 0x2F); }
static int uses_status(int op) { return op >= 0x14 && op <= 0x17; }

/* VI register whose old value the instruction records for the branch quirk (-1 = none) */
static int vi_backup_reg(uint32_t lo, int op) {
    switch (op) {
        case 0x80 + 0x30: case 0x80 + 0x31: case 0x80 + 0x34: case 0x80 + 0x35: return (int)(F_D(lo) & 15u);
        case 0x80 + 0x32: case 0x08: case 0x09: case 0x100 + 0x35: case 0x100 + 0x37: case 0x100 + 0x3C: return (int)(F_T(lo) & 15u);
        case 0x100 + 0x34: case 0x100 + 0x36: return (int)(F_S(lo) & 15u);
        default: return -1;
    }
}
/* VI registers written */
static uint32_t vi_written(uint32_t lo, int op) {
    int b = vi_backup_reg(lo, op);
    if (b >= 0) return 1u << b;
    switch (op) {
        case 0x10: case 0x12: case 0x13: return 2u;
        case 0x04: case 0x14: case 0x16: case 0x17: case 0x18: case 0x1A: case 0x1B: case 0x1C: case 0x21: case 0x25:
        case 0x100 + 0x3E: case 0x100 + 0x68: case 0x100 + 0x69: return 1u << (F_T(lo) & 15u);
        default: return 0;
    }
}
static int reads_mac(int op) { return op == 0x18 || op == 0x1A || op == 0x1B; }
static int reads_clip(int op) { return op == 0x10 || op == 0x12 || op == 0x13 || op == 0x1C; }

static Ctx *g_cur; /* context being compiled */
static void fetch(Ins *in, uint32_t pc) {
    pc &= PCM;
    uint64_t raw;
    memcpy(&raw, g_vu1.code + pc * 8u, 8);
    if (!(g_cur->touched[pc >> 5] >> (pc & 31u) & 1u)) {
        g_cur->touched[pc >> 5] |= 1u << (pc & 31u);
        g_cur->code[pc] = raw;
        g_cur->ranges_ok = 0;
    }
    memset(in, 0, sizeof(*in));
    in->pc = pc; in->lo = (uint32_t)raw; in->up = (uint32_t)(raw >> 32);
    vu1_decode(&in->d, raw);
}

/* ---- timing pass: resolves stalls, landings and the state after the block ------------------- */

static int chain_push(Chain *c, int rdy, int ins) {
    Push *p = &c->p[c->n];
    *p = (Push){ .rdy = rdy, .ins = ins, .land = -1 };
    return c->n++;
}
static void chain_land(Chain *c, int cyc, int ins) {
    while (c->landed + 1 < c->n && c->p[c->landed + 1].rdy <= cyc) c->p[++c->landed].land = ins;
}

static void timing(const St *in) {
    int vf[32][4], vi[16], q = in->q, p = in->p, cyc = 0, bak = in->bak, bak_reg = in->bak_reg, bak_ins = -1;
    for (int r = 0; r < 32; r++) for (int l = 0; l < 4; l++) { int v = in->vf[r] >> (l * 2) & 3; vf[r][l] = v ? v + 1 : 0; }
    for (int r = 0; r < 16; r++) vi[r] = in->vi[r];
    memset(&g_mc, 0, sizeof(g_mc)); memset(&g_cc, 0, sizeof(g_cc));
    g_mc.landed = g_cc.landed = -1;
    for (int k = 0; k < in->nmac; k++) chain_push(&g_mc, in->mac[k], -1);
    for (int k = 0; k < in->nclip; k++) chain_push(&g_cc, in->clip[k], -1);
    g_mc.nin = in->nmac; g_cc.nin = in->nclip;
    for (int i = 0; i < g_nin; i++) {
        Ins *n = &g_in[i];
        const Vu1Reads *rd = &n->d.rd;
        int before = cyc, op = lo_op(n);
        UpInfo u = up_info(n);
        cyc++;
        for (int k = 0; k < rd->nvf; k++) for (int l = 0; l < 4; l++) if ((rd->vfm[k] & (8u >> l)) && vf[rd->vf[k]][l] > cyc) cyc = vf[rd->vf[k]][l];
        for (int k = 0; k < rd->nvi; k++) if (vi[rd->vi[k]] > cyc) cyc = vi[rd->vi[k]];
        if (rd->qwait && q > cyc) cyc = q;
        if (rd->pwait && p > cyc) cyc = p;
        n->cyc = cyc;
        n->qland = q && cyc >= q; if (n->qland) q = 0;
        n->pland = p && cyc >= p; if (n->pland) p = 0;
        chain_land(&g_mc, cyc, i); chain_land(&g_cc, cyc, i);
        n->mac_vis = (int8_t)g_mc.landed; n->clip_vis = (int8_t)g_cc.landed;
        bak = cyc - before >= bak ? 0 : bak - (cyc - before);
        n->mac_id = n->clip_id_lo = n->clip_id_up = -1;
        n->bak_new = n->bak_store = n->bak_use = 0;
        /* lower */
        if (op >= 0) {
            uint32_t ft = F_T(n->lo), dest = F_DEST(n->lo);
            int w = 0;
            if (is_cond(op) && bak) {
                uint32_t a = F_S(n->lo) & 15u, b = F_T(n->lo) & 15u;
                if (bak_reg && ((int)a == bak_reg || (op <= 0x29 && (int)b == bak_reg))) {
                    n->bak_use = 1;
                    if (bak_ins >= 0) g_in[bak_ins].bak_store = 1;
                }
            }
            int br = vi_backup_reg(n->lo, op);
            if (br >= 0) {
                if (!(bak && bak_reg == br)) { bak_reg = br; bak_ins = i; n->bak_new = 1; }
                bak = 2;
            }
            switch (op) {
                case 0x00: case 0x100 + 0x30: case 0x100 + 0x31: case 0x100 + 0x34: case 0x100 + 0x36: case 0x100 + 0x3D:
                case 0x100 + 0x40: case 0x100 + 0x41: case 0x100 + 0x64: w = 1; break;
                case 0x04: case 0x100 + 0x3E: vi[ft & 15u] = cyc + 4; break;
                case 0x11: n->clip_id_lo = (int8_t)chain_push(&g_cc, cyc + 4, i); break;
                case 0x100 + 0x38: case 0x100 + 0x39: q = cyc + 7; break;
                case 0x100 + 0x3A: q = cyc + 13; break;
                default:
                    if (op >= 0x100 + 0x70 && op <= 0x100 + 0x7E && op != 0x100 + 0x77 && op != 0x100 + 0x7B) {
                        static const uint8_t lat[15] = { 11, 18, 18, 24, 54, 54, 12, 0, 12, 18, 29, 0, 12, 54, 44 };
                        p = cyc + lat[op - 0x170];
                    }
                    break;
            }
            if (w && ft && ft != n->d.nowrite) for (int l = 0; l < 4; l++) if (dest & (8u >> l)) vf[ft][l] = cyc + 4;
        }
        /* upper */
        if (u.mac) n->mac_id = (int8_t)chain_push(&g_mc, cyc + 4, i);
        if (u.out == UP_CLIP) n->clip_id_up = (int8_t)chain_push(&g_cc, cyc + 4, i);
        if (u.out == UP_VF && u.reg) for (int l = 0; l < 4; l++) if (u.dest & (8u >> l)) vf[u.reg][l] = cyc + 4;
    }
    St *e = &g_end;
    memset(e, 0, sizeof(*e));
    for (int r = 1; r < 32; r++) for (int l = 0; l < 4; l++) { int v = vf[r][l] - cyc; if (v > 1) e->vf[r] |= (uint8_t)((v - 1) << (l * 2)); }
    for (int r = 1; r < 16; r++) { int v = vi[r] - cyc; e->vi[r] = (uint8_t)(v > 1 ? v : 0); }
    e->q = (uint8_t)(q ? q - cyc : 0);
    e->p = (uint8_t)(p ? p - cyc : 0);
    for (int k = g_mc.landed + 1; k < g_mc.n; k++) e->mac[e->nmac++] = (uint8_t)(g_mc.p[k].rdy - cyc);
    for (int k = g_cc.landed + 1; k < g_cc.n; k++) e->clip[e->nclip++] = (uint8_t)(g_cc.p[k].rdy - cyc);
    if (bak == 2 && bak_reg) {
        e->bak = 2; e->bak_reg = (uint8_t)bak_reg;
        if (bak_ins >= 0) g_in[bak_ins].bak_store = 1;
    }
}

/* Choose where each snapshot is kept. A value goes straight to its place in the exit state unless
 * the entry value there is still needed. */
static void place_pushes(Chain *c, int clip) {
#define CANON_VIS (clip ? GM(clip_flags) : JM(mac_vis))
#define CANON_PEND(k) (clip ? madd(JM(clip_pend), (k) * 4) : madd(JM(mac_pend), (k) * 16))
#define TMP(k) (clip ? madd(JM(clip_tmp), (k) * 4) : madd(JM(mac_tmp), (k) * 16))
    for (int k = 0; k < c->nin; k++) c->p[k].loc = CANON_PEND(k);
    for (int k = c->nin; k < c->n; k++) {
        Push *p = &c->p[k];
        p->store = k >= c->landed;
        for (int i = p->ins + 1; i < g_nin && !p->store; i++) {
            int op = lo_op(&g_in[i]);
            if ((clip ? reads_clip(op) : reads_mac(op)) && (clip ? g_in[i].clip_vis : g_in[i].mac_vis) == k) p->store = 1;
        }
        p->loc = TMP(k);
        if (k < c->landed) continue;
        int want = k - c->landed - 1, busy = 0; /* -1 = visible slot */
        for (int i = p->ins; i < g_nin; i++) {
            int op = lo_op(&g_in[i]), vis = clip ? g_in[i].clip_vis : g_in[i].mac_vis;
            if ((clip ? reads_clip(op) : reads_mac(op)) && vis == want && vis < c->nin) busy = 1;
        }
        if (want >= 0 && want < c->nin && (c->p[want].land < 0 || c->p[want].land > p->ins || c->landed == want)) busy = 1;
        if (!busy) p->loc = want < 0 ? CANON_VIS : CANON_PEND(want);
    }
}
static int same_loc(M a, M b) { return a.base == b.base && a.disp == b.disp; }
static M vis_loc(const Chain *c, int id, int clip) { return id < 0 ? CANON_VIS : c->p[id].loc; }
static void move_pushes(const Chain *c, int clip) {
    for (int k = c->landed; k < c->n; k++) {
        if (k < 0) continue;
        M to = k == c->landed ? CANON_VIS : CANON_PEND(k - c->landed - 1), from = c->p[k].loc;
        if (same_loc(to, from)) continue;
        if (clip) { grm(G_MOV, RAX, from); grm(G_MOV_ST, RAX, to); }
        else { int t = xtemp(); vrm(V_MOVAPS, t, 0, from); vrm(V_MOVAPS_ST, t, 0, to); xfree(t); }
    }
}

/* ---- code generation -------------------------------------------------------------------------- */

typedef struct { uint8_t *jcc, *back; int kind, num, den; } Cold;
static Cold g_cold[MAX_INS]; static int g_ncold;

static int blend_imm(uint32_t dest) { return (int)((dest >> 3 & 1u) | (dest >> 1 & 2u) | (dest << 1 & 4u) | (dest << 3 & 8u)); } /* x = bit 0 */
static int lane_of(uint32_t bit) { return bit == 8 ? 0 : bit == 4 ? 1 : bit == 2 ? 2 : 3; }

/* Sticky status of one snapshot */
static void accumulate(int r) {
    int t = xtemp();
    vrr(V_ORPS, XS, XS, r);
    vrr(V_PADDD, t, r, r);
    vrr(V_PMAXUD, XH, XH, t);
    vrr(V_PMINUD, XL, XL, t);
    xfree(t);
}

/* Write lanes dest of temp r to VF/ACC ent */
static void put_lanes(int ent, int r, uint32_t dest, uint32_t clean) {
    if (dest == 0) return;
    if (dest != 15u) {
        int old = xget(ent), t = xtemp();
        vrri(V_BLENDPS, t, old, r, blend_imm(dest));
        r = t;
    }
    g_clean[ent] = (uint8_t)((g_clean[ent] & ~dest) | (clean & dest));
    xbind(ent, r, 1);
}

static int splat(int src, int lane) { int t = xtemp(); vrri(V_PERMILPS, t, 0, src, lane * 0x55); return t; }

/* +-Fmax for exponent 255; integer minimum because it takes 1 cycle where minps/maxps take 4 */
static void clamp(int r) { vrm(V_PMINSD, r, r, JM(fmax)); vrm(V_PMINUD, r, r, JM(nfmax)); }

static int8_t g_i_sign;   /* sign of I if a LOI in this block set it, -1 = unknown */
static uint8_t g_i_clean; /* I set by a LOI in this block to a value without exponent 255 */

/* Result of an upper instruction in a temp register (-1: none). *clean = lanes without exponent 255 */
static int gen_upper(const Ins *in, const UpInfo *u, uint32_t *clean) {
    uint32_t fs = F_S(in->up), ft = F_T(in->up), dest = u->dest, op = u->op;
    int t, r;
    *clean = 0;
    if (u->special2 && op >= 0x10u && op <= 0x13u) { /* ITOF */
        if (!u->reg || !dest) return -1;
        t = xget((int)fs); r = xtemp();
        vrr(V_CVTDQ2PS, r, 0, t);
        if (op & 3u) vrm(V_MULPS, r, r, madd(JM(scale_i), (int)(op & 3u) * 16));
        *clean = 15;
        return r;
    }
    if (u->special2 && op >= 0x14u && op <= 0x17u) { /* FTOI: truncate, saturate */
        if (!u->reg || !dest) return -1;
        int a = xclamped((int)fs, dest);
        r = xtemp(); t = xtemp();
        if (op & 3u) { vrm(V_MULPS, t, a, madd(JM(scale_f), (int)(op & 3u) * 16)); a = t; }
        vrr(V_CVTTPS2DQ, r, 0, a);
        vrmi(V_CMPPS, t, a, JM(two31), 0x0D);
        vrr(V_PXOR, r, r, t);
        xfree(t);
        return r;
    }
    if (u->special2 && op == 0x1Du) { /* ABS */
        if (!u->reg || !dest) return -1;
        t = xget((int)fs); r = xtemp();
        vrm(V_ANDPS, r, t, JM(abs));
        *clean = g_clean[fs];
        return r;
    }
    int kind = vuf_kind(op), src = vuf_src(op);
    if (kind == VUF_MAX || kind == VUF_MINI) { /* sign-magnitude order of the raw bits */
        if (!u->reg || !dest) return -1;
        int a = xget((int)fs), b, nonneg = fs == 0 || (src == VUF_SRC_I ? g_i_sign == 0 : ft == 0);
        uint32_t cb = 0;
        if (src == VUF_SRC_I) { b = xtemp(); vrm(V_BROADCASTSS, b, 0, GM(i_reg)); cb = g_i_clean ? 15 : 0; }
        else if (src == VUF_SRC_BC) { b = splat(xget((int)ft), (int)(op & 3u)); cb = (g_clean[ft] & (8u >> (op & 3u))) ? 15 : 0; }
        else { b = xget((int)ft); cb = g_clean[ft]; }
        *clean = g_clean[fs] & cb;
        r = xtemp();
        if (nonneg) { vrr(kind == VUF_MAX ? V_PMAXSD : V_PMINSD, r, a, b); return r; }
        t = xtemp();
        vrr(V_PAND, t, a, b);
        vrri(V_PSRAD_I, 4, t, t, 31); /* /4 = shift arithmetic; the destination is encoded in vvvv */
        vrr(V_PCMPGTD, r, a, b);
        vrr(V_PXOR, t, t, r);
        if (kind == VUF_MAX) vrri(V_BLENDVPS, r, b, a, t << 4); else vrri(V_BLENDVPS, r, a, b, t << 4);
        xfree(t);
        return r;
    }

    int need_val = u->out == UP_ACC || u->reg != 0;
    int a, b, acc = -1;
    int mul_one = 0;
    if (kind == VUF_OPM) { a = xclamped((int)fs, 14); b = xclamped((int)ft, 14); }
    else {
        a = xclamped((int)fs, dest);
        mul_one = src == VUF_SRC_BC && ft == 0 && (op & 3u) == 3u && (kind == VUF_MADD || kind == VUF_MSUB);
        if (mul_one) b = -1; /* times VF00.w: a * 1.0 = a (the add flushes denormals just the same) */
        else if (src == VUF_SRC_BC) b = splat(xclamped((int)ft, 8u >> (op & 3u)), (int)(op & 3u));
        else if (src == VUF_SRC_Q) { b = xtemp(); vrm(V_BROADCASTSS, b, 0, GM(q)); }
        else if (src == VUF_SRC_I) {
            b = xtemp(); vrm(V_BROADCASTSS, b, 0, GM(i_reg));
            if (!g_i_clean) { vrm(V_PMINSD, b, b, JM(fmax)); vrm(V_PMINUD, b, b, JM(nfmax)); }
        } else b = xclamped((int)ft, dest);
    }
    if (kind == VUF_MADD || kind == VUF_MSUB || (kind == VUF_OPM && !u->special2)) acc = xget(E_ACC);
    r = xtemp();
    switch (kind) {
        case VUF_ADD:  vrr(V_ADDPS, r, a, b); break;
        case VUF_SUB:  vrr(V_SUBPS, r, a, b); break;
        case VUF_MUL:  vrr(V_MULPS, r, a, b); break;
        case VUF_MADD: if (mul_one) vrr(V_ADDPS, r, acc, a); else { vrr(V_MULPS, r, a, b); vrr(V_ADDPS, r, acc, r); } break;
        case VUF_MSUB: if (mul_one) vrr(V_SUBPS, r, acc, a); else { vrr(V_MULPS, r, a, b); vrr(V_SUBPS, r, acc, r); } break;
        default: /* outer product */
            t = xtemp();
            vrri(V_PERMILPS, r, 0, a, 0xC9);
            vrri(V_PERMILPS, t, 0, b, 0xD2);
            vrr(V_MULPS, r, r, t);
            xfree(t);
            if (acc >= 0) vrr(V_SUBPS, r, acc, r);
            break;
    }
    /* flags: lanes outside dest count as 1.0 */
    const Push *p = &g_mc.p[in->mac_id];
    if (p->land >= 0 || p->store) {
        int f = r;
        if (dest != 15u) { f = xtemp(); if (dest) vrmi(V_BLENDPS, f, r, JM(one), blend_imm(dest ^ 15u)); else vrm(V_MOVAPS, f, 0, JM(one)); }
        if (p->land >= 0 && dest) accumulate(f);
        if (p->store) vrm(V_MOVAPS_ST, f, 0, p->loc);
        if (f != r) xfree(f);
    }
    if (!need_val || !dest) return -1;
    clamp(r);
    *clean = 15;
    return r;
}

/* New clip flags in a temp GPR */
static int gen_clip(const Ins *in) {
    int fs = xget((int)F_S(in->up)), t = splat(xget((int)F_T(in->up)), 3), g = xtemp(), l = xtemp();
    int c = gget(E_CLIP), r = gtemp();
    vrm(V_PAND, t, t, JM(abs));
    vrm(V_PMAXSD, t, t, JM(norm)); /* a denormal |w| counts as the largest denormal */
    vrr(V_PCMPGTD, g, fs, t);
    vrm(V_PXOR, l, fs, JM(sign));
    vrr(V_PCMPGTD, l, l, t);
    vrr(V_UNPCKLPS, t, g, l);
    vrr(V_UNPCKHPS, g, g, l);
    vrr(V_MOVMSKPS, RCX, 0, t);
    vrr(V_MOVMSKPS, RDX, 0, g);
    gri(I_AND, RDX, 3);
    gshift(1, RDX, 4);
    grr(G_OR, RCX, RDX);
    grr(G_MOV, r, c);
    gshift(1, r, 6);
    grr(G_OR, r, RCX);
    gri(I_AND, r, 0xFFFFFF);
    return r;
}
static void push_clip(int id, int r) {
    const Push *p = &g_cc.p[id];
    if (p->store) grm(G_MOV_ST, r, p->loc);
}

/* rax = byte offset of qword (VI[is] + imm) & 0x3FF */
static M vu_addr(uint32_t is, int32_t imm) {
    M m = GM(mem);
    if (is == 0) { m.disp += (int32_t)(((uint32_t)imm & 0x3FFu) << 4); return m; }
    int r = gget((int)is);
    if (imm) grm(G_LEA, RAX, (M){ r, -1, imm }); else grr(G_MOV, RAX, r);
    gri(I_AND, RAX, 0x3FF);
    gshift(1, RAX, 4);
    m.index = RAX;
    return m;
}
static void set_vi(uint32_t reg, int r) { if (reg) gbind((int)reg, r); }
static void backup(const Ins *in, uint32_t lo, int op) {
    if (!in->bak_store || !in->bak_new) return;
    int br = vi_backup_reg(lo, op);
    if (br == 0) gmemi(JM(bak), 0); else grm(G_MOV_ST, gget(br), JM(bak));
}
static void load_lanes(uint32_t ft, M m, uint32_t dest) {
    int t;
    if (!ft || !dest) return;
    if (dest == 15u) { t = xtemp(); vrm(V_MOVAPS, t, 0, m); }
    else { int o = xget((int)ft); t = xtemp(); vrmi(V_BLENDPS, t, o, m, blend_imm(dest)); }
    g_clean[ft] &= (uint8_t)~dest;
    xbind((int)ft, t, 1);
}
static void store_lanes(uint32_t fs, M m, uint32_t dest) {
    if (!dest) return;
    int r = xget((int)fs), t;
    switch (dest) {
        case 15: vrm(V_MOVAPS_ST, r, 0, m); return;
        case 8:  vrm(V_MOVSS_ST, r, 0, m); return;
        case 4: case 2: case 1: vrmi(V_EXTRACTPS, r, 0, madd(m, lane_of(dest) * 4), lane_of(dest)); return;
        case 12: vrm(V_MOVLPS_ST, r, 0, m); return;
        case 3:  vrm(V_MOVHPS_ST, r, 0, madd(m, 8)); return;
        default:
            t = xtemp();
            vrmi(V_BLENDPS, t, r, m, blend_imm(dest ^ 15u));
            vrm(V_MOVAPS_ST, t, 0, m);
            xfree(t);
            return;
    }
}
static void broadcast_lanes(uint32_t ft, M m, uint32_t dest) {
    if (!ft || !dest) return;
    int t = xtemp();
    vrm(V_BROADCASTSS, t, 0, m);
    put_lanes((int)ft, t, dest, 0);
}

static void gen_lower(const Ins *in, int op) {
    uint32_t lo = in->lo, ft = F_T(lo), fs = F_S(lo), fd = F_D(lo), dest = F_DEST(lo);
    uint32_t it = ft & 15u, is = fs & 15u, id = fd & 15u, fsf = lo >> 21 & 3u, ftf = lo >> 23 & 3u;
    uint32_t wt = ft == in->d.nowrite ? 0u : ft; /* VF write dropped: the upper half writes it too */
    int32_t imm11 = (int32_t)((lo & 0x7FFu) << 21) >> 21;
    uint32_t imm15 = (lo & 0x7FFu) | ((lo & 0x01E00000u) >> 10);
    int r, a, b, t;
    switch (op) {
        case 0x00: if (wt && dest) load_lanes(wt, vu_addr(is, imm11), dest); break;              /* LQ */
        case 0x01: if (dest) store_lanes(fs, vu_addr(it, imm11), dest); break;                    /* SQ */
        case 0x04: case 0x100 + 0x3E:                                                             /* ILW, ILWR */
            if (!dest || !it) break;
            { M m = vu_addr(is, op == 0x04 ? imm11 : 0);
              r = gtemp(); grm(G_MOVZXW, r, madd(m, (dest & 1u) ? 12 : (dest & 2u) ? 8 : (dest & 4u) ? 4 : 0)); set_vi(it, r); }
            break;
        case 0x05: case 0x100 + 0x3F:                                                             /* ISW, ISWR */
            if (!dest) break;
            { M m = vu_addr(is, op == 0x05 ? imm11 : 0);
              if (it) r = gget((int)it); else { r = RCX; gmovi(r, 0); }
              for (int l = 0; l < 4; l++) if (dest & (8u >> l)) grm(G_MOV_ST, r, madd(m, l * 4)); }
            break;
        case 0x08: case 0x09: case 0x80 + 0x32: {                                                 /* IADDIU ISUBIU IADDI */
            int32_t imm = op == 0x08 ? (int32_t)imm15 : op == 0x09 ? -(int32_t)imm15 : ((int32_t)(fd << 27) >> 27);
            backup(in, lo, op);
            if (!it) break;
            if (!is) { r = gtemp(); gmovi(r, (uint32_t)imm & 0xFFFFu); }
            else {
                a = gget((int)is); r = gtemp();
                if (imm) { grm(G_LEA, r, (M){ a, -1, imm }); grr(G_MOVZXW, r, r); } else grr(G_MOV, r, a);
            }
            set_vi(it, r);
            break;
        }
        case 0x80 + 0x30: case 0x80 + 0x31: case 0x80 + 0x34: case 0x80 + 0x35:                   /* IADD ISUB IAND IOR */
            backup(in, lo, op);
            if (!id) break;
            if (!is && !it) { r = gtemp(); gmovi(r, 0); set_vi(id, r); break; }
            if (!is || !it) { /* one operand is zero */
                a = gget((int)(is ? is : it)); r = gtemp();
                if (op == 0x80 + 0x34) gmovi(r, 0);
                else if (op == 0x80 + 0x31 && !is) { gmovi(r, 0); grr(G_SUB, r, a); grr(G_MOVZXW, r, r); }
                else grr(G_MOV, r, a);
                set_vi(id, r);
                break;
            }
            a = gget((int)is); b = gget((int)it); r = gtemp();
            grr(G_MOV, r, a);
            grr(op == 0x80 + 0x30 ? G_ADD : op == 0x80 + 0x31 ? G_SUB : op == 0x80 + 0x34 ? G_AND : G_OR, r, b);
            if (op <= 0x80 + 0x31) grr(G_MOVZXW, r, r);
            set_vi(id, r);
            break;
        case 0x10: case 0x12: case 0x13: case 0x1C:                                               /* FCEQ FCAND FCOR FCGET */
            grm(G_MOV, RAX, vis_loc(&g_cc, in->clip_vis, 1));
            if (op == 0x1C) { gri(I_AND, RAX, 0xFFF); if (it) { r = gtemp(); grr(G_MOV, r, RAX); set_vi(it, r); } break; }
            r = gtemp();
            gmovi(r, 0); /* before the compare: xor changes the host flags */
            if (op == 0x12) { e8(0xA9); e32(lo & 0xFFFFFFu); }                                    /* test eax, imm */
            else {
                if (op == 0x13) gri(I_OR, RAX, (int32_t)(lo & 0xFFFFFFu));
                gri(I_AND, RAX, 0xFFFFFF);
                gri(I_CMP, RAX, op == 0x13 ? 0xFFFFFF : (int32_t)(lo & 0xFFFFFFu));
            }
            e8(0x40u | (uint32_t)(r >> 3)); e8(0x0F); e8(op == 0x12 ? 0x95 : 0x94); e8(0xC0u | (uint32_t)(r & 7)); /* setcc r8 */
            set_vi(1, r);
            break;
        case 0x11: r = gtemp(); gmovi(r, lo & 0xFFFFFFu); gbind(E_CLIP, r); push_clip(in->clip_id_lo, r); break; /* FCSET */
        case 0x18: case 0x1A: case 0x1B:                                                          /* FMEQ FMAND FMOR */
            if (!it) break;
            a = xtemp(); t = xtemp();
            vrmi(V_PERMILPS, a, 0, vis_loc(&g_mc, in->mac_vis, 0), 0x1B);
            vrr(V_MOVMSKPS, RCX, 0, a);
            vrmi(V_CMPPS, t, a, JM(zero), 0);
            vrr(V_MOVMSKPS, RAX, 0, t);
            vrm(V_PAND, a, a, JM(abs));
            vrm(V_PCMPGTD, a, a, JM(fmax));
            vrr(V_MOVMSKPS, RDX, 0, a);
            gshift(1, RCX, 4); gshift(1, RDX, 12);
            grr(G_OR, RAX, RCX); grr(G_OR, RAX, RDX);
            if (is) b = gget((int)is); else { b = RDX; gmovi(RDX, 0); }
            r = gtemp();
            if (op == 0x18) { gmovi(r, 0); grr(G_CMP, RAX, b); e8(0x40u | (uint32_t)(r >> 3)); e8(0x0F); e8(0x94); e8(0xC0u | (uint32_t)(r & 7)); }
            else { grr(op == 0x1A ? G_AND : G_OR, RAX, b); grr(G_MOV, r, RAX); }
            set_vi(it, r);
            break;
        case 0x21: if (it) { r = gtemp(); gmovi(r, (in->pc + 2u) & PCM); set_vi(it, r); } break;  /* BAL (link part) */
        case 0x24: case 0x25:                                                                     /* JR, JALR */
            if (is) { grr(G_MOV, RAX, gget((int)is)); gri(I_AND, RAX, PCM); grm(G_MOV_ST, RAX, GM(pc)); } else gmemi(GM(pc), 0);
            if (op == 0x25 && it) { r = gtemp(); gmovi(r, (in->pc + 2u) & PCM); set_vi(it, r); }
            break;
        case 0x100 + 0x30:                                                                        /* MOVE */
            if (!wt || !dest || (fs == ft)) break;
            a = xget((int)fs);
            t = xtemp();
            { uint32_t c = g_clean[fs];
              if (dest == 15u) { vrr(V_MOVAPS, t, 0, a); g_clean[wt] = (uint8_t)c; xbind((int)wt, t, 1); }
              else { int o = xget((int)wt); vrri(V_BLENDPS, t, o, a, blend_imm(dest)); g_clean[wt] = (uint8_t)((g_clean[wt] & ~dest) | (c & dest)); xbind((int)wt, t, 1); } }
            break;
        case 0x100 + 0x31:                                                                        /* MR32 */
            if (!wt || !dest) break;
            { uint32_t c = g_clean[fs]; a = xget((int)fs); t = xtemp(); vrri(V_PERMILPS, t, 0, a, 0x39); put_lanes((int)wt, t, dest, (c << 1 | c >> 3) & 15u); }
            break;
        case 0x100 + 0x34:                                                                        /* LQI */
            if (wt && dest) load_lanes(wt, vu_addr(is, 0), dest);
            backup(in, lo, op);
            if (is) { a = gget((int)is); r = gtemp(); grm(G_LEA, r, (M){ a, -1, 1 }); grr(G_MOVZXW, r, r); set_vi(is, r); }
            break;
        case 0x100 + 0x35:                                                                        /* SQI */
            store_lanes(fs, vu_addr(it, 0), dest);
            backup(in, lo, op);
            if (it) { a = gget((int)it); r = gtemp(); grm(G_LEA, r, (M){ a, -1, 1 }); grr(G_MOVZXW, r, r); set_vi(it, r); }
            break;
        case 0x100 + 0x36:                                                                        /* LQD */
            backup(in, lo, op);
            if (is) { a = gget((int)is); r = gtemp(); grm(G_LEA, r, (M){ a, -1, -1 }); grr(G_MOVZXW, r, r); set_vi(is, r); }
            if (wt && dest) load_lanes(wt, vu_addr(is, 0), dest);
            break;
        case 0x100 + 0x37:                                                                        /* SQD */
            backup(in, lo, op);
            if (it) { a = gget((int)it); r = gtemp(); grm(G_LEA, r, (M){ a, -1, -1 }); grr(G_MOVZXW, r, r); set_vi(it, r); }
            store_lanes(fs, vu_addr(it, 0), dest);
            break;
        case 0x100 + 0x38: case 0x100 + 0x3A: {                                                   /* DIV, RSQRT */
            a = splat(xclamped((int)fs, 8u >> fsf), (int)fsf);
            b = splat(xclamped((int)ft, 8u >> ftf), (int)ftf);
            t = xtemp();
            if (op == 0x100 + 0x3A) {
                vrr(V_MOVD_RX, b, 0, RAX); gshift(0, RAX, 31); gshift(1, RAX, 4); grm(G_MOV_ST, RAX, JM(q_stat));
                vrm(V_ANDPS, b, b, JM(abs));
            } else gmemi(JM(q_stat), 0);
            vrm(V_UCOMISS, b, 0, JM(zero));
            Cold *c = &g_cold[g_ncold++];
            c->jcc = jcc(4); c->num = a; c->den = b; c->kind = op == 0x100 + 0x3A;
            if (c->kind) vrr(V_SQRTSS, b, b, b);
            vrr(V_DIVSS, t, a, b);
            clamp(t);
            vrm(V_MOVSS_ST, t, 0, GM(q_pending));
            c->back = g_out;
            break;
        }
        case 0x100 + 0x39:                                                                        /* SQRT */
            b = splat(xclamped((int)ft, 8u >> ftf), (int)ftf);
            vrr(V_MOVD_RX, b, 0, RAX); gshift(0, RAX, 31); gshift(1, RAX, 4); grm(G_MOV_ST, RAX, JM(q_stat));
            vrm(V_ANDPS, b, b, JM(abs));
            vrr(V_SQRTSS, b, b, b);
            vrm(V_MOVSS_ST, b, 0, GM(q_pending));
            break;
        case 0x100 + 0x3C:                                                                        /* MTIR */
            backup(in, lo, op);
            if (!it) break;
            a = xget((int)fs); r = gtemp();
            vrri(V_PEXTRW, r, 0, a, (int)fsf * 2);
            set_vi(it, r);
            break;
        case 0x100 + 0x3D:                                                                        /* MFIR */
            if (!wt || !dest) break;
            if (is) grr(G_MOVSXW, RAX, gget((int)is)); else gmovi(RAX, 0);
            t = xtemp();
            vrr(V_MOVD_XR, t, 0, RAX);
            vrri(V_PSHUFD, t, 0, t, 0);
            put_lanes((int)wt, t, dest, 0);
            break;
        case 0x100 + 0x40:                                                                        /* RNEXT */
            grm(G_MOV, RAX, GM(r_reg));
            grr(G_MOV, RCX, RAX); gshift(0, RCX, 4);
            grr(G_MOV, RDX, RAX); gshift(0, RDX, 22);
            grr(G_XOR, RCX, RDX); gri(I_AND, RCX, 1);
            grr(G_ADD, RAX, RAX); grr(G_XOR, RAX, RCX);
            gri(I_AND, RAX, 0x7FFFFF); gri(I_OR, RAX, 0x3F800000);
            grm(G_MOV_ST, RAX, GM(r_reg));
            broadcast_lanes(wt, GM(r_reg), dest);
            break;
        case 0x100 + 0x41: broadcast_lanes(wt, GM(r_reg), dest); break;                           /* RGET */
        case 0x100 + 0x42: case 0x100 + 0x43:                                                     /* RINIT, RXOR */
            vrri(V_EXTRACTPS, xget((int)fs), 0, RAX, (int)fsf);
            if (op == 0x100 + 0x43) grm(G_XOR, RAX, GM(r_reg));
            gri(I_AND, RAX, 0x7FFFFF); gri(I_OR, RAX, 0x3F800000);
            grm(G_MOV_ST, RAX, GM(r_reg));
            break;
        case 0x100 + 0x64: broadcast_lanes(wt, GM(p), dest); break;                               /* MFP */
        case 0x100 + 0x68: case 0x100 + 0x69:                                                     /* XTOP, XITOP */
            if (!it) break;
            r = gtemp();
            grm(G_MOV, r, op == 0x100 + 0x68 ? GM(top) : GM(itop));
            gri(I_AND, r, 0x3FF);
            set_vi(it, r);
            break;
        case 0x100 + 0x6C:                                                                        /* XGKICK */
            spill_volatile();
            if (is) grr(G_MOV, RCX, gget((int)is)); else gmovi(RCX, 0);
            spill_volatile();
            call_c((const void *)vu1_xgkick);
            break;
        default:
            if (op >= 0x100 + 0x70 && op <= 0x100 + 0x7E && op != 0x100 + 0x77 && op != 0x100 + 0x7B) { /* EFU */
                r = g_xloc[fs];
                if (r >= 0) xclean_slot(r);
                spill_volatile();
                gmovi(RCX, (uint32_t)op - 0x100u);
                e8(0x48); grm(G_LEA, RDX, xhome((int)fs));
                e8(0x41); e8(0xB8); e32(fsf); /* mov r8d, fsf */
                call_c((const void *)vu1_efu);
                vrm(V_MOVSS_ST, 0, 0, GM(p_pending));
            }
            break; /* B, IBxx (see gen_branch), WAITQ, WAITP: nothing left to do here */
    }
}

/* Value of VI reg as a branch sees it */
static int branch_val(const Ins *in, uint32_t reg, int scratch, int bak_reg) {
    reg &= 15u;
    if (reg == 0) { gmovi(scratch, 0); return scratch; }
    if (in->bak_use && (int)reg == bak_reg) { grm(G_MOV, scratch, JM(bak)); return scratch; }
    return gget((int)reg);
}
/* Host compare for a conditional branch; returns the condition code that means "taken" */
static int gen_compare(const Ins *in, int op, int bak_reg) {
    if (op <= 0x29) {
        int a = branch_val(in, F_S(in->lo), RAX, bak_reg), b = branch_val(in, F_T(in->lo), RCX, bak_reg);
        grr(G_CMP, a, b);
        return op == 0x28 ? 4 : 5;
    }
    int a = branch_val(in, F_S(in->lo), RAX, bak_reg);
    e8(0x66); rexo(a, -1, a); e8(0x85); e8((uint32_t)(0xC0 | (a & 7) << 3 | (a & 7))); /* test r16, r16 */
    return op == 0x2C ? 8 : op == 0x2D ? 15 : op == 0x2E ? 14 : 9;                     /* s, g, le, ns */
}

static uint32_t new_exit(int kind, uint32_t pc, const St *st, uint8_t *patch) {
    if (g_nex == g_capex) {
        g_capex = g_capex ? g_capex * 2u : 4096u;
        g_ex = realloc(g_ex, g_capex * sizeof(Exit));
        if (!g_ex) abort();
    }
    Exit *e = &g_ex[g_nex];
    memset(e, 0, sizeof(*e));
    e->kind = (uint8_t)kind; e->pc = pc & PCM; e->st = *st; e->ctx = g_cur; e->patch = patch;
    return g_nex++;
}
static void exit_stub(uint32_t idx) {
    g_ex[idx].stub = g_out;
    if (g_ex[idx].patch) link_to(g_ex[idx].patch, g_out);
    e8(0xB8); e32(idx);
    link_to(jmp(), g_common_exit);
}

/* The state a block starts with only matters as far as it can be observed there */
static St state_for(uint32_t pc) {
    St s = g_end;
    if (s.bak) {
        Ins n;
        fetch(&n, pc);
        int op = lo_op(&n), used = vi_backup_reg(n.lo, op) == s.bak_reg;
        if (is_cond(op) && ((F_S(n.lo) & 15u) == s.bak_reg || (op <= 0x29 && (F_T(n.lo) & 15u) == s.bak_reg))) used = 1;
        if (op < 0) used = 0;
        if (!used) s.bak = s.bak_reg = 0;
    }
    return s;
}

#ifdef VUJIT_PROFILE
static Block *g_all;
void vu1_jit_profile(void) {
    uint64_t tot = 0, runs = 0;
    for (Block *b = g_all; b; b = b->all) { tot += b->count * b->pairs; runs += b->count; }
    printf("blocks run %llu, pairs %llu\n", (unsigned long long)runs, (unsigned long long)tot);
    for (int k = 0; k < 40; k++) {
        Block *m = NULL;
        for (Block *b = g_all; b; b = b->all) if (!m || b->count * b->pairs > m->count * m->pairs) m = b;
        if (!m) break;
        printf("pc %4u n %2u bytes %5u runs %9llu share %5.2f%%\n", m->pc, m->pairs, m->bytes, (unsigned long long)m->count, 100.0 * (double)(m->count * m->pairs) / (double)tot);
        if (k < 4) { char fn[64]; snprintf(fn, sizeof(fn), "blk%d_%u.bin", k, m->pc); FILE *f = fopen(fn, "wb"); fwrite(m->code, 1, m->bytes, f); fclose(f); }
        m->pairs = 0;
    }
}
#endif

static Block *compile(Ctx *ctx, uint32_t pc, const St *st) {
    g_cur = ctx;
    /* block extent */
    enum { T_FALL, T_BRANCH, T_END, T_HANDOFF } term = T_FALL;
    uint32_t at = pc;
    g_nin = 0;
    while (g_nin < MAX_INS) {
        Ins *a = &g_in[g_nin], *b = &g_in[g_nin + 1];
        fetch(a, at);
        int abr = is_branch_word(a->lo, a->up), ae = a->up >> 30 & 1u;
        if (uses_status(lo_op(a))) { term = T_HANDOFF; break; }
        if (!abr && !ae) { g_nin++; at = (at + 1u) & PCM; continue; }
        fetch(b, at + 1u);
        int bbr = is_branch_word(b->lo, b->up), be = b->up >> 30 & 1u;
        if (ae && be && !abr) { g_nin++; at = (at + 1u) & PCM; continue; } /* the second E bit restarts the countdown */
        if ((abr && (ae || bbr || be)) || (ae && bbr) || uses_status(lo_op(b))) { term = T_HANDOFF; break; }
        g_nin += 2;
        at = (at + 2u) & PCM;
        term = ae ? T_END : T_BRANCH;
        break;
    }
    timing(st);
    place_pushes(&g_mc, 0);
    place_pushes(&g_cc, 1);

    while ((uintptr_t)g_out & 15u) e8(0xCC);
    uint8_t *start = g_out, *guard = NULL;
    cache_reset();
    g_ncold = 0;
    g_i_clean = 0; g_i_sign = -1;
#ifdef VUJIT_PROFILE /* count block executions (vu1_jit_profile) */
    Block *pb = arena_alloc(sizeof(Block));
    e8(0x48); e8(0xB8); e64((uint64_t)(uintptr_t)&pb->count); e8(0x48); e8(0xFF); e8(0x00);
#endif
    if (g_nin) { M m = JM(steps); e8(0x81); modrm_m(5, m); e32((uint32_t)g_nin); guard = jcc(8); } /* sub steps, n; js */

    int cc = -1, late = 0, bak_reg = st->bak_reg, br_op = -1;
    const Ins *br = term == T_BRANCH ? &g_in[g_nin - 2] : NULL;
    if (br) {
        br_op = lo_op(br);
        if (is_cond(br_op)) { /* compare after the delay slot unless it changes an operand */
            const Ins *ds = &g_in[g_nin - 1];
            uint32_t regs = 1u << (F_S(br->lo) & 15u) | (br_op <= 0x29 ? 1u << (F_T(br->lo) & 15u) : 0u);
            late = !(vi_written(ds->lo, lo_op(ds)) & regs) && !(br->bak_use && ds->bak_store);
        }
    }
    int br_bak = 0;
    for (int i = 0; i < g_nin; i++) {
        const Ins *in = &g_in[i];
        int op = lo_op(in);
        UpInfo u = up_info(in);
        if (in->qland) {
            grm(G_MOV, RAX, GM(q_pending)); grm(G_MOV_ST, RAX, GM(q));
            grm(G_MOV, RAX, JM(q_stat)); grm(G_MOV_ST, RAX, JM(di)); grm(G_OR_ST, RAX, JM(di_sticky));
        }
        if (in->pland) { grm(G_MOV, RAX, GM(p_pending)); grm(G_MOV_ST, RAX, GM(p)); }
        for (int k = 0; k < g_mc.nin; k++) if (g_mc.p[k].land == i) {
            int t = xtemp();
            vrm(V_MOVAPS, t, 0, g_mc.p[k].loc);
            accumulate(t);
            xfree(t);
        }
        int res = -1, clip = -1;
        uint32_t clean = 0;
        if (u.out == UP_CLIP) clip = gen_clip(in);
        else if (u.out != UP_NONE) res = gen_upper(in, &u, &clean);
        for (int k = 0; k < NX; k++) if (k != res) { g_x[k].pin = 0; if (g_x[k].ent == E_TEMP) g_x[k].ent = E_NONE; }
        for (int k = 0; k < 16; k++) if (k != clip) { g_g[k].pin = 0; if (g_g[k].ent == E_TEMP) g_g[k].ent = E_NONE; }
        if (in == br) br_bak = bak_reg;
        if (op >= 0) {
            if ((op == 0x100 + 0x6C || op >= 0x100 + 0x70) && op != 0x100 + 0x7B) { /* C call: move the result out of its way */
                if (res >= 0 && res < 6) {
                    for (int k = 6; k < NX; k++) { /* evict one preserved register */
                        if (g_x[k].ent >= 0) { xclean_slot(k); g_xloc[g_x[k].ent] = -1; }
                        g_x[k] = (Slot){ E_TEMP, 0, 1, ++g_use };
                        vrr(V_MOVAPS, k, 0, res);
                        g_x[res] = (Slot){ E_NONE, 0, 0, 0 };
                        res = k;
                        break;
                    }
                }
                if (clip >= R8 && clip <= R11) {
                    if (g_g[R12].ent >= 0) { gclean_slot(R12); g_gloc[g_g[R12].ent] = -1; }
                    g_g[R12] = (Slot){ E_TEMP, 0, 1, ++g_use };
                    grr(G_MOV, R12, clip);
                    g_g[clip] = (Slot){ E_NONE, 0, 0, 0 };
                    clip = R12;
                }
            }
            if (is_cond(op) && !late) {
                int c = gen_compare(in, op, bak_reg);
                e8(0x0F); e8(0x90u | (uint32_t)c); modrm_m(0, JM(cond)); /* setcc [cond] */
            }
            gen_lower(in, op);
            if (in->bak_new) bak_reg = vi_backup_reg(in->lo, op);
        }
        if (in->up >> 31) {
            gmemi(GM(i_reg), in->lo);
            g_i_sign = (int8_t)(in->lo >> 31);
            g_i_clean = (in->lo >> 23 & 0xFFu) != 0xFFu;
        }
        if (res >= 0) put_lanes(u.out == UP_ACC ? E_ACC : (int)u.reg, res, u.dest, clean);
        if (clip >= 0) { gbind(E_CLIP, clip); push_clip(in->clip_id_up, clip); }
        unpin_all();
    }
    move_pushes(&g_mc, 0);
    move_pushes(&g_cc, 1);
    writeback_all();

    uint32_t ex[2]; int nex = 0;
    if (term == T_BRANCH && is_cond(br_op)) {
        uint32_t target = (br->pc + 1u + (uint32_t)((int32_t)((br->lo & 0x7FFu) << 21) >> 21)) & PCM;
        if (late) cc = gen_compare(br, br_op, br_bak);
        else { e8(0x80); modrm_m(7, JM(cond)); e8(0); cc = 5; } /* cmp byte [cond], 0; jne */
        uint8_t *p = jcc(cc);
        St s = state_for(target);
        ex[nex++] = new_exit(EX_LINK, target, &s, p);
        s = state_for(at);
        p = jmp();
        ex[nex++] = new_exit(EX_LINK, at, &s, p);
    } else if (term == T_BRANCH && (br_op == 0x20 || br_op == 0x21)) {
        uint32_t target = (br->pc + 1u + (uint32_t)((int32_t)((br->lo & 0x7FFu) << 21) >> 21)) & PCM;
        St s = state_for(target);
        uint8_t *p = jmp();
        ex[nex++] = new_exit(EX_LINK, target, &s, p);
    } else if (term == T_BRANCH) {
        uint32_t id = new_exit(EX_DYN, 0, &g_end, NULL);
        ex[nex++] = id;
        void **tab = arena_alloc(2048 * sizeof(void *));
        g_ex[id].table = tab;
        grm(G_MOV, RCX, GM(pc));
        e8(0x48); e8(0xB8); e64((uint64_t)(uintptr_t)tab);
        e8(0xFF); e8(0x24); e8(0xC8); /* jmp [rax + rcx*8] */
    } else if (term == T_FALL) {
        St s = state_for(at);
        uint8_t *p = jmp();
        ex[nex++] = new_exit(EX_LINK, at, &s, p);
    } else {
        ex[nex++] = new_exit(term == T_END ? EX_END : EX_HANDOFF, at, &g_end, NULL);
        exit_stub(ex[0]);
    }
    if (term == T_FALL || term == T_BRANCH) for (int k = 0; k < nex; k++) exit_stub(ex[k]);
    if (term == T_BRANCH && g_ex[ex[0]].kind == EX_DYN) for (int k = 0; k < 2048; k++) g_ex[ex[0]].table[k] = g_ex[ex[0]].stub;
    for (int k = 0; k < g_ncold; k++) { /* division by zero: +-Fmax, D (x/0) or I (0/0) */
        const Cold *c = &g_cold[k];
        link_to(c->jcc, g_out);
        vrr(V_MOVD_RX, c->num, 0, RAX);
        vrr(V_MOVD_RX, c->den, 0, RCX); /* RSQRT: already without its sign */
        gmovi(RDX, 0x10);
        e8(0xA9); e32(0x7F800000u); /* test eax, exponent */
        { uint8_t *z; e8(0x74); e8(0); z = g_out; gmovi(RDX, 0x20); z[-1] = (uint8_t)(g_out - z); }
        grm(G_OR_ST, RDX, JM(q_stat));
        grr(G_XOR, RAX, RCX);
        gri(I_AND, RAX, (int32_t)0x80000000u);
        gri(I_OR, RAX, 0x7F7FFFFF);
        grm(G_MOV_ST, RAX, GM(q_pending));
        link_to(jmp(), c->back);
    }
    if (guard) {
        uint32_t id = new_exit(EX_GUARD, pc, st, guard);
        link_to(guard, g_out);
        M m = JM(steps); e8(0x81); modrm_m(0, m); e32((uint32_t)g_nin); /* undo the subtraction */
        g_ex[id].patch = NULL;
        exit_stub(id);
    }
    g_n_blocks++; g_n_pairs += (uint64_t)g_nin;

#ifdef VUJIT_PROFILE
    Block *b = pb;
    b->count = 0; b->pairs = (uint32_t)g_nin; b->bytes = (uint32_t)(g_out - start); b->all = g_all; g_all = b;
#else
    Block *b = arena_alloc(sizeof(Block));
#endif
    b->pc = pc; b->st = *st; b->code = start;
    return b;
}

/* ---- contexts --------------------------------------------------------------------------------- */

static void flush_everything(void) {
    memset(g_ctx, 0, sizeof(g_ctx));
    while (g_arena) { Arena *a = g_arena; g_arena = a->next; free(a); }
    g_nex = 0;
    g_out = g_code_start;
    g_n_flush++;
}
static void make_ranges(Ctx *c) {
    c->nrange = 0;
    for (uint32_t i = 0; i < 2048u; ) {
        if (!c->touched[i >> 5]) { i = (i | 31u) + 1u; continue; }
        if (!(c->touched[i >> 5] >> (i & 31u) & 1u)) { i++; continue; }
        uint32_t s = i;
        while (i < 2048u && (c->touched[i >> 5] >> (i & 31u) & 1u)) i++;
        c->range[c->nrange].at = (uint16_t)s; c->range[c->nrange++].n = (uint16_t)(i - s);
    }
    c->ranges_ok = 1;
}
static int ctx_valid(Ctx *c) {
    if (c->checked_gen == g_vu1_code_gen) return 1;
    if (!c->ranges_ok) make_ranges(c);
    for (int k = 0; k < c->nrange; k++)
        if (memcmp(g_vu1.code + c->range[k].at * 8u, &c->code[c->range[k].at], c->range[k].n * 8u) != 0) return 0;
    c->checked_gen = g_vu1_code_gen;
    return 1;
}
static Ctx *ctx_for(uint32_t pc) {
    Ctx **pp = &g_ctx[pc];
    for (Ctx *c = *pp; c; pp = &c->next, c = c->next) {
        if (!ctx_valid(c)) continue;
        *pp = c->next; c->next = g_ctx[pc]; g_ctx[pc] = c; /* most recent first */
        return c;
    }
    Ctx *c = arena_alloc(sizeof(Ctx));
    memset(c, 0, sizeof(*c));
    c->next = g_ctx[pc]; g_ctx[pc] = c;
    c->checked_gen = g_vu1_code_gen;
    g_n_ctx++;
    return c;
}
static Block *block_for(Ctx *ctx, uint32_t pc, const St *st) {
    uint32_t h = pc * 0x9E3779B1u;
    uint32_t w[sizeof(St) / 4u];
    memcpy(w, st, sizeof(w));
    for (unsigned k = 0; k < sizeof(St) / 4u; k++) h = (h ^ w[k]) * 0x01000193u;
    h = (h ^ h >> 15) & (CTX_HASH - 1u);
    for (Block *b = ctx->hash[h]; b; b = b->next) if (b->pc == pc && memcmp(&b->st, st, sizeof(St)) == 0) return b;
    Block *b = compile(ctx, pc, st);
    b->next = ctx->hash[h]; ctx->hash[h] = b;
    return b;
}

/* ---- run --------------------------------------------------------------------------------------- */

static __m128 set4(uint32_t v) { return _mm_castsi128_ps(_mm_set1_epi32((int)v)); }

static int jit_init(void) {
    const char *e = getenv("MOH_VU_JIT");
    unsigned a, b, c, d;
    if (e && *e == '0') return 0;
    if (!__get_cpuid(1, &a, &b, &c, &d) || !(c & (1u << 28)) || !(c & (1u << 27))) { printf("[VUJIT] no AVX: using the interpreter\n"); return 0; }
    g_buf = VirtualAlloc(NULL, CODE_BYTES, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
    if (!g_buf) { printf("[VUJIT] no executable memory: using the interpreter\n"); return 0; }
    e = getenv("MOH_VU_JIT_CHECK"); g_check = e && *e && *e != '0';
    e = getenv("MOH_VU_JIT_STATS"); g_stats = e && *e && *e != '0';
    J.one = _mm_set1_ps(1.0f); J.sign = set4(0x80000000u); J.abs = set4(0x7FFFFFFFu); J.fmax = set4(0x7F7FFFFFu);
    J.nfmax = set4(0xFF7FFFFFu); J.two31 = _mm_set1_ps(2147483648.0f); J.norm = set4(0x007FFFFFu);
    static const float s[4] = { 1.0f, 16.0f, 4096.0f, 32768.0f };
    for (int i = 0; i < 4; i++) { J.scale_f[i] = _mm_set1_ps(s[i]); J.scale_i[i] = _mm_set1_ps(1.0f / s[i]); }

    /* uint32_t enter(code): saves the preserved registers, loads the bases and the accumulators */
    static const uint8_t push[] = { 0x53, 0x55, 0x56, 0x57, 0x41, 0x54, 0x41, 0x55, 0x41, 0x56, 0x41, 0x57 };
    static const uint8_t pop[]  = { 0x41, 0x5F, 0x41, 0x5E, 0x41, 0x5D, 0x41, 0x5C, 0x5F, 0x5E, 0x5D, 0x5B, 0xC3 };
    g_out = g_buf;
    g_enter = (uint32_t (*)(const uint8_t *))(uintptr_t)g_out;
    for (unsigned i = 0; i < sizeof(push); i++) e8(push[i]);
    e8(0x48); e8(0x81); e8(0xEC); e32(0xC8); /* sub rsp: 32 shadow + 10 xmm, 16-byte aligned */
    for (int i = 6; i < 16; i++) vrm(V_MOVAPS_ST, i, 0, (M){ RSP, -1, 0x20 + (i - 6) * 16 });
    e8(0x48); e8(0xBB); e64((uint64_t)(uintptr_t)&g_vu1 + (uint64_t)RBX_OFF);
    e8(0x48); e8(0xBD); e64((uint64_t)(uintptr_t)&J + 128u);
    vrm(V_MOVAPS, XS, 0, JM(acc_or)); vrm(V_MOVAPS, XH, 0, JM(acc_max)); vrm(V_MOVAPS, XL, 0, JM(acc_min));
    e8(0xFF); e8(0xE1); /* jmp rcx */
    g_common_exit = g_out;
    vrm(V_MOVAPS_ST, XS, 0, JM(acc_or)); vrm(V_MOVAPS_ST, XH, 0, JM(acc_max)); vrm(V_MOVAPS_ST, XL, 0, JM(acc_min));
    for (int i = 6; i < 16; i++) vrm(V_MOVAPS, i, 0, (M){ RSP, -1, 0x20 + (i - 6) * 16 });
    e8(0x48); e8(0x81); e8(0xC4); e32(0xC8);
    for (unsigned i = 0; i < sizeof(pop); i++) e8(pop[i]);
    g_code_start = g_out;
    g_out_end = g_buf + CODE_BYTES - CODE_MARGIN;
    printf("[VUJIT] VU1 recompiler on\n");
    return 1;
}
int vu1_jit_enabled(void) { if (g_on < 0) g_on = jit_init(); return g_on; }

void vu1_jit_print_stats(void) {
    printf("[VUJIT] runs=%llu executed=%llu contexts=%llu blocks=%llu pairs=%llu code=%u KB misses=%llu handoffs=%llu interpreted=%llu flushes=%llu mismatches=%llu\n",
           (unsigned long long)g_n_runs, (unsigned long long)g_n_steps, (unsigned long long)g_n_ctx, (unsigned long long)g_n_blocks, (unsigned long long)g_n_pairs,
           (unsigned)((g_out - g_buf) >> 10), (unsigned long long)g_n_miss, (unsigned long long)g_n_handoff, (unsigned long long)g_n_interp,
           (unsigned long long)g_n_flush, (unsigned long long)g_n_bad);
    fflush(stdout);
}

/* Vector whose MAC flags are mac; 0 if there is none */
static int mac_to_vec(uint32_t mac, __m128 *out) {
    uint32_t v[4];
    if (mac & ~0xF0FFu) return 0;
    for (int l = 0; l < 4; l++) {
        uint32_t b = mac >> (3 - l), z = b & 1u, s = b >> 4 & 1u, o = b >> 12 & 1u;
        if (z && o) return 0;
        v[l] = s << 31 | (z ? 0u : o ? 0x7F800000u : 0x3F800000u);
    }
    memcpy(out, v, 16);
    return 1;
}
static uint32_t sticky_bits(__m128 o, __m128 mx, __m128 mn) { /* Z S U O */
    uint32_t r = _mm_movemask_ps(o) ? 2u : 0u, a[4], b[4];
    memcpy(a, &mx, 16); memcpy(b, &mn, 16);
    for (int l = 0; l < 4; l++) { if (a[l] >= 0xFF000000u) r |= 8u; if (b[l] == 0) r |= 1u; }
    return r;
}

/* Bring g_vu1 to the state an interpreter would have at this point of the run */
static void materialize(const St *s, uint32_t stat_base) {
    uint32_t base = stat_base | J.di | J.di_sticky << 6;
    uint32_t mac = vuf_mac(J.mac_vis, 15), clip = g_vu1.clip_flags;
    uint32_t acc = sticky_bits(J.acc_or, J.acc_max, J.acc_min);
    const uint64_t now = 256;
    g_vu1.cycle = now;
    g_vu1.mac_flags = g_vu1.mac_int = mac;
    g_vu1.stat_int = g_vu1.status_flags = base | acc << 6 | vuf_mac_status(mac);
    g_vu1.flag_head = g_vu1.flag_cnt = 0;
    for (int m = 0, c = 0; m < s->nmac || c < s->nclip; ) {
        int tm = m < s->nmac ? s->mac[m] : 99, tc = c < s->nclip ? s->clip[c] : 99, t = tm < tc ? tm : tc;
        if (tm == t) {
            mac = vuf_mac(J.mac_pend[m++], 15);
            acc |= vuf_mac_status(mac);
        }
        while (c < s->nclip && s->clip[c] == t) clip = J.clip_pend[c++];
        Vu1FlagEntry *e = &g_vu1.flag_pipe[g_vu1.flag_cnt++];
        e->ready = now + (uint64_t)t; e->mac = mac; e->clip = clip;
        e->stat = base | acc << 6 | vuf_mac_status(mac);
        g_vu1.mac_int = mac; g_vu1.stat_int = e->stat;
    }
    g_vu1.q_busy = s->q != 0; g_vu1.q_ready = now + s->q; g_vu1.q_stat = J.q_stat;
    g_vu1.p_busy = s->p != 0; g_vu1.p_ready = now + s->p;
    for (int r = 0; r < 32; r++) for (int l = 0; l < 4; l++) { uint32_t v = s->vf[r] >> (l * 2) & 3u; g_vu1.vf_ready[r][l] = v ? (uint32_t)now + v + 1u : 0u; }
    for (int r = 0; r < 16; r++) g_vu1.vi_ready[r] = s->vi[r] ? (uint32_t)now + s->vi[r] : 0u;
    g_vu1.vi_bak_cycles = s->bak; g_vu1.vi_bak_reg = s->bak_reg; g_vu1.vi_bak_val = (uint16_t)J.bak;
}

/* All results land at the end of a run */
static void finish(const St *s, uint32_t stat_base) {
    __m128 o = J.acc_or, mx = J.acc_max, mn = J.acc_min;
    for (int k = 0; k < s->nmac; k++) {
        __m128i v = _mm_castps_si128(J.mac_pend[k]);
        uint32_t a[4], x[4], n[4];
        __m128i dbl = _mm_add_epi32(v, v);
        o = _mm_or_ps(o, J.mac_pend[k]);
        memcpy(a, &dbl, 16); memcpy(x, &mx, 16); memcpy(n, &mn, 16);
        for (int l = 0; l < 4; l++) { if (a[l] > x[l]) x[l] = a[l]; if (a[l] < n[l]) n[l] = a[l]; }
        memcpy(&mx, x, 16); memcpy(&mn, n, 16);
    }
    g_n_steps += VU1_MAX_STEPS - (uint32_t)J.steps;
    if (s->q) { g_vu1.q = g_vu1.q_pending; J.di = J.q_stat; J.di_sticky |= J.q_stat; }
    if (s->p) g_vu1.p = g_vu1.p_pending;
    uint32_t mac = vuf_mac(s->nmac ? J.mac_pend[s->nmac - 1] : J.mac_vis, 15);
    g_vu1.mac_int = g_vu1.mac_flags = mac;
    g_vu1.stat_int = g_vu1.status_flags = stat_base | J.di | J.di_sticky << 6 | sticky_bits(o, mx, mn) << 6 | vuf_mac_status(mac);
    g_vu1.clip_flags = g_vu1.clip_int;
    g_vu1.q_busy = g_vu1.p_busy = 0;
    g_vu1.flag_head = g_vu1.flag_cnt = 0;
    g_vu1.vi_bak_cycles = 0;
}

static int run(void) {
    /* The entry state must be one that a finished run leaves behind */
    uint32_t stat = g_vu1.stat_int;
    __m128i ax = _mm_and_si128(_mm_castps_si128(_mm_loadu_ps(g_vu1.acc.f)), _mm_set1_epi32(0x7F800000));
    if (g_vu1.flag_cnt || g_vu1.q_busy || g_vu1.p_busy || g_vu1.mac_int != g_vu1.mac_flags || stat != g_vu1.status_flags ||
        g_vu1.clip_int != g_vu1.clip_flags || g_vu1.clip_int > 0xFFFFFFu || stat > 0xFFFu || (stat & 15u) != vuf_mac_status(g_vu1.mac_int) ||
        (vuf_f2u(g_vu1.q) & 0x7F800000u) == 0x7F800000u || _mm_movemask_epi8(_mm_cmpeq_epi32(ax, _mm_set1_epi32(0x7F800000))) ||
        !mac_to_vec(g_vu1.mac_int, &J.mac_vis)) {
        g_n_interp++;
        return 0;
    }
    J.di = stat & 0x30u; J.di_sticky = 0;
    uint32_t stat_base = stat & 0xFC0u;
    J.acc_or = J.acc_max = _mm_setzero_ps();
    J.acc_min = set4(0xFFFFFFFFu);
    J.steps = (int32_t)VU1_MAX_STEPS;
    _mm_storeu_ps(g_vu1.vf[0].f, _mm_setr_ps(0.0f, 0.0f, 0.0f, 1.0f));
    g_vu1.vi[0] = 0;

    static const St st0;
    uint32_t pc = g_vu1.pc & PCM, entry = pc;
    if (g_out > g_out_end) flush_everything();
    Ctx *ctx = ctx_for(entry);
    Block *b = block_for(ctx, pc, &st0);
    for (;;) {
        uint32_t id = g_enter(b->code);
        Exit *e = &g_ex[id];
        St s = e->st;
        int kind = e->kind;
        if (kind == EX_END) { g_vu1.pc = e->pc; finish(&s, stat_base); return 1; }
        if (kind == EX_HANDOFF || kind == EX_GUARD) {
            g_n_handoff++;
            g_vu1.pc = e->pc;
            materialize(&s, stat_base);
            vu1_interp(VU1_MAX_STEPS - (uint32_t)J.steps);
            return 1;
        }
        g_n_miss++;
        pc = kind == EX_DYN ? g_vu1.pc : e->pc;
        if (g_out > g_out_end) { flush_everything(); ctx = ctx_for(entry); b = block_for(ctx, pc, &s); continue; }
        if (kind == EX_DYN) s = (g_cur = ctx, g_end = s, state_for(pc));
        b = block_for(ctx, pc, &s);
        e = &g_ex[id]; /* compile() may have moved the table */
        if (kind == EX_DYN) e->table[pc] = b->code; else link_to(e->patch, b->code);
    }
}

/* ---- self check --------------------------------------------------------------------------------- */

static int differs(const Vu1State *a, const Vu1State *b, char *what, size_t n) {
    int bad = 0;
    what[0] = 0;
#define CMP(f) if (memcmp(&a->f, &b->f, sizeof(a->f)) != 0) { bad = 1; if (strlen(what) + 16 < n) { strcat(what, " " #f); } }
    CMP(mem) CMP(vf) CMP(acc) CMP(vi) CMP(q) CMP(p) CMP(i_reg) CMP(r_reg) CMP(mac_flags) CMP(status_flags) CMP(clip_flags)
    CMP(mac_int) CMP(stat_int) CMP(clip_int) CMP(pc)
#undef CMP
    return bad;
}
uint64_t vu1_jit_mismatches(void) { return g_n_bad; }
int g_vu1_kick_mute;           /* xgkick: hash the packet instead of sending it */
uint64_t g_vu1_kick_hash;

int vu1_jit_run(void) {
    g_n_runs++;
    if (g_stats && (g_n_runs & 0xFFFFu) == 0) vu1_jit_print_stats();
    if (!g_check) return run();
    static Vu1State before, want;
    uint32_t start = g_vu1.pc;
    uint64_t kicks = g_vu1.xgkick_count, h;
    before = g_vu1;
    g_vu1_kick_mute = 1; g_vu1_kick_hash = 0;
    int done = run();
    h = g_vu1_kick_hash;
    want = g_vu1;            /* the JIT's result */
    g_vu1 = before;
    g_vu1_kick_mute = 2;     /* the interpreter's packets are hashed and sent */
    g_vu1_kick_hash = 0;
    g_vu1.xgkick_count = kicks;
    g_vu1.cycle = 0;
    memset(g_vu1.vf_ready, 0, sizeof(g_vu1.vf_ready));
    memset(g_vu1.vi_ready, 0, sizeof(g_vu1.vi_ready));
    memset(&g_vu1.vf[0], 0, 16); g_vu1.vf[0].f[3] = 1.0f; g_vu1.vi[0] = 0;
    vu1_interp(0);
    g_vu1_kick_mute = 0;
    char what[256];
    if (done && (differs(&want, &g_vu1, what, sizeof(what)) | (h != g_vu1_kick_hash))) {
        g_n_bad++;
        if (g_n_bad <= 50) printf("[VUJIT] MISMATCH run=%llu start=%u steps=%d end=%u/%u:%s%s\n", (unsigned long long)g_n_runs, start, (int)VU1_MAX_STEPS - J.steps, want.pc, g_vu1.pc, what, h != g_vu1_kick_hash ? " packets" : "");
        fflush(stdout);
    }
    return 1;
}
