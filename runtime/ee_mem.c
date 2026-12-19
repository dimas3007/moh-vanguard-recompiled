#include <stdio.h>
#include <string.h>
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include "ee_mem.h"
#include "gs.h"
#include "vif1.h"
#include "ipu.h"

/* DMAC channel registers (VIF1 = 0x10009000, GIF = 0x1000A000) */
typedef struct {
    uint32_t chcr, madr, qwc, tadr, asr0, asr1;
} DmaChan;

static DmaChan g_dma_vif1, g_dma_gif;
uint32_t g_dmac_stat = 0;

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
                /* Fire Timer 1 INTC (cause=10) when polled after comp elapsed */
                static int64_t last_t1_irq = 0;
                int64_t now = now_qpc();
                if (now - last_t1_irq > g_qpc_freq / 100) {
                    last_t1_irq = now;
                    moh_fire_intc(ctx, 10u);
                }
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
        if (phys == 0x12001000u) {
            moh_fire_intc(ctx, 2u); /* VBLANK_START */
            moh_fire_intc(ctx, 3u); /* VBLANK_END */
        }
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
        if (phys == 0x12001000u) {
            moh_fire_intc(ctx, 2u); /* VBLANK_START */
            moh_fire_intc(ctx, 3u); /* VBLANK_END */
        }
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
        if (reg == 0x10u) { g_timers[idx].mode = val & 0x3FFu; g_timers[idx].start_qpc = now_qpc(); return; }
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
                    gs_gif_dma_kick(ctx, val, g_dma_gif.madr, g_dma_gif.qwc, g_dma_gif.tadr);
                    moh_fire_dmac(ctx, 2);
                    /* Trigger VBlank progression for boot bring-up */
                    uint64_t kicks = gs_get_kick_count();
                    if (kicks <= 5 || (kicks % 50) == 0) {
                        printf("[GS] GIF kick #%llu (draws=%llu)\n",
                               (unsigned long long)kicks, (unsigned long long)gs_get_draw_count());
                    }
                    moh_fire_intc(ctx, 2u);
                    moh_fire_intc(ctx, 3u);
                }
                return;
            case 0x10: g_dma_gif.madr = val; return;
            case 0x20: g_dma_gif.qwc  = val; return;
            case 0x30: g_dma_gif.tadr = val; return;
            default: return;
        }
    }
    /* DMAC Channel 0: VIF0 (0x10008000) & D_STAT (0x1000E010) */
    if (phys == 0x10008000u) {
        extern uint32_t g_dmac_stat;
        if (val & 0x100u) {
            g_dmac_stat |= 1u; /* CIS0 = Ch0 DMA completed */
            moh_fire_dmac(ctx, 0);
        }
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

void ee_lq(EEContext *ctx, int rt, uint32_t addr) {
    if (rt == 0) return;
    addr &= ~15u;
    uint8_t *p = ee_ptr(ctx, addr);
    if (p) {
        memcpy(&ctx->r[rt], p, 16);
    } else {
        ctx->r[rt].u64[0] = ee_mmio_rd64(ctx, addr);
        ctx->r[rt].u64[1] = ee_mmio_rd64(ctx, addr + 8u);
    }
}

void ee_sq(EEContext *ctx, int rt, uint32_t addr) {
    addr &= ~15u;
    uint8_t *p = ee_ptr(ctx, addr);
    if (p) {
        memcpy(p, &ctx->r[rt], 16);
    } else {
        ee_mmio_wr64(ctx, addr, ctx->r[rt].u64[0]);
        ee_mmio_wr64(ctx, addr + 8u, ctx->r[rt].u64[1]);
    }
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
    ctx->r[rt].s64[0] = (int64_t)(int32_t)res;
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
