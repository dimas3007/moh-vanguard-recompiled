#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include "ee_mem.h"
#include "gs.h"
#include "vif0.h"
#include "vif1.h"
#include "vu1.h"
#include "ipu.h"

/* Guest EE RAM (32 MB) and scratchpad (16 KB); main() points ctx->ram / ctx->spr here. */
__attribute__((aligned(4096))) uint8_t g_ee_ram[EE_RAM_SIZE];
__attribute__((aligned(4096))) uint8_t g_ee_spr[EE_SPR_SIZE];

/* DMAC channel registers (VIF1 = 0x10009000, GIF = 0x1000A000) */
typedef struct {
    uint32_t chcr, madr, qwc, tadr, asr0, asr1;
} DmaChan;

static DmaChan g_dma_vif0, g_dma_vif1, g_dma_gif;

/* VU local memories in the EE map: VU0 code/data, VU1 code/data */
static uint8_t *vu_mem_ptr(uint32_t phys) {
    uint32_t o = phys & 0xFFFFu;
    if (o < 0x1000u) return g_vu0_code + (o & ~3u);
    if (o >= 0x4000u && o < 0x5000u) return (uint8_t *)g_vu0_mem + ((o - 0x4000u) & ~3u);
    if (o >= 0x8000u && o < 0xC000u) return g_vu1.code + ((o - 0x8000u) & ~3u);
    if (o >= 0xC000u) return (uint8_t *)g_vu1.mem + ((o - 0xC000u) & ~3u);
    return NULL;
}
uint32_t g_dmac_stat = 0;

/* DMAC channels 8 (fromSPR, 0x1000D000) and 9 (toSPR, 0x1000D400), run synchronously when
 * CHCR.STR is set. EA Sound's thread (0x0036C700) saves the scratchpad with fromSPR, borrows
 * it, then restores it with toSPR (0x0036B600 / 0x0036B6A8). Without these transfers the
 * sound thread, which preempts the main thread, wipes the main thread's scratchpad data: the
 * level-start A* open list at 0x70000000 (fn_0023A230) then pops garbage and crashes. */
typedef struct { uint32_t chcr, madr, qwc, tadr, sadr; } SprDmaChan;
static SprDmaChan g_dma_spr[2]; /* [0] = ch8 fromSPR, [1] = ch9 toSPR */

static void spr_dma_copy(EEContext *ctx, int to_spr, uint32_t madr, uint32_t sadr, uint32_t qwc) {
    for (uint32_t i = 0; i < qwc; i++) {
        uint32_t ma = (madr + i * 16u) & ~15u;
        /* MADR bit 31 selects the scratchpad for any DMA channel (PCSX2 dmaGetAddr) */
        uint8_t *m = (ma & 0x80000000u) ? ctx->spr + (ma & (EE_SPR_SIZE - 16u)) : ee_ptr(ctx, ma);
        uint8_t *sp = ctx->spr + ((sadr + i * 16u) & (EE_SPR_SIZE - 16u));
        if (!m) continue;
        if (to_spr) memcpy(sp, m, 16); else memcpy(m, sp, 16);
    }
}

static void spr_dma_kick(EEContext *ctx, int ch) {
    SprDmaChan *c = &g_dma_spr[ch];
    int to_spr = (ch == 1);
    uint32_t mode = (c->chcr >> 2) & 3u;
    if (mode == 0 || mode == 2) { /* normal; interleave (2) is done as normal, as fmv's ipu.c did */
        spr_dma_copy(ctx, to_spr, c->madr, c->sadr, c->qwc & 0xFFFFu);
        c->madr += (c->qwc & 0xFFFFu) * 16u;
        c->sadr += (c->qwc & 0xFFFFu) * 16u;
        c->qwc = 0;
    } else if (mode == 1 && to_spr) { /* source chain: tags in RAM */
        if (c->qwc & 0xFFFFu) { /* data left in MADR/QWC goes first (PCSX2 _SPR1chain) */
            spr_dma_copy(ctx, 1, c->madr, c->sadr, c->qwc & 0xFFFFu);
            c->madr += (c->qwc & 0xFFFFu) * 16u;
            c->sadr += (c->qwc & 0xFFFFu) * 16u;
        }
        int asp = (int)((c->chcr >> 4) & 3u); /* CHCR.ASP: call stack depth (ASR0/ASR1) */
        uint32_t asr[2] = { 0, 0 };
        for (int guard = 0; guard < 4096; guard++) {
            uint32_t tagp = c->tadr;
            uint64_t tag = ee_rd64(ctx, tagp);
            uint32_t qwc = (uint32_t)(tag & 0xFFFFu), id = (uint32_t)(tag >> 28) & 7u;
            uint32_t addr = (uint32_t)(tag >> 32) & 0xFFFFFFF0u;
            if (c->chcr & 0x40u) { /* TTE: the tag qword goes to SPR first */
                spr_dma_copy(ctx, 1, tagp, c->sadr, 1);
                c->sadr += 16u;
            }
            uint32_t data = (id == 1 || id == 2 || id == 5 || id == 6 || id == 7) ? tagp + 16u : addr;
            spr_dma_copy(ctx, 1, data, c->sadr, qwc);
            c->sadr += qwc * 16u;
            c->madr = data + qwc * 16u;
            c->chcr = (c->chcr & 0x0000FFFFu) | (uint32_t)(tag & 0xFFFF0000u);
            if (id == 1) c->tadr = data + qwc * 16u;          /* cnt */
            else if (id == 2) c->tadr = addr;                 /* next */
            else if (id == 3 || id == 4) c->tadr = tagp + 16u; /* ref / refs */
            else if (id == 5) {                               /* call: push the next tag address */
                if (asp >= 2) {
                    static int warn_cr = 0;
                    if (warn_cr++ < 4) fprintf(stderr, "[DMA-SPR] toSPR call with full ASR stack (tag=0x%016llX)\n", (unsigned long long)tag);
                    break;
                }
                asr[asp++] = data + qwc * 16u;
                c->tadr = addr;
            } else if (id == 6) {                             /* ret: pop, or end at depth 0 */
                if (asp == 0) break;
                c->tadr = asr[--asp];
            } else break;                                     /* refe / end */
            if ((c->chcr & 0x80u) && (tag & 0x80000000u)) break; /* TIE + IRQ */
        }
        c->qwc = 0;
    } else if (mode == 1) { /* destination chain: tags in SPR */
        for (int guard = 0; guard < 4096; guard++) {
            uint64_t tag;
            memcpy(&tag, ctx->spr + (c->sadr & (EE_SPR_SIZE - 16u)), 8);
            c->sadr += 16u;
            uint32_t qwc = (uint32_t)(tag & 0xFFFFu), id = (uint32_t)(tag >> 28) & 7u;
            uint32_t addr = (uint32_t)(tag >> 32) & 0xFFFFFFF0u;
            spr_dma_copy(ctx, 0, addr, c->sadr, qwc);
            c->sadr += qwc * 16u;
            c->madr = addr + qwc * 16u;
            if (id == 7 || ((c->chcr & 0x80u) && (tag & 0x80000000u))) break; /* end / IRQ */
        }
        c->qwc = 0;
    } else {
        static int warn = 0;
        if (warn++ < 8) fprintf(stderr, "[DMA-SPR] ch%d unsupported mode %u chcr=0x%08X\n", 8 + ch, mode, c->chcr);
    }
    c->chcr &= ~0x100u;
    g_dmac_stat |= 1u << (8 + ch);
    moh_fire_dmac(ctx, 8u + (uint32_t)ch);
}

#ifdef MOH_DBG_WATCH
uint32_t g_dbg_watch_val = 0;
static int g_dbg_watch_n = 0;
__attribute__((constructor)) static void ee_dbg_watch_init(void) {
    const char *e = getenv("MOH_WATCH_VAL");
    if (e && *e) g_dbg_watch_val = (uint32_t)strtoul(e, NULL, 16);
}
void ee_dbg_watch_hit(EEContext *ctx, uint32_t addr, const void *p, int kind) {
    if (g_dbg_watch_n++ >= 40) return;
    const uint32_t *w = (const uint32_t *)p;
    fprintf(stderr, "[WATCH] kind=%d addr=0x%08X ra=0x%08X val=%08X %08X %08X %08X\n", kind, addr, ctx->r[31].u32[0], w[0], w[1], w[2], w[3]);
    fprintf(stderr, "[WATCH]  sp=0x%08X a0=0x%08X a1=0x%08X a2=0x%08X bt:", ctx->r[29].u32[0], ctx->r[4].u32[0], ctx->r[5].u32[0], ctx->r[6].u32[0]);
    for (uint32_t o = 0; o < 0x600; o += 4) {
        uint32_t v = ee_rd32(ctx, ctx->r[29].u32[0] + o);
        if (v >= 0x00100000u && v < 0x004B0000u && (v & 3u) == 0) {
            uint32_t prev = ee_rd32(ctx, v - 8u); /* jal/jalr before the delay slot? */
            if ((prev >> 26) == 3u || ((prev >> 26) == 0 && (prev & 0x3Fu) == 9u)) fprintf(stderr, " +%X:%08X", o, v);
        }
    }
    fprintf(stderr, "\n");
    for (int m = 4; m <= 5; m++) {
        uint32_t a = ctx->r[m].u32[0];
        if (!ee_ptr(ctx, a)) continue;
        fprintf(stderr, "[WATCH]  m%d:", m);
        for (int k = 0; k < 16; k++) { uint32_t u = ee_rd32(ctx, a + 4u * k); float f; memcpy(&f, &u, 4); fprintf(stderr, " %g(%08X)", f, u); }
        fprintf(stderr, "\n");
    }
    {
        const char *e = getenv("MOH_WATCH_DUMPREG");
        if (e) {
            int r = atoi(e);
            uint32_t a = ctx->r[r].u32[0];
            if (ee_ptr(ctx, a)) for (int k = 0; k < 0x200; k += 16) {
                fprintf(stderr, "[WATCH]  r%d+%03X:", r, k);
                for (int j = 0; j < 4; j++) { uint32_t u = ee_rd32(ctx, a + k + 4u * j); float f; memcpy(&f, &u, 4); fprintf(stderr, " %g(%08X)", f, u); }
                fprintf(stderr, "\n");
            }
        }
    }
}

#endif /* MOH_DBG_WATCH */

/* PS2 EE Hardware Timers T0..T3 (0x10000000, 0x10000800, 0x10001000, 0x10001800) */
typedef struct {
    uint32_t mode;
    uint32_t comp;
    uint32_t hold;
    uint32_t base_count;
    int64_t  start_qpc;
} EETimer;

static EETimer g_timers[4];
static int64_t g_qpc_freq = 0;
static uint32_t g_gs_csr_reads = 0;

static int64_t now_qpc(void) {
    LARGE_INTEGER li;
    if (g_qpc_freq == 0) {
        LARGE_INTEGER f;
        QueryPerformanceFrequency(&f);
        g_qpc_freq = f.QuadPart;
    }
    QueryPerformanceCounter(&li);
    return li.QuadPart;
}

static uint32_t timer_current_count(int idx) {
    EETimer *t = &g_timers[idx];
    if (!(t->mode & 0x80u)) { /* CUE bit 7 = count enable */
        return t->base_count & 0xFFFFu;
    }
    /* CLKS bits 0..1: 0=BUSCLK (147.456MHz), 1=BUSCLK/16, 2=BUSCLK/256, 3=HBLNK (~15734Hz) */
    static const double rates[4] = { 147456000.0, 9216000.0, 576000.0, 15734.26 };
    double dt = (double)(now_qpc() - t->start_qpc) / (double)g_qpc_freq;
    uint64_t ticks = t->base_count + (uint64_t)(dt * rates[t->mode & 3u]);
    if ((t->mode & 0x40u) && t->comp > 0) { /* ZRET: zero on compare */
        ticks %= (uint64_t)t->comp;
    }
    return (uint32_t)(ticks & 0xFFFFu);
}

uint32_t ee_mmio_rd32(EEContext *ctx, uint32_t addr) {
    uint32_t phys = addr & 0x1FFFFFFFu;
    (void)ctx;

    /* IPU, IPU FIFOs, IPU DMA ch3/ch4 and scratchpad DMA ch8/ch9 (hle/ipu.c) */
    if (ipu_owns_addr(phys)) {
        uint32_t v;
        if (ipu_mmio_rd32(ctx, phys, &v)) return v;
    }

    /* EE Timers T0..T3 */
    if (phys <= 0x10001830u && (phys & 0xFFFF0000u) == 0x10000000u) {
        int idx = (phys >> 11) & 3;
        uint32_t reg = phys & 0xFFu;
        if (reg == 0x00u) {
            uint32_t cnt = timer_current_count(idx);
            if (idx == 1 && g_timers[1].comp > 0) {
                /* The game polls T1 while waiting for its Timer 1 interrupt: deliver it if due */
                moh_hw_poll(ctx, 2);
            }
            return cnt;
        }
        if (reg == 0x10u) return g_timers[idx].mode;
        if (reg == 0x20u) return g_timers[idx].comp;
        if (reg == 0x30u) return g_timers[idx].hold;
    }

    /* VIF1 registers (0x10003C00..0x10003D00) */
    if ((phys & 0xFFFFFF00u) == 0x10003C00u) {
        return vif1_rd32(phys);
    }

    /* DMAC Channel 1: VIF1 (0x10009000..0x10009050) */
    if ((phys & 0xFFFFFF00u) == 0x10009000u) {
        switch (phys & 0xFFu) {
            case 0x00: return g_dma_vif1.chcr;
            case 0x10: return g_dma_vif1.madr;
            case 0x20: return g_dma_vif1.qwc;
            case 0x30: return g_dma_vif1.tadr;
            default: return 0;
        }
    }
    /* DMAC Channel 2: GIF (0x1000A000..0x1000A050) */
    if ((phys & 0xFFFFFF00u) == 0x1000A000u) {
        switch (phys & 0xFFu) {
            case 0x00: return g_dma_gif.chcr;
            case 0x10: return g_dma_gif.madr;
            case 0x20: return g_dma_gif.qwc;
            case 0x30: return g_dma_gif.tadr;
            default: return 0;
        }
    }
    /* DMAC D_STAT (0x1000E010) */
    if (phys == 0x1000E010u) {
        extern uint32_t g_dmac_stat;
        return g_dmac_stat;
    }
    /* DMAC Channels 8/9: fromSPR / toSPR */
    if ((phys & 0xFFFFFB00u) == 0x1000D000u) {
        SprDmaChan *c = &g_dma_spr[(phys >> 10) & 1u];
        switch (phys & 0xFFu) {
            case 0x00: return c->chcr;
            case 0x10: return c->madr;
            case 0x20: return c->qwc;
            case 0x30: return c->tadr;
            case 0x80: return c->sadr;
            default: return 0;
        }
    }

    /* VIF0 registers and DMAC channel 0 */
    if ((phys & 0xFFFFFE00u) == 0x10003800u) return vif0_rd32(phys);
    if ((phys & 0xFFFFFF00u) == 0x10008000u) {
        switch (phys & 0xFFu) {
            case 0x00: return g_dma_vif0.chcr;
            case 0x10: return g_dma_vif0.madr;
            case 0x20: return g_dma_vif0.qwc;
            case 0x30: return g_dma_vif0.tadr;
            default: return 0;
        }
    }
    if ((phys & 0xFFFF0000u) == 0x11000000u) {
        const uint8_t *p = vu_mem_ptr(phys);
        uint32_t v = 0;
        if (p) memcpy(&v, p, 4);
        return v;
    }

    /* DMAC / INTC / VIF / GIF stub reads */
    if ((phys & 0xFFFF0000u) == 0x10000000u) {
        if (gs_get_kick_count() >= 5) {
            static int post_gif_rd = 0;
            if (post_gif_rd++ < 12) {
                fprintf(stderr, "[MMIO-POST] rd32 0x%08X -> 0\n", addr);
            }
        }
        return 0;
    }
    /* GS Privileged Regs */
    if ((phys & 0xFFFF0000u) == 0x12000000u) {
        if (phys == 0x12001000u) moh_hw_poll(ctx, 1); /* CSR poll: deliver VBLANK if due */
        return (uint32_t)gs_priv_rd64(phys);
    }
    static int warn_cnt = 0;
    if (warn_cnt++ < 16) {
        fprintf(stderr, "[MMIO] rd32 0x%08X (ra=0x%08X) -> 0\n", addr, ctx->r[31].u32[0]);
    }
    return 0;
}

uint64_t ee_mmio_rd64(EEContext *ctx, uint32_t addr) {
    uint32_t phys = addr & 0x1FFFFFFFu;
    if ((phys & 0xFFFF0000u) == 0x12000000u) {
        if (phys == 0x12001000u) moh_hw_poll(ctx, 1); /* CSR poll: deliver VBLANK if due */
        return gs_priv_rd64(phys);
    }
    uint32_t lo = ee_mmio_rd32(ctx, addr);
    uint32_t hi = ee_mmio_rd32(ctx, addr + 4u);
    return ((uint64_t)hi << 32) | lo;
}

void ee_mmio_wr32(EEContext *ctx, uint32_t addr, uint32_t val) {
    uint32_t phys = addr & 0x1FFFFFFFu;

    if (ipu_owns_addr(phys) && ipu_mmio_wr32(ctx, phys, val)) return;

    if (phys <= 0x10001830u && (phys & 0xFFFF0000u) == 0x10000000u) {
        int idx = (phys >> 11) & 3;
        uint32_t reg = phys & 0xFFu;
        if (reg == 0x00u) { g_timers[idx].base_count = val & 0xFFFFu; g_timers[idx].start_qpc = now_qpc(); return; }
        if (reg == 0x10u) {
            /* A MODE write does not reset COUNT (writing OVFF/EQUF only clears those flags):
             * latch the count under the old mode and keep counting from there. */
            g_timers[idx].base_count = timer_current_count(idx);
            g_timers[idx].mode = val & 0x3FFu;
            g_timers[idx].start_qpc = now_qpc();
            return;
        }
        if (reg == 0x20u) { g_timers[idx].comp = val & 0xFFFFu; return; }
        if (reg == 0x30u) { g_timers[idx].hold = val & 0xFFFFu; return; }
    }

    /* VIF1 registers (0x10003C00..0x10003D00) */
    if ((phys & 0xFFFFFF00u) == 0x10003C00u) {
        vif1_wr32(phys, val);
        return;
    }

    /* DMAC Channel 1: VIF1 (0x10009000..0x10009050) */
    if ((phys & 0xFFFFFF00u) == 0x10009000u) {
        switch (phys & 0xFFu) {
            case 0x00:
                if (val & 0x100u) {
                    g_dma_vif1.chcr = vif1_dma_kick(ctx, val, g_dma_vif1.madr, g_dma_vif1.qwc, &g_dma_vif1.tadr);
                    uint64_t vk = vif1_get_kick_count();
                    if (vk <= 5 || (vk % 50) == 0) {
                        printf("[VIF1] DMA kick #%llu chcr_out=0x%08X direct_qwc=%llu mscal=%llu\n",
                               (unsigned long long)vk, g_dma_vif1.chcr,
                               (unsigned long long)vif1_get_direct_qwc(),
                               (unsigned long long)vif1_get_mscal_count());
                    }
                    moh_fire_dmac(ctx, 1);
                } else {
                    g_dma_vif1.chcr = val;
                }
                return;
            case 0x10: g_dma_vif1.madr = val; return;
            case 0x20: g_dma_vif1.qwc  = val; return;
            case 0x30: g_dma_vif1.tadr = val; return;
            default: return;
        }
    }
    /* DMAC Channel 2: GIF (0x1000A000..0x1000A050) */
    if ((phys & 0xFFFFFF00u) == 0x1000A000u) {
        switch (phys & 0xFFu) {
            case 0x00:
                /* Mark END tag (bits 30..28 = 7) and STR=0 (idle) after GIF DMA completion */
                g_dma_gif.chcr = (val & ~0x100u) | 0x70000000u;
                if (val & 0x100u) {
                    g_dma_gif.chcr = gs_gif_dma_kick(ctx, val, g_dma_gif.madr, g_dma_gif.qwc, &g_dma_gif.tadr);
                    moh_fire_dmac(ctx, 2);
                    uint64_t kicks = gs_get_kick_count();
                    if (!(g_dma_gif.chcr & 0x80000000u) && (kicks <= 5 || (kicks % 50) == 0)) { /* once per chain, not per IRQ-tag resume */
                        printf("[GS] GIF kick #%llu (draws=%llu)\n",
                               (unsigned long long)kicks, (unsigned long long)gs_get_draw_count());
                    }
                    moh_hw_poll(ctx, 1); /* deliver VBLANK if due */
                }
                return;
            case 0x10: g_dma_gif.madr = val; return;
            case 0x20: g_dma_gif.qwc  = val; return;
            case 0x30: g_dma_gif.tadr = val; return;
            default: return;
        }
    }
    /* DMAC Channels 8/9: fromSPR / toSPR */
    if ((phys & 0xFFFFFB00u) == 0x1000D000u) {
        int ch = (int)((phys >> 10) & 1u);
        SprDmaChan *c = &g_dma_spr[ch];
        switch (phys & 0xFFu) {
            case 0x00: c->chcr = val; if (val & 0x100u) spr_dma_kick(ctx, ch); return;
            case 0x10: c->madr = val; return;
            case 0x20: c->qwc  = val & 0xFFFFu; return;
            case 0x30: c->tadr = val; return;
            case 0x80: c->sadr = val & 0x3FF0u; return;
            default: return;
        }
    }
    /* DMAC Channel 0: VIF0 (0x10008000) & D_STAT (0x1000E010) */
    if (phys == 0x10008000u) {
        extern uint32_t g_dmac_stat;
        if (val & 0x100u) {
            vif0_dma_kick(ctx, val, &g_dma_vif0.madr, &g_dma_vif0.qwc, &g_dma_vif0.tadr);
            g_dmac_stat |= 1u; /* CIS0 = Ch0 DMA completed */
            moh_fire_dmac(ctx, 0);
        }
        g_dma_vif0.chcr = val & ~0x100u;
        return;
    }
    if ((phys & 0xFFFFFF00u) == 0x10008000u) {
        switch (phys & 0xFFu) {
            case 0x10: g_dma_vif0.madr = val; return;
            case 0x20: g_dma_vif0.qwc  = val & 0xFFFFu; return;
            case 0x30: g_dma_vif0.tadr = val; return;
            default: return;
        }
    }
    if ((phys & 0xFFFFFE00u) == 0x10003800u) { vif0_wr32(phys, val); return; }
    if ((phys & 0xFFFF0000u) == 0x11000000u) {
        uint8_t *p = vu_mem_ptr(phys);
        if (p) memcpy(p, &val, 4);
        return;
    }
    if (phys == 0x1000E010u) {
        extern uint32_t g_dmac_stat;
        g_dmac_stat &= ~(val & 0xFFFFu);          /* low 16 bits: clear on write 1 */
        g_dmac_stat ^= (val & 0xFFFF0000u);       /* high 16 bits: toggle on write 1 */
        return;
    }
    /* GS Privileged Regs */
    if ((phys & 0xFFFF0000u) == 0x12000000u) {
        gs_priv_wr64(phys, (uint64_t)val);
        return;
    }

    static int warn_cnt = 0;
    if (warn_cnt++ < 20) {
        fprintf(stderr, "[MMIO] wr32 0x%08X <- 0x%08X (ra=0x%08X)\n", addr, val, ctx->r[31].u32[0]);
    }
}

void ee_mmio_wr64(EEContext *ctx, uint32_t addr, uint64_t val) {
    uint32_t phys = addr & 0x1FFFFFFFu;
    (void)ctx;
    if (ipu_owns_addr(phys) && ipu_mmio_wr64(ctx, phys, val)) return;
    if ((phys & 0xFFFF0000u) == 0x12000000u) {
        gs_priv_wr64(phys, val);
        return;
    }
    static int warn_cnt = 0;
    if (warn_cnt++ < 16) {
        fprintf(stderr, "[MMIO] wr64 0x%08X <- 0x%016llX\n", addr, (unsigned long long)val);
    }
}

void ee_lq_mmio(EEContext *ctx, int rt, uint32_t addr) {
    ctx->r[rt].u64[0] = ee_mmio_rd64(ctx, addr);
    ctx->r[rt].u64[1] = ee_mmio_rd64(ctx, addr + 8u);
}

void ee_sq_mmio(EEContext *ctx, int rt, uint32_t addr) {
    ee_mmio_wr64(ctx, addr, ctx->r[rt].u64[0]);
    ee_mmio_wr64(ctx, addr + 8u, ctx->r[rt].u64[1]);
}

/* MIPS little-endian unaligned load/store helpers */
void ee_lwl(EEContext *ctx, int rt, uint32_t addr) {
    if (rt == 0) return;
    uint32_t aligned = addr & ~3u;
    uint32_t shift = (addr & 3u) * 8u;
    uint32_t mem = ee_rd32(ctx, aligned);
    uint32_t cur = ctx->r[rt].u32[0];
    uint32_t mask = (shift == 24u) ? 0u : (0x00FFFFFFu >> shift);
    uint32_t res = (cur & mask) | (mem << (24u - shift));
    ctx->r[rt].s64[0] = (int64_t)(int32_t)res;
}

void ee_lwr(EEContext *ctx, int rt, uint32_t addr) {
    if (rt == 0) return;
    uint32_t aligned = addr & ~3u;
    uint32_t shift = (addr & 3u) * 8u;
    uint32_t mem = ee_rd32(ctx, aligned);
    uint32_t cur = ctx->r[rt].u32[0];
    uint32_t mask = (shift == 0u) ? 0u : (0xFFFFFF00u << (24u - shift));
    uint32_t res = (cur & mask) | (mem >> shift);
    /* Only the aligned case (whole word loaded) sign-extends; otherwise bits 63..32 are kept */
    if (shift == 0u) ctx->r[rt].s64[0] = (int64_t)(int32_t)res;
    else ctx->r[rt].u32[0] = res;
}

void ee_swl(EEContext *ctx, int rt, uint32_t addr) {
    uint32_t aligned = addr & ~3u;
    uint32_t shift = (addr & 3u) * 8u;
    uint32_t mem = ee_rd32(ctx, aligned);
    uint32_t reg = ctx->r[rt].u32[0];
    uint32_t mask = (shift == 24u) ? 0u : (0xFFFFFF00u << shift);
    ee_wr32(ctx, aligned, (mem & mask) | (reg >> (24u - shift)));
}

void ee_swr(EEContext *ctx, int rt, uint32_t addr) {
    uint32_t aligned = addr & ~3u;
    uint32_t shift = (addr & 3u) * 8u;
    uint32_t mem = ee_rd32(ctx, aligned);
    uint32_t reg = ctx->r[rt].u32[0];
    uint32_t mask = (shift == 0u) ? 0u : (0x00FFFFFFu >> (24u - shift));
    ee_wr32(ctx, aligned, (mem & mask) | (reg << shift));
}

void ee_ldl(EEContext *ctx, int rt, uint32_t addr) {
    if (rt == 0) return;
    uint32_t aligned = addr & ~7u;
    uint32_t shift = (addr & 7u) * 8u;
    uint64_t mem = ee_rd64(ctx, aligned);
    uint64_t cur = ctx->r[rt].u64[0];
    uint64_t mask = (shift == 56u) ? 0ull : (0x00FFFFFFFFFFFFFFull >> shift);
    ctx->r[rt].u64[0] = (cur & mask) | (mem << (56u - shift));
}

void ee_ldr(EEContext *ctx, int rt, uint32_t addr) {
    if (rt == 0) return;
    uint32_t aligned = addr & ~7u;
    uint32_t shift = (addr & 7u) * 8u;
    uint64_t mem = ee_rd64(ctx, aligned);
    uint64_t cur = ctx->r[rt].u64[0];
    uint64_t mask = (shift == 0u) ? 0ull : (0xFFFFFFFFFFFFFF00ull << (56u - shift));
    ctx->r[rt].u64[0] = (cur & mask) | (mem >> shift);
}

void ee_sdl(EEContext *ctx, int rt, uint32_t addr) {
    uint32_t aligned = addr & ~7u;
    uint32_t shift = (addr & 7u) * 8u;
    uint64_t mem = ee_rd64(ctx, aligned);
    uint64_t reg = ctx->r[rt].u64[0];
    uint64_t mask = (shift == 56u) ? 0ull : (0xFFFFFFFFFFFFFF00ull << shift);
    ee_wr64(ctx, aligned, (mem & mask) | (reg >> (56u - shift)));
}

void ee_sdr(EEContext *ctx, int rt, uint32_t addr) {
    uint32_t aligned = addr & ~7u;
    uint32_t shift = (addr & 7u) * 8u;
    uint64_t mem = ee_rd64(ctx, aligned);
    uint64_t reg = ctx->r[rt].u64[0];
    uint64_t mask = (shift == 0u) ? 0ull : (0x00FFFFFFFFFFFFFFull >> (56u - shift));
    ee_wr64(ctx, aligned, (mem & mask) | (reg << shift));
}
