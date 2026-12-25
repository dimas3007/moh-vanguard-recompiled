/* IOP emulation for EA's SND9 IOP driver (cdrom0:\IOP\SNDDRV.IRX, "SND_Library_EE_Driver").
 *
 * Why: the game's EE sound library (SND9 V9.06) splits the work between EE and IOP:
 * - Sample banks (.abk) are uploaded to SPU2 RAM and played on SPU2 hardware voices. Every
 *   sound tick the EE DMAs a 0xAF0-byte voice-parameter block to the IOP, and SNDDRV turns it
 *   into libsd calls (key on/off, pitch, volume, ADSR).
 * - Streams (music .mus = EA SCHl EALayer3 44.1 kHz stereo, .ast) are decoded and mixed on the
 *   EE (software mixer state at 0x0064B830, uses scratchpad + SPR DMA), converted to s16 and
 *   DMAed to the IOP each tick; SNDDRV plays them through the SPU2 core0 input (sceSdBlockTrans,
 *   0x1000-byte looping buffer, 512 frames per half).
 * SNDDRV paces everything: on each half-buffer interrupt it answers with SIF command 1 (a
 * 0x240-byte status block copied to EE RAM plus the IOP address for the next transfer), which
 * wakes the EE sound thread. Rather than re-deriving that private protocol, this file runs the
 * real SNDDRV.IRX on a small R3000A interpreter, and implements the IOP kernel/library calls it
 * imports (thbase, sifcmd, libsd, ...). libsd calls go to the SPU2 mixer in spu2.c, whose
 * output is the game's audio.
 *
 * Model:
 * - One host thread: everything runs on the EE game thread, from hle_sif_pump_iop().
 * - IOP time advances with the SPU2 output: iop_advance renders audio up to the wall clock
 *   (plus a small lead) in chunks that end on the core-input block transfer's half-buffer
 *   boundaries (512 frames at 48 kHz, 93.75 Hz, the "SNDDRV tick"), raises libsd's transfer
 *   interrupt there, and runs the IOP threads until they all block. After each tick it waits
 *   for the EE sound thread's answer (SIF DMA) before rendering the next one; the kernel's
 *   interrupt poll runs several tick/answer rounds when it falls behind.
 * - Threads are cooperative with priority preemption at library calls. Interrupt handlers,
 *   SIF command handlers and RPC server functions run as nested calls on a separate stack.
 * - EE -> IOP data: sceSifSetDma copies into g_iop_ram; the SND RPC (sid 0x00534E44) calls the
 *   registered server function synchronously. IOP -> EE: sceSifSendCmd copies its payload to
 *   EE RAM and queues the packet for the EE's command handler (dispatched in sif.c). */
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <ctype.h>
#include <stdarg.h>
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include "ee_ctx.h"
#include "ee_mem.h"
#include "iso9660.h"
#include "iop.h"
#include "moh_clock.h"
#include "spu2.h"
#include "audio.h"

uint8_t g_iop_ram[IOP_RAM_SIZE];
static uint8_t g_iop_scratch[0x400];

#define MOD_BASE      0x001C0000u
#define HEAP_START    0x00070000u
#define HEAP_END      0x001C0000u
#define MAGIC_RET     0x0FFFFFF0u
#define MAGIC_EXIT    0x0FFFFFE0u

static int g_log = -1;
static int iop_log(void) {
    if (g_log < 0) { const char *e = getenv("MOH_AUDIO_LOG"); g_log = e ? atoi(e) : 0; if (e && !*e) g_log = 1; }
    return g_log;
}

int iop_enabled(void) {
    static int en = -1;
    if (en < 0) { const char *e = getenv("MOH_AUDIO_IOP"); en = e ? atoi(e) != 0 : 1; }
    return en;
}

/* ---------------------------------------------------------------- memory */
static uint32_t g_bad_access = 0;
static inline uint8_t *iop_ptr(uint32_t a) {
    a &= 0x1FFFFFFFu;
    if (a < IOP_RAM_SIZE) return &g_iop_ram[a];
    if (a >= 0x1F800000u && a < 0x1F800400u) return &g_iop_scratch[a - 0x1F800000u];
    if (g_bad_access++ < 16) printf("[IOP] unmapped access 0x%08X\n", a);
    return NULL;
}
static inline uint32_t rd32(uint32_t a) { uint8_t *p = iop_ptr(a & ~3u); uint32_t v = 0; if (p) memcpy(&v, p, 4); return v; }
static inline uint16_t rd16(uint32_t a) { uint8_t *p = iop_ptr(a & ~1u); uint16_t v = 0; if (p) memcpy(&v, p, 2); return v; }
static inline uint8_t  rd8(uint32_t a)  { uint8_t *p = iop_ptr(a); return p ? *p : 0; }
static inline void wr32(uint32_t a, uint32_t v) { uint8_t *p = iop_ptr(a & ~3u); if (p) memcpy(p, &v, 4); }
static inline void wr16(uint32_t a, uint16_t v) { uint8_t *p = iop_ptr(a & ~1u); if (p) memcpy(p, &v, 2); }
static inline void wr8(uint32_t a, uint8_t v)   { uint8_t *p = iop_ptr(a); if (p) *p = v; }

/* ---------------------------------------------------------------- heap (first fit) */
#define MAX_BLOCKS 512
static struct { uint32_t addr, size; int used; } g_blk[MAX_BLOCKS];
static int g_nblk = 0;

static void heap_init(void) {
    g_nblk = 1;
    g_blk[0].addr = HEAP_START; g_blk[0].size = HEAP_END - HEAP_START; g_blk[0].used = 0;
}

uint32_t iop_heap_alloc(uint32_t size) {
    if (g_nblk == 0) heap_init();
    size = (size + 0xFFu) & ~0xFFu;
    if (!size) size = 0x100;
    for (int i = 0; i < g_nblk; i++) {
        if (g_blk[i].used || g_blk[i].size < size) continue;
        if (g_blk[i].size > size && g_nblk < MAX_BLOCKS) {
            memmove(&g_blk[i + 2], &g_blk[i + 1], (size_t)(g_nblk - i - 1) * sizeof(g_blk[0]));
            g_nblk++;
            g_blk[i + 1].addr = g_blk[i].addr + size;
            g_blk[i + 1].size = g_blk[i].size - size;
            g_blk[i + 1].used = 0;
            g_blk[i].size = size;
        }
        g_blk[i].used = 1;
        memset(&g_iop_ram[g_blk[i].addr], 0, g_blk[i].size);
        return g_blk[i].addr;
    }
    printf("[IOP] heap exhausted (want 0x%X)\n", size);
    return 0;
}

void iop_heap_free(uint32_t addr) {
    for (int i = 0; i < g_nblk; i++) {
        if (g_blk[i].addr != addr || !g_blk[i].used) continue;
        g_blk[i].used = 0;
        if (i + 1 < g_nblk && !g_blk[i + 1].used) {
            g_blk[i].size += g_blk[i + 1].size;
            memmove(&g_blk[i + 1], &g_blk[i + 2], (size_t)(g_nblk - i - 2) * sizeof(g_blk[0]));
            g_nblk--;
        }
        if (i > 0 && !g_blk[i - 1].used) {
            g_blk[i - 1].size += g_blk[i].size;
            memmove(&g_blk[i], &g_blk[i + 1], (size_t)(g_nblk - i - 1) * sizeof(g_blk[0]));
            g_nblk--;
        }
        return;
    }
}

/* ---------------------------------------------------------------- CPU */
typedef struct { uint32_t r[32], hi, lo, pc, npc; } Cpu;

typedef void (*HleFn)(Cpu *c);
typedef struct { uint32_t addr; HleFn fn; const char *name; } Stub;
#define MAX_STUBS 96
static Stub g_stubs[MAX_STUBS];
static int g_nstubs = 0;
static uint32_t g_stub_lo = 0xFFFFFFFFu, g_stub_hi = 0;
static uint32_t g_gp = 0;

enum { TS_FREE = 0, TS_DORMANT, TS_READY, TS_SLEEP, TS_DELAY, TS_EXITED };
#define MAX_TH 8
typedef struct {
    int state, prio;
    Cpu cpu;
    uint32_t entry, stack, stack_size, wakeups;
    uint64_t delay_until;
} Thread;
static Thread g_th[MAX_TH];
static int g_cur = 0;               /* current thread (depth 0) */
static int g_depth = 0;             /* nested call depth (interrupt / handler / rpc) */
static int g_resched = 0;
static int g_intr_off = 0;          /* CpuSuspendIntr state */
static int g_in_irq = 0;
static uint32_t g_pending_irq = 0;  /* libsd transfer interrupts: bit = channel */
static uint32_t g_sd_handler[2], g_sd_harg[2];
static uint32_t g_nest_sp = 0;
static uint64_t g_time_us = 0;
static uint64_t g_total_frames = 0;
static int g_loaded = 0;
/* Set when a sound tick was handed to the EE; cleared when the EE answers with SIF DMA.
 * On hardware the EE sound thread (priority 6) answers within microseconds, long before the
 * next SPU2 half-buffer boundary; here it only runs once the game thread yields, so rendering
 * waits for the answer (up to EE_WAIT_MS) to keep consecutive ticks in order. */
static int g_wait_ee = 0;
static LARGE_INTEGER g_wait_since;
#define EE_WAIT_MS 40
static uint32_t g_n_ee_timeout = 0;
static double g_ee_wait_sum_ms = 0.0, g_ee_wait_max_ms = 0.0;
static uint32_t g_n_ee_wait = 0;
static uint64_t g_dropped_frames = 0;
static uint32_t g_gap_n = 0, g_pump_calls = 0;
static double g_gap_ms = 0.0, g_gap_max = 0.0;
static EEContext *g_ee = NULL;
static uint32_t g_n_sendcmd = 0, g_n_irq = 0, g_n_sd = 0, g_n_kon = 0, g_n_setdma = 0;

/* SIF state */
#define MAX_CMD 32
static uint32_t g_cmd_handler[MAX_CMD], g_cmd_data[MAX_CMD];
static struct { uint32_t sid, func, buff; } g_rpc[4];
static uint32_t g_dma_id = 1;
static uint32_t g_iop_cmd_pkt = 0;   /* IOP buffer for EE->IOP command packets */
static int g_rpc_thread = 0;         /* thread woken when an RPC request arrives */

#define MAX_EE_PKTS 128
static struct { uint32_t cid, size; uint8_t data[0x80]; } g_ee_pkt[MAX_EE_PKTS];
static int g_ee_pkt_head = 0, g_ee_pkt_count = 0;

static void run_cpu(Cpu *c, int is_thread);

static uint32_t iop_call(uint32_t func, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3) {
    Cpu c;
    memset(&c, 0, sizeof(c));
    c.r[4] = a0; c.r[5] = a1; c.r[6] = a2; c.r[7] = a3;
    c.r[28] = g_gp;
    c.r[29] = g_nest_sp - 0x20u;
    c.r[31] = MAGIC_RET;
    c.pc = func; c.npc = func + 4;
    uint32_t saved_sp = g_nest_sp;
    g_nest_sp -= 0x1000u;
    g_depth++;
    run_cpu(&c, 0);
    g_depth--;
    g_nest_sp = saved_sp;
    return c.r[2];
}

static void deliver_irqs(void) {
    if (g_in_irq || g_intr_off) return;
    while (g_pending_irq) {
        int ch = (g_pending_irq & 1u) ? 0 : 1;
        g_pending_irq &= ~(1u << ch);
        if (!g_sd_handler[ch]) continue;
        g_in_irq = 1;
        g_n_irq++;
        iop_call(g_sd_handler[ch], (uint32_t)ch, g_sd_harg[ch], 0, 0);
        g_in_irq = 0;
    }
}

static int stub_find(uint32_t pc) {
    if (pc < g_stub_lo || pc > g_stub_hi) return -1;
    for (int i = 0; i < g_nstubs; i++) if (g_stubs[i].addr == pc) return i;
    return -1;
}

static void cpu_fault(Cpu *c, const char *why, uint32_t ins) {
    printf("[IOP] %s at pc=0x%08X ins=0x%08X ra=0x%08X depth=%d thread=%d\n", why, c->pc, ins, c->r[31], g_depth, g_cur);
    if (g_depth == 0 && g_cur) g_th[g_cur].state = TS_EXITED;
    c->pc = MAGIC_RET;
}

static void run_cpu(Cpu *c, int is_thread) {
    uint64_t steps = 0;
    for (;;) {
        uint32_t pc = c->pc;
        if (pc == MAGIC_RET) return;
        if (pc == MAGIC_EXIT) {
            if (is_thread) { g_th[g_cur].state = TS_EXITED; }
            c->pc = MAGIC_RET;
            return;
        }
        int si = stub_find(pc);
        if (si >= 0) {
            c->pc = c->r[31];
            c->npc = c->pc + 4;
            g_stubs[si].fn(c);
            if (!g_intr_off && !g_in_irq) deliver_irqs();
            if (is_thread && (g_th[g_cur].state != TS_READY || g_resched)) return;
            continue;
        }
        if (++steps > 200000000ull) {
            printf("[IOP] instruction budget exceeded at pc=0x%08X (depth %d)\n", pc, g_depth);
            if (!is_thread) c->pc = MAGIC_RET;
            return;
        }
        uint32_t ins = rd32(pc);
        uint32_t npc = c->npc;
        c->pc = npc;
        c->npc = npc + 4;
        uint32_t op = ins >> 26, rs = (ins >> 21) & 31, rt = (ins >> 16) & 31, rd = (ins >> 11) & 31;
        uint32_t sa = (ins >> 6) & 31, fn = ins & 63;
        uint32_t imm = ins & 0xFFFF;
        int32_t simm = (int16_t)imm;
        uint32_t *R = c->r;
#define WR(r_, v_) do { if (r_) R[r_] = (uint32_t)(v_); } while (0)
#define BR(cond_) do { if (cond_) c->npc = pc + 4 + ((uint32_t)simm << 2); } while (0)
        switch (op) {
        case 0x00:
            switch (fn) {
            case 0x00: WR(rd, R[rt] << sa); break;
            case 0x02: WR(rd, R[rt] >> sa); break;
            case 0x03: WR(rd, (uint32_t)((int32_t)R[rt] >> sa)); break;
            case 0x04: WR(rd, R[rt] << (R[rs] & 31)); break;
            case 0x06: WR(rd, R[rt] >> (R[rs] & 31)); break;
            case 0x07: WR(rd, (uint32_t)((int32_t)R[rt] >> (R[rs] & 31))); break;
            case 0x08: c->npc = R[rs]; break;
            case 0x09: { uint32_t t = R[rs]; WR(rd, pc + 8); c->npc = t; break; }
            case 0x0C: cpu_fault(c, "syscall", ins); return;
            case 0x0D: cpu_fault(c, "break", ins); return;
            case 0x10: WR(rd, c->hi); break;
            case 0x11: c->hi = R[rs]; break;
            case 0x12: WR(rd, c->lo); break;
            case 0x13: c->lo = R[rs]; break;
            case 0x18: { int64_t p = (int64_t)(int32_t)R[rs] * (int32_t)R[rt]; c->lo = (uint32_t)p; c->hi = (uint32_t)((uint64_t)p >> 32); break; }
            case 0x19: { uint64_t p = (uint64_t)R[rs] * R[rt]; c->lo = (uint32_t)p; c->hi = (uint32_t)(p >> 32); break; }
            case 0x1A: {
                int32_t n = (int32_t)R[rs], d = (int32_t)R[rt];
                if (d == 0) { c->lo = n >= 0 ? 0xFFFFFFFFu : 1u; c->hi = (uint32_t)n; }
                else if (n == INT32_MIN && d == -1) { c->lo = (uint32_t)n; c->hi = 0; }
                else { c->lo = (uint32_t)(n / d); c->hi = (uint32_t)(n % d); }
                break;
            }
            case 0x1B: {
                uint32_t n = R[rs], d = R[rt];
                if (d == 0) { c->lo = 0xFFFFFFFFu; c->hi = n; } else { c->lo = n / d; c->hi = n % d; }
                break;
            }
            case 0x20: case 0x21: WR(rd, R[rs] + R[rt]); break;
            case 0x22: case 0x23: WR(rd, R[rs] - R[rt]); break;
            case 0x24: WR(rd, R[rs] & R[rt]); break;
            case 0x25: WR(rd, R[rs] | R[rt]); break;
            case 0x26: WR(rd, R[rs] ^ R[rt]); break;
            case 0x27: WR(rd, ~(R[rs] | R[rt])); break;
            case 0x2A: WR(rd, (int32_t)R[rs] < (int32_t)R[rt]); break;
            case 0x2B: WR(rd, R[rs] < R[rt]); break;
            default: cpu_fault(c, "bad SPECIAL", ins); return;
            }
            break;
        case 0x01: {
            int32_t v = (int32_t)R[rs];
            int link = (rt & 0x1E) == 0x10;
            int taken = (rt & 1) ? (v >= 0) : (v < 0);
            if (link) R[31] = pc + 8;
            BR(taken);
            break;
        }
        case 0x02: c->npc = (pc & 0xF0000000u) | ((ins & 0x3FFFFFFu) << 2); break;
        case 0x03: R[31] = pc + 8; c->npc = (pc & 0xF0000000u) | ((ins & 0x3FFFFFFu) << 2); break;
        case 0x04: BR(R[rs] == R[rt]); break;
        case 0x05: BR(R[rs] != R[rt]); break;
        case 0x06: BR((int32_t)R[rs] <= 0); break;
        case 0x07: BR((int32_t)R[rs] > 0); break;
        case 0x08: case 0x09: WR(rt, R[rs] + (uint32_t)simm); break;
        case 0x0A: WR(rt, (int32_t)R[rs] < simm); break;
        case 0x0B: WR(rt, R[rs] < (uint32_t)simm); break;
        case 0x0C: WR(rt, R[rs] & imm); break;
        case 0x0D: WR(rt, R[rs] | imm); break;
        case 0x0E: WR(rt, R[rs] ^ imm); break;
        case 0x0F: WR(rt, imm << 16); break;
        case 0x10: /* COP0 */
            if (rs == 0x00) WR(rt, 0);          /* mfc0 */
            else if (rs == 0x04) { }             /* mtc0 */
            else if (rs == 0x10) { }             /* rfe */
            else { cpu_fault(c, "bad COP0", ins); return; }
            break;
        case 0x20: WR(rt, (int32_t)(int8_t)rd8(R[rs] + simm)); break;
        case 0x21: WR(rt, (int32_t)(int16_t)rd16(R[rs] + simm)); break;
        case 0x22: {
            uint32_t a = R[rs] + simm, m = rd32(a & ~3u), v = R[rt];
            switch (a & 3) { case 0: v = (v & 0x00FFFFFFu) | (m << 24); break; case 1: v = (v & 0x0000FFFFu) | (m << 16); break;
                             case 2: v = (v & 0x000000FFu) | (m << 8); break; default: v = m; break; }
            WR(rt, v);
            break;
        }
        case 0x23: WR(rt, rd32(R[rs] + simm)); break;
        case 0x24: WR(rt, rd8(R[rs] + simm)); break;
        case 0x25: WR(rt, rd16(R[rs] + simm)); break;
        case 0x26: {
            uint32_t a = R[rs] + simm, m = rd32(a & ~3u), v = R[rt];
            switch (a & 3) { case 0: v = m; break; case 1: v = (v & 0xFF000000u) | (m >> 8); break;
                             case 2: v = (v & 0xFFFF0000u) | (m >> 16); break; default: v = (v & 0xFFFFFF00u) | (m >> 24); break; }
            WR(rt, v);
            break;
        }
        case 0x28: wr8(R[rs] + simm, (uint8_t)R[rt]); break;
        case 0x29: wr16(R[rs] + simm, (uint16_t)R[rt]); break;
        case 0x2A: {
            uint32_t a = R[rs] + simm, m = rd32(a & ~3u), v = R[rt];
            switch (a & 3) { case 0: m = (m & 0xFFFFFF00u) | (v >> 24); break; case 1: m = (m & 0xFFFF0000u) | (v >> 16); break;
                             case 2: m = (m & 0xFF000000u) | (v >> 8); break; default: m = v; break; }
            wr32(a & ~3u, m);
            break;
        }
        case 0x2B: wr32(R[rs] + simm, R[rt]); break;
        case 0x2E: {
            uint32_t a = R[rs] + simm, m = rd32(a & ~3u), v = R[rt];
            switch (a & 3) { case 0: m = v; break; case 1: m = (m & 0x000000FFu) | (v << 8); break;
                             case 2: m = (m & 0x0000FFFFu) | (v << 16); break; default: m = (m & 0x00FFFFFFu) | (v << 24); break; }
            wr32(a & ~3u, m);
            break;
        }
        case 0x32: case 0x3A: break;             /* lwc2/swc2: no GTE on this path */
        default: cpu_fault(c, "bad opcode", ins); return;
        }
#undef WR
#undef BR
    }
}

/* ---------------------------------------------------------------- threads */
static int pick_ready(void) {
    int best = 0;
    for (int i = 1; i < MAX_TH; i++) {
        if (g_th[i].state != TS_READY) continue;
        if (!best || g_th[i].prio < g_th[best].prio) best = i;
    }
    return best;
}

static void make_ready(int tid) {
    g_th[tid].state = TS_READY;
    if (g_depth > 0 || g_th[g_cur].state != TS_READY || g_th[tid].prio < g_th[g_cur].prio) g_resched = 1;
}

static void iop_schedule(void) {
    for (int guard = 0; guard < 4096; guard++) {
        deliver_irqs();
        for (int i = 1; i < MAX_TH; i++)
            if (g_th[i].state == TS_DELAY && g_th[i].delay_until <= g_time_us) g_th[i].state = TS_READY;
        int t = pick_ready();
        if (!t) return;
        g_cur = t;
        g_resched = 0;
        run_cpu(&g_th[t].cpu, 1);
        if (g_th[t].state == TS_EXITED && iop_log()) printf("[IOP] thread %d exited\n", t);
    }
    printf("[IOP] scheduler guard hit (busy threads?)\n");
}

/* ---------------------------------------------------------------- HLE: helpers */
static uint32_t arg(Cpu *c, int i) { return i < 4 ? c->r[4 + i] : rd32(c->r[29] + 0x10u + 4u * (uint32_t)(i - 4)); }

static void iop_format(Cpu *c, int fmt_arg, char *out, size_t out_sz) {
    uint32_t fp = arg(c, fmt_arg);
    int ai = fmt_arg + 1;
    size_t o = 0;
    for (int guard = 0; guard < 512 && o + 1 < out_sz; guard++) {
        char ch = (char)rd8(fp++);
        if (!ch) break;
        if (ch != '%') { out[o++] = ch; continue; }
        char spec[16]; int si = 0; spec[si++] = '%';
        for (;;) {
            ch = (char)rd8(fp++);
            if (!ch) break;
            if (si < 14) spec[si++] = ch;
            if (strchr("diuxXcsp%", ch)) break;
        }
        spec[si] = 0;
        char tmp[256];
        if (ch == 's') {
            char s[128]; uint32_t sp = arg(c, ai++); int k = 0;
            while (k < 127 && rd8(sp + (uint32_t)k)) { s[k] = (char)rd8(sp + (uint32_t)k); k++; }
            s[k] = 0;
            snprintf(tmp, sizeof(tmp), spec, s);
        } else if (ch == '%') {
            strcpy(tmp, "%");
        } else {
            snprintf(tmp, sizeof(tmp), spec, arg(c, ai++));
        }
        for (char *p = tmp; *p && o + 1 < out_sz; p++) out[o++] = *p;
    }
    out[o] = 0;
}

/* ---------------------------------------------------------------- HLE: sysmem/intrman/loadcore */
static void h_AllocSysMemory(Cpu *c) { c->r[2] = iop_heap_alloc(c->r[5]); }
static void h_FreeSysMemory(Cpu *c)  { iop_heap_free(c->r[4]); c->r[2] = 0; }
static void h_Kprintf(Cpu *c) {
    char buf[512];
    iop_format(c, 0, buf, sizeof(buf));
    printf("[IOP-SNDDRV] %s", buf);
    if (!strchr(buf, '\n')) printf("\n");
    c->r[2] = 0;
}
static void h_CpuSuspendIntr(Cpu *c) { if (c->r[4]) wr32(c->r[4], (uint32_t)g_intr_off); g_intr_off = 1; c->r[2] = 0; }
static void h_CpuResumeIntr(Cpu *c)  { g_intr_off = (int)c->r[4] ? 1 : 0; c->r[2] = 0; }
static void h_nop0(Cpu *c)           { c->r[2] = 0; }

/* ---------------------------------------------------------------- HLE: sysclib */
static void h_look_ctype(Cpu *c) {
    int ch = (int)(c->r[4] & 0xFF), v = 0;
    if (isupper(ch)) v |= 0x01;
    if (islower(ch)) v |= 0x02;
    if (isdigit(ch)) v |= 0x04;
    if (isspace(ch)) v |= 0x08;
    if (ispunct(ch)) v |= 0x10;
    if (iscntrl(ch)) v |= 0x20;
    if (isxdigit(ch)) v |= 0x40;
    if (ch == ' ') v |= 0x80;
    c->r[2] = (uint32_t)v;
}
static void h_memset(Cpu *c) {
    uint32_t d = c->r[4], n = c->r[6];
    uint8_t v = (uint8_t)c->r[5];
    for (uint32_t i = 0; i < n; i++) wr8(d + i, v);
    c->r[2] = d;
}
static void h_sprintf(Cpu *c) {
    char buf[512];
    iop_format(c, 1, buf, sizeof(buf));
    uint32_t d = c->r[4];
    size_t n = strlen(buf);
    for (size_t i = 0; i <= n; i++) wr8(d + (uint32_t)i, (uint8_t)buf[i]);
    c->r[2] = (uint32_t)n;
}
static void h_strncpy(Cpu *c) {
    uint32_t d = c->r[4], s = c->r[5], n = c->r[6], i = 0;
    for (; i < n; i++) { uint8_t b = rd8(s + i); wr8(d + i, b); if (!b) break; }
    for (; i < n; i++) wr8(d + i, 0);
    c->r[2] = d;
}

/* ---------------------------------------------------------------- HLE: thbase */
static void h_CreateThread(Cpu *c) {
    uint32_t p = c->r[4];
    for (int i = 2; i < MAX_TH; i++) {
        if (g_th[i].state != TS_FREE) continue;
        Thread *t = &g_th[i];
        memset(t, 0, sizeof(*t));
        t->entry = rd32(p + 8);
        t->stack_size = rd32(p + 12);
        t->prio = (int)rd32(p + 16);
        t->stack = iop_heap_alloc(t->stack_size);
        t->state = TS_DORMANT;
        if (iop_log()) printf("[IOP] CreateThread %d entry=0x%08X stack=0x%X prio=%d\n", i, t->entry, t->stack_size, t->prio);
        c->r[2] = (uint32_t)i;
        return;
    }
    c->r[2] = (uint32_t)-400;
}
static void h_StartThread(Cpu *c) {
    int tid = (int)c->r[4];
    if (tid <= 0 || tid >= MAX_TH || g_th[tid].state != TS_DORMANT) { c->r[2] = (uint32_t)-1; return; }
    Thread *t = &g_th[tid];
    memset(&t->cpu, 0, sizeof(t->cpu));
    t->cpu.pc = t->entry; t->cpu.npc = t->entry + 4;
    t->cpu.r[4] = c->r[5];
    t->cpu.r[28] = g_gp;
    t->cpu.r[29] = (t->stack + t->stack_size - 0x10u) & ~0xFu;
    t->cpu.r[31] = MAGIC_EXIT;
    make_ready(tid);
    c->r[2] = 0;
}
static void h_GetThreadId(Cpu *c) { c->r[2] = (uint32_t)g_cur; }
static void h_SleepThread(Cpu *c) {
    c->r[2] = 0;
    Thread *t = &g_th[g_cur];
    if (t->wakeups) { t->wakeups--; return; }
    if (g_depth > 0) { printf("[IOP] SleepThread in nested context ignored\n"); return; }
    t->state = TS_SLEEP;
}
static void wakeup(int tid) {
    if (tid <= 0 || tid >= MAX_TH) return;
    Thread *t = &g_th[tid];
    if (t->state == TS_SLEEP) make_ready(tid);
    else if (t->state != TS_FREE && t->state != TS_EXITED && t->state != TS_DORMANT) t->wakeups++;
}
static void h_WakeupThread(Cpu *c) { wakeup((int)c->r[4]); c->r[2] = 0; }
static void h_DelayThread(Cpu *c) {
    c->r[2] = 0;
    if (g_depth > 0) return;
    Thread *t = &g_th[g_cur];
    t->delay_until = g_time_us + c->r[4];
    t->state = TS_DELAY;
}
static void h_GetSystemTime(Cpu *c) {
    uint64_t clk = g_time_us * 36864ull / 1000ull;
    wr32(c->r[4], (uint32_t)clk);
    wr32(c->r[4] + 4, (uint32_t)(clk >> 32));
    c->r[2] = 0;
}
static void h_SysClock2USec(Cpu *c) {
    uint64_t clk = (uint64_t)rd32(c->r[4]) | ((uint64_t)rd32(c->r[4] + 4) << 32);
    uint64_t us = clk * 1000ull / 36864ull;
    if (c->r[5]) wr32(c->r[5], (uint32_t)(us / 1000000ull));
    if (c->r[6]) wr32(c->r[6], (uint32_t)(us % 1000000ull));
    c->r[2] = 0;
}

/* ---------------------------------------------------------------- HLE: sifcmd / sifman */
static void h_SetCmdBuffer(Cpu *c) { c->r[2] = 0; }
static void h_AddCmdHandler(Cpu *c) {
    uint32_t cid = c->r[4] & 0x7FFFFFFFu;
    if (cid < MAX_CMD) { g_cmd_handler[cid] = c->r[5]; g_cmd_data[cid] = c->r[6]; }
    if (iop_log()) printf("[IOP] AddCmdHandler cid=%u handler=0x%08X\n", cid, c->r[5]);
    c->r[2] = 0;
}
static void h_SendCmd(Cpu *c) {
    uint32_t cid = c->r[4], pkt = c->r[5], psize = c->r[6], src = c->r[7];
    uint32_t dst = arg(c, 4), size = arg(c, 5);
    if (size && src && dst && g_ee) {
        uint8_t *d = ee_ptr(g_ee, dst);
        if (d && src + size <= IOP_RAM_SIZE && (dst & 0x1FFFFFFFu) + size <= EE_RAM_SIZE) memcpy(d, &g_iop_ram[src], size);
    }
    if (psize > 0x80) psize = 0x80;
    uint8_t buf[0x80];
    for (uint32_t i = 0; i < psize; i++) buf[i] = rd8(pkt + i);
    uint32_t hdr0 = (psize & 0xFFu) | (size << 8);
    memcpy(buf + 0, &hdr0, 4);
    memcpy(buf + 4, &dst, 4);
    memcpy(buf + 8, &cid, 4);
    iop_queue_ee_packet(cid, buf, psize);
    g_n_sendcmd++;
    c->r[2] = g_dma_id++;
    if (!g_dma_id) g_dma_id = 1;
}
static void h_RegisterRpc(Cpu *c) {
    uint32_t sid = c->r[5];
    for (int i = 0; i < 4; i++) {
        if (g_rpc[i].sid == 0 || g_rpc[i].sid == sid) {
            g_rpc[i].sid = sid; g_rpc[i].func = c->r[6]; g_rpc[i].buff = c->r[7];
            break;
        }
    }
    if (iop_log()) printf("[IOP] RegisterRpc sid=0x%08X func=0x%08X buff=0x%08X\n", sid, c->r[6], c->r[7]);
    c->r[2] = 0;
}
static void h_GetNextRequest(Cpu *c) { c->r[2] = 0; }
static void wakeup(int tid);
static void h_SetRpcQueue(Cpu *c) { g_rpc_thread = (int)c->r[5]; c->r[2] = 0; }
static void h_DmaStat(Cpu *c) { c->r[2] = (uint32_t)-1; }

/* ---------------------------------------------------------------- HLE: libsd */
static void h_SdInit(Cpu *c) { sd_init(); c->r[2] = 0; }
static void h_SdSetParam(Cpu *c) { sd_set_param(c->r[4] & 0xFFFF, c->r[5] & 0xFFFF); c->r[2] = 0; }
static void h_SdGetParam(Cpu *c) { c->r[2] = sd_get_param(c->r[4] & 0xFFFF); }
static void h_SdSetSwitch(Cpu *c) { g_n_sd++; if (((c->r[4] >> 8) & 0xFF) == 0x15) g_n_kon++; sd_set_switch(c->r[4] & 0xFFFF, c->r[5]); c->r[2] = 0; }
static void h_SdSetAddr(Cpu *c) { sd_set_addr(c->r[4] & 0xFFFF, c->r[5]); c->r[2] = 0; }
static void h_SdGetAddr(Cpu *c) { c->r[2] = sd_get_addr(c->r[4] & 0xFFFF); }
static void h_SdSetCoreAttr(Cpu *c) { sd_set_core_attr(c->r[4] & 0xFFFF, c->r[5]); c->r[2] = 0; }
static void h_SdVoiceTrans(Cpu *c) {
    uint32_t ch = c->r[4] & 1, mode = c->r[5], iop = c->r[6] & 0x1FFFFFu, spu = c->r[7] & (SPU2_RAM_SIZE - 1);
    uint32_t size = arg(c, 4);
    if (iop + size > IOP_RAM_SIZE) size = IOP_RAM_SIZE - iop;
    if (spu + size > SPU2_RAM_SIZE) size = SPU2_RAM_SIZE - spu;
    if ((mode & 3) == 1) memcpy(&g_iop_ram[iop], &g_spu_ram[spu], size);
    else memcpy(&g_spu_ram[spu], &g_iop_ram[iop], size);
    if (iop_log() >= 2) printf("[IOP] VoiceTrans ch=%u mode=%u iop=0x%X spu=0x%X size=0x%X\n", ch, mode, iop, spu, size);
    g_pending_irq |= 1u << ch;
    c->r[2] = size;
}
static void h_SdBlockTrans(Cpu *c) {
    uint32_t ch = c->r[4] & 1, mode = c->r[5], iop = c->r[6] & 0x1FFFFFu, size = c->r[7];
    if (iop_log()) printf("[IOP] BlockTrans ch=%u mode=0x%X iop=0x%X size=0x%X\n", ch, mode, iop, size);
    if ((mode & 3) == 2) spu2_block_stop((int)ch);
    else if ((mode & 3) == 0) spu2_block_start((int)ch, iop, size, (mode & 0x10) != 0);
    c->r[2] = 0;
}
static void h_SdBlockTransStatus(Cpu *c) { c->r[2] = spu2_block_status((int)(c->r[4] & 1)); }
static void h_SdSetTransIntrHandler(Cpu *c) {
    uint32_t ch = c->r[4] & 1;
    uint32_t old = g_sd_handler[ch];
    g_sd_handler[ch] = c->r[5];
    g_sd_harg[ch] = c->r[6];
    c->r[2] = old;
}

typedef struct { const char *lib; int num; HleFn fn; const char *name; } ImportDef;
static const ImportDef k_imports[] = {
    { "libsd", 4, h_SdInit, "sceSdInit" },           { "libsd", 5, h_SdSetParam, "sceSdSetParam" },
    { "libsd", 6, h_SdGetParam, "sceSdGetParam" },   { "libsd", 7, h_SdSetSwitch, "sceSdSetSwitch" },
    { "libsd", 9, h_SdSetAddr, "sceSdSetAddr" },     { "libsd", 10, h_SdGetAddr, "sceSdGetAddr" },
    { "libsd", 11, h_SdSetCoreAttr, "sceSdSetCoreAttr" },
    { "libsd", 17, h_SdVoiceTrans, "sceSdVoiceTrans" }, { "libsd", 18, h_SdBlockTrans, "sceSdBlockTrans" },
    { "libsd", 20, h_SdBlockTransStatus, "sceSdBlockTransStatus" },
    { "libsd", 23, h_nop0, "sceSdSetEffectAttr" },   { "libsd", 26, h_SdSetTransIntrHandler, "sceSdSetTransIntrHandler" },
    { "sysmem", 4, h_AllocSysMemory, "AllocSysMemory" }, { "sysmem", 5, h_FreeSysMemory, "FreeSysMemory" },
    { "sysmem", 14, h_Kprintf, "Kprintf" },
    { "intrman", 17, h_CpuSuspendIntr, "CpuSuspendIntr" }, { "intrman", 18, h_CpuResumeIntr, "CpuResumeIntr" },
    { "loadcore", 5, h_nop0, "FlushDcache" },
    { "sifcmd", 4, h_nop0, "sceSifInitCmd" },        { "sifcmd", 8, h_SetCmdBuffer, "sceSifSetCmdBuffer" },
    { "sifcmd", 10, h_AddCmdHandler, "sceSifAddCmdHandler" }, { "sifcmd", 12, h_SendCmd, "sceSifSendCmd" },
    { "sifcmd", 13, h_SendCmd, "isceSifSendCmd" },   { "sifcmd", 17, h_RegisterRpc, "sceSifRegisterRpc" },
    { "sifcmd", 19, h_SetRpcQueue, "sceSifSetRpcQueue" },   { "sifcmd", 20, h_GetNextRequest, "sceSifGetNextRequest" },
    { "sifcmd", 21, h_nop0, "sceSifExecRequest" },
    { "sifman", 8, h_DmaStat, "sceSifDmaStat" },
    { "sysclib", 8, h_look_ctype, "look_ctype_table" }, { "sysclib", 14, h_memset, "memset" },
    { "sysclib", 19, h_sprintf, "sprintf" },         { "sysclib", 27, h_strncpy, "strncpy" },
    { "thbase", 4, h_CreateThread, "CreateThread" }, { "thbase", 6, h_StartThread, "StartThread" },
    { "thbase", 20, h_GetThreadId, "GetThreadId" },  { "thbase", 24, h_SleepThread, "SleepThread" },
    { "thbase", 25, h_WakeupThread, "WakeupThread" }, { "thbase", 26, h_WakeupThread, "iWakeupThread" },
    { "thbase", 33, h_DelayThread, "DelayThread" },  { "thbase", 34, h_GetSystemTime, "GetSystemTime" },
    { "thbase", 40, h_SysClock2USec, "SysClock2USec" },
};

static void h_unknown(Cpu *c) {
    printf("[IOP] unimplemented import called (ra=0x%08X)\n", c->r[31]);
    c->r[2] = 0;
}

/* ---------------------------------------------------------------- IRX loader */
static int load_irx(const uint8_t *d, size_t len, uint32_t base, uint32_t *entry_out) {
    if (len < 0x100 || memcmp(d, "\x7F" "ELF", 4) != 0) return -1;
    uint32_t shoff, phoff; uint16_t shnum, phnum;
    memcpy(&phoff, d + 28, 4); memcpy(&shoff, d + 32, 4);
    memcpy(&phnum, d + 44, 2); memcpy(&shnum, d + 48, 2);
    uint32_t iopmod_off = 0, load_off = 0, filesz = 0, memsz = 0;
    for (int i = 0; i < phnum; i++) {
        uint32_t ph[8];
        memcpy(ph, d + phoff + 32u * (uint32_t)i, 32);
        if (ph[0] == 0x70000080u) iopmod_off = ph[1];
        else if (ph[0] == 1) { load_off = ph[1]; filesz = ph[4]; memsz = ph[5]; }
    }
    if (!filesz || base + memsz > IOP_RAM_SIZE) return -1;
    memset(&g_iop_ram[base], 0, memsz);
    memcpy(&g_iop_ram[base], d + load_off, filesz);
    uint32_t entry = 0, gp = 0;
    if (iopmod_off) { memcpy(&entry, d + iopmod_off + 4, 4); memcpy(&gp, d + iopmod_off + 8, 4); }
    /* relocations */
    for (int i = 0; i < shnum; i++) {
        uint32_t sh[10];
        memcpy(sh, d + shoff + 40u * (uint32_t)i, 40);
        if (sh[1] != 9) continue;
        uint32_t pend[64]; int npend = 0;
        for (uint32_t k = 0; k < sh[5] / 8u; k++) {
            uint32_t off, info;
            memcpy(&off, d + sh[4] + 8u * k, 4);
            memcpy(&info, d + sh[4] + 8u * k + 4, 4);
            uint32_t a = base + off, typ = info & 0xFF;
            uint32_t w = rd32(a);
            switch (typ) {
                case 2: wr32(a, w + base); break;
                case 4: wr32(a, (w & 0xFC000000u) | ((((w & 0x3FFFFFFu) << 2) + base) >> 2 & 0x3FFFFFFu)); break;
                case 5: if (npend < 64) pend[npend++] = a; break;
                case 6: {
                    int32_t lo = (int16_t)(w & 0xFFFF);
                    for (int p = 0; p < npend; p++) {
                        uint32_t hw = rd32(pend[p]);
                        uint32_t val = ((hw & 0xFFFFu) << 16) + (uint32_t)lo + base;
                        wr32(pend[p], (hw & 0xFFFF0000u) | (((val + 0x8000u) >> 16) & 0xFFFFu));
                    }
                    npend = 0;
                    wr32(a, (w & 0xFFFF0000u) | ((uint32_t)(lo + (int32_t)base) & 0xFFFFu));
                    break;
                }
                default: printf("[IOP] unsupported relocation type %u\n", typ); break;
            }
        }
    }
    /* import stubs: 0x41E00000 header, then "jr $ra; addiu $0,$0,N" pairs */
    for (uint32_t a = base; a + 0x20 < base + filesz; a += 4) {
        if (rd32(a) != 0x41E00000u) continue;
        char lib[9] = { 0 };
        for (int k = 0; k < 8; k++) lib[k] = (char)rd8(a + 12 + (uint32_t)k);
        uint32_t j = a + 20;
        while (rd32(j) == 0x03E00008u && g_nstubs < MAX_STUBS) {
            int num = (int)(rd32(j + 4) & 0xFFFF);
            Stub *s = &g_stubs[g_nstubs++];
            s->addr = j; s->fn = h_unknown; s->name = "?";
            for (size_t q = 0; q < sizeof(k_imports) / sizeof(k_imports[0]); q++) {
                if (strcmp(k_imports[q].lib, lib) == 0 && k_imports[q].num == num) { s->fn = k_imports[q].fn; s->name = k_imports[q].name; }
            }
            if (s->fn == h_unknown) printf("[IOP] import %s.%d not implemented\n", lib, num);
            if (j < g_stub_lo) g_stub_lo = j;
            if (j > g_stub_hi) g_stub_hi = j;
            j += 8;
        }
    }
    g_gp = gp + base;
    *entry_out = entry + base;
    return 0;
}

/* ---------------------------------------------------------------- public API */
int iop_snd_active(void) { return g_loaded; }

void iop_snd_load(void) {
    if (g_loaded || !iop_enabled()) return;
    uint32_t lba = 0, size = 0;
    if (iso_find("cdrom0:\\IOP\\SNDDRV.IRX;1", &lba, &size) != 0 || size == 0 || size > 0x40000) {
        printf("[IOP] SNDDRV.IRX not found on disc; audio disabled\n");
        return;
    }
    uint8_t *buf = (uint8_t *)malloc(((size + 2047u) & ~2047u));
    if (!buf) return;
    iso_read_sectors(lba, (size + 2047u) / 2048u, buf);
    if (g_nblk == 0) heap_init();
    uint32_t entry = 0;
    if (load_irx(buf, size, MOD_BASE, &entry) != 0) {
        printf("[IOP] SNDDRV.IRX load failed\n");
        free(buf);
        return;
    }
    free(buf);
    uint32_t nest = iop_heap_alloc(0x8000);
    g_nest_sp = nest + 0x8000u;
    g_iop_cmd_pkt = iop_heap_alloc(0x100);
    sd_init();
    /* Thread 1 runs the module entry point, like the loader thread on a real IOP. */
    Thread *t = &g_th[1];
    memset(t, 0, sizeof(*t));
    t->prio = 64;
    t->stack_size = 0x1000;
    t->stack = iop_heap_alloc(t->stack_size);
    t->entry = entry;
    t->state = TS_DORMANT;
    t->cpu.pc = entry; t->cpu.npc = entry + 4;
    t->cpu.r[28] = g_gp;
    t->cpu.r[29] = t->stack + t->stack_size - 0x10u;
    t->cpu.r[31] = MAGIC_EXIT;
    t->state = TS_READY;
    g_loaded = 1;
    printf("[IOP] SNDDRV.IRX loaded at 0x%06X (entry 0x%06X, gp 0x%06X, %d imports); IOP sound driver running\n",
           MOD_BASE, entry, g_gp, g_nstubs);
    iop_schedule();
}

int iop_rpc_call(uint32_t sid, uint32_t fn, EEContext *ctx, uint32_t send, uint32_t ssize, uint32_t recv, uint32_t rsize) {
    if (!g_loaded) return 0;
    for (int i = 0; i < 4; i++) {
        if (g_rpc[i].sid != sid || !g_rpc[i].func) continue;
        g_ee = ctx;
        uint32_t buff = g_rpc[i].buff;
        if (send && ssize && buff && buff + ssize <= IOP_RAM_SIZE) {
            uint8_t *s = ee_ptr(ctx, send);
            if (s) memcpy(&g_iop_ram[buff], s, ssize);
        }
        if (iop_log()) printf("[IOP] RPC sid=0x%08X fn=%u size=%u\n", sid, fn, ssize);
        uint32_t ret = iop_call(g_rpc[i].func, fn, buff, ssize, 0);
        if (g_rpc_thread) wakeup(g_rpc_thread);   /* sifcmd wakes the queue thread per request */
        if (recv && rsize && ret && (ret & 0x1FFFFFu) + rsize <= IOP_RAM_SIZE) {
            uint8_t *r = ee_ptr(ctx, recv);
            if (r) memcpy(r, &g_iop_ram[ret & 0x1FFFFFu], rsize);
        }
        iop_schedule();
        return 1;
    }
    return 0;
}

void iop_ee_set_dma(EEContext *ctx, uint32_t list, uint32_t count) {
    if (!g_loaded) return;
    for (uint32_t i = 0; i < count && i < 32; i++) {
        uint32_t e = list + i * 16u;
        uint32_t src = ee_rd32(ctx, e), dst = ee_rd32(ctx, e + 4), size = ee_rd32(ctx, e + 8);
        dst &= 0x1FFFFFFFu;
        if (dst < 0x1000u || dst + size > IOP_RAM_SIZE || size > 0x100000u) continue;
        uint8_t *s = ee_ptr(ctx, src);
        if (s) memcpy(&g_iop_ram[dst], s, size);
        g_n_setdma++;
        if (g_wait_ee) {
            LARGE_INTEGER f, n;
            f.QuadPart = moh_clock_freq(); n.QuadPart = moh_clock_now();
            double ms = (double)(n.QuadPart - g_wait_since.QuadPart) * 1000.0 / (double)f.QuadPart;
            g_ee_wait_sum_ms += ms; g_n_ee_wait++;
            if (ms > g_ee_wait_max_ms) g_ee_wait_max_ms = ms;
        }
        g_wait_ee = 0;
    }
}

void iop_queue_ee_packet(uint32_t cid, const uint8_t *pkt, uint32_t psize) {
    if (g_ee_pkt_count >= MAX_EE_PKTS) { printf("[IOP] EE packet queue full\n"); return; }
    int idx = (g_ee_pkt_head + g_ee_pkt_count) % MAX_EE_PKTS;
    g_ee_pkt[idx].cid = cid;
    g_ee_pkt[idx].size = psize;
    memcpy(g_ee_pkt[idx].data, pkt, psize);
    g_ee_pkt_count++;
}

int iop_pop_ee_packet(uint32_t *cid, uint8_t *buf, uint32_t *psize) {
    if (!g_ee_pkt_count) return 0;
    *cid = g_ee_pkt[g_ee_pkt_head].cid;
    *psize = g_ee_pkt[g_ee_pkt_head].size;
    memcpy(buf, g_ee_pkt[g_ee_pkt_head].data, *psize);
    g_ee_pkt_head = (g_ee_pkt_head + 1) % MAX_EE_PKTS;
    g_ee_pkt_count--;
    return 1;
}

/* Advance IOP/SPU2 time to the wall clock. Returns the number of frames rendered. */
/* Audio clock: SPU2 output runs AUDIO_LEAD frames ahead of the wall clock so the device
 * buffer covers host stalls; after a stall longer than AUDIO_MAX_BEHIND the backlog is
 * skipped (the device just plays less; the rendered stream itself stays continuous). */
#define AUDIO_LEAD       4800u    /* 100 ms: covers the waveOut queue (40 ms) plus host stalls */
#define AUDIO_MAX_BEHIND 12000u   /* 250 ms */
static LARGE_INTEGER g_clk_freq, g_clk_base;
static uint64_t g_frames_done = 0;

static uint64_t audio_target(LARGE_INTEGER now) {
    if (g_clk_freq.QuadPart == 0) { g_clk_freq.QuadPart = moh_clock_freq(); g_clk_base = now; }
    return (uint64_t)((now.QuadPart - g_clk_base.QuadPart) * (double)SPU2_RATE / (double)g_clk_freq.QuadPart) + AUDIO_LEAD;
}

int iop_tick_due(void) {
    if (!g_loaded || g_wait_ee || g_ee_pkt_count) return 0;
    LARGE_INTEGER now;
    now.QuadPart = moh_clock_now();
    return g_frames_done + 512u <= audio_target(now);
}

int iop_advance(EEContext *ctx, int max_chunks) {
    LARGE_INTEGER freq;
    if (!g_loaded) return 0;
    g_ee = ctx;
    LARGE_INTEGER now;
    now.QuadPart = moh_clock_now();
    uint64_t target = audio_target(now);
    freq = g_clk_freq;
    {   /* debug: gaps between pump calls (host time spent without servicing the IOP) */
        static LARGE_INTEGER last;
        if (last.QuadPart) {
            double ms = (double)(now.QuadPart - last.QuadPart) * 1000.0 / (double)freq.QuadPart;
            if (ms > 40.0) { g_gap_n++; g_gap_ms += ms; }
            if (ms > g_gap_max) g_gap_max = ms;
        }
        last = now;
        g_pump_calls++;
    }
    if (target > g_frames_done + AUDIO_MAX_BEHIND) {
        g_dropped_frames += target - AUDIO_MAX_BEHIND - g_frames_done;
        g_frames_done = target - AUDIO_MAX_BEHIND;
    }
    int rendered = 0;
    int16_t buf[2048 * 2];
    if (g_wait_ee) {
        static LARGE_INTEGER wfreq;
        if (!wfreq.QuadPart) wfreq.QuadPart = moh_clock_freq();
        if ((now.QuadPart - g_wait_since.QuadPart) * 1000 < (LONGLONG)EE_WAIT_MS * wfreq.QuadPart) return 0;
        g_wait_ee = 0;   /* EE too slow: carry on rather than stall the audio clock */
        g_n_ee_timeout++;
    }
    for (int n = 0; n < max_chunks; n++) {
        int chunk = 512;
        if (spu2_block_active(0)) { int f = spu2_frames_to_irq(0); if (f > 0 && f < chunk) chunk = f; }
        if (spu2_block_active(1)) { int f = spu2_frames_to_irq(1); if (f > 0 && f < chunk) chunk = f; }
        if (g_frames_done + (uint64_t)chunk > target) break;
        uint32_t irq = spu2_render(buf, chunk, g_iop_ram);
        audio_push(buf, chunk);
        g_frames_done += (uint64_t)chunk;
        g_total_frames += (uint64_t)chunk;
        g_time_us = g_total_frames * 1000000ull / SPU2_RATE;
        g_pending_irq |= irq;
        iop_schedule();
        rendered += chunk;
        if (g_ee_pkt_count) {           /* let the EE answer each tick before rendering the next */
            g_wait_ee = 1;
            g_wait_since = now;
            break;
        }
    }
    static uint64_t next_dump = 48000u * 5u;
    if (iop_log() && g_total_frames >= next_dump) {
        next_dump = g_total_frames + 48000u * 5u;
        printf("[IOP] stats: sendcmd=%u irq=%u setswitch=%u kon=%u ee_setdma=%u ee_wait avg=%.2fms max=%.1fms timeouts=%u dropped=%llu\n",
               g_n_sendcmd, g_n_irq, g_n_sd, g_n_kon, g_n_setdma,
               g_n_ee_wait ? g_ee_wait_sum_ms / g_n_ee_wait : 0.0, g_ee_wait_max_ms, g_n_ee_timeout, (unsigned long long)g_dropped_frames);
        printf("[IOP] pump calls=%u gaps>40ms=%u (%.0f ms total) max gap=%.0f ms\n", g_pump_calls, g_gap_n, g_gap_ms, g_gap_max);
        if (iop_log() >= 2) iop_debug_dump();
        const char *dd = getenv("MOH_AUDIO_DUMPDIR");
        if (dd) {
            char path[512];
            snprintf(path, sizeof(path), "%s/iop_ram.bin", dd);
            FILE *f = fopen(path, "wb"); if (f) { fwrite(g_iop_ram, 1, IOP_RAM_SIZE, f); fclose(f); }
            snprintf(path, sizeof(path), "%s/spu_ram.bin", dd);
            f = fopen(path, "wb"); if (f) { fwrite(g_spu_ram, 1, SPU2_RAM_SIZE, f); fclose(f); }
        }
    }
    return rendered;
}

void iop_debug_dump(void) {
    printf("[IOP] time=%llu us frames=%llu threads:", (unsigned long long)g_time_us, (unsigned long long)g_total_frames);
    for (int i = 1; i < MAX_TH; i++) if (g_th[i].state) printf(" %d:%d(pc=%08X)", i, g_th[i].state, g_th[i].cpu.pc);
    printf("\n");
    spu2_debug_dump();
}
