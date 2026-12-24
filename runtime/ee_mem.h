#pragma once
#include <stdint.h>
#include <string.h>
#include "ee_ctx.h"
#include "ee_cop2.h"

uint32_t ee_mmio_rd32(EEContext *ctx, uint32_t addr);
uint64_t ee_mmio_rd64(EEContext *ctx, uint32_t addr);
void     ee_mmio_wr32(EEContext *ctx, uint32_t addr, uint32_t val);
void     ee_mmio_wr64(EEContext *ctx, uint32_t addr, uint64_t val);

/* Guest EE RAM and scratchpad (ctx->ram / ctx->spr point at them too), two views in the window
 * made by ee_window_init (runtime/ee_window.c). Recompiled code uses ee_rc.h instead. */
extern uint8_t *g_ee_ram;
extern uint8_t *g_ee_spr;
int ee_window_init(void); /* 0 = ok */

#define EE_LIKELY(x)   __builtin_expect(!!(x), 1)
#define EE_UNLIKELY(x) __builtin_expect(!!(x), 0)

/* RAM (any KSEG/uncached mirror of 0x00000000..0x01FFFFFF) and scratchpad
 * (0x70000000..0x70003FFF) are disjoint after the 0x1FFFFFFF mask, so test RAM first. */
/* 0x20000000 (uncached) and 0x30000000 (uncached accelerated) mirror RAM too: mask 0x0FFFFFFF
 * there, or 0x3xxxxxxx would become 0x1xxxxxxx and fall into MMIO (the movie player writes its
 * bitstream there, with sb/sw/sd/sq). */
#define EE_PHYS_MASK(addr) ((((addr) >> 29) == 1u) ? 0x0FFFFFFFu : 0x1FFFFFFFu)
#define EE_IS_RAM(addr) (((addr) & EE_PHYS_MASK(addr)) < EE_RAM_SIZE)
#define EE_RAM_PTR(addr) (g_ee_ram + ((addr) & (EE_RAM_SIZE - 1u)))
#define EE_IS_SPR(addr) (((addr) & 0xFFFFC000u) == 0x70000000u)
#define EE_SPR_PTR(addr) (g_ee_spr + ((addr) & (EE_SPR_SIZE - 1u)))

static inline uint8_t *ee_ptr(EEContext *ctx, uint32_t addr) {
    /* Strip uncached / KSEG0 / KSEG1 mirrors (and the 0x2/0x3 uncached RAM mirrors) */
    uint32_t phys = addr & EE_PHYS_MASK(addr);
    if (EE_LIKELY(phys < EE_RAM_SIZE)) {
        return ctx->ram + phys;
    }
    if (EE_IS_SPR(addr)) {
        return ctx->spr + (addr & (EE_SPR_SIZE - 1u));
    }
    return NULL;
}

static inline uint8_t ee_rd8(EEContext *ctx, uint32_t addr) {
    if (EE_LIKELY(EE_IS_RAM(addr))) return *EE_RAM_PTR(addr);
    if (EE_IS_SPR(addr)) return *EE_SPR_PTR(addr);
    return (uint8_t)(ee_mmio_rd32(ctx, addr & ~3u) >> ((addr & 3u) * 8u));
}

static inline uint16_t ee_rd16(EEContext *ctx, uint32_t addr) {
    uint16_t v;
    if (EE_LIKELY(EE_IS_RAM(addr))) { memcpy(&v, EE_RAM_PTR(addr), 2); return v; }
    if (EE_IS_SPR(addr)) { memcpy(&v, EE_SPR_PTR(addr), 2); return v; }
    return (uint16_t)(ee_mmio_rd32(ctx, addr & ~3u) >> ((addr & 2u) * 8u));
}

static inline uint32_t ee_rd32(EEContext *ctx, uint32_t addr) {
    uint32_t v;
    if (EE_LIKELY(EE_IS_RAM(addr))) { memcpy(&v, EE_RAM_PTR(addr), 4); return v; }
    if (EE_IS_SPR(addr)) { memcpy(&v, EE_SPR_PTR(addr), 4); return v; }
    return ee_mmio_rd32(ctx, addr);
}

static inline uint64_t ee_rd64(EEContext *ctx, uint32_t addr) {
    uint64_t v;
    if (EE_LIKELY(EE_IS_RAM(addr))) { memcpy(&v, EE_RAM_PTR(addr), 8); return v; }
    if (EE_IS_SPR(addr)) { memcpy(&v, EE_SPR_PTR(addr), 8); return v; }
    return ee_mmio_rd64(ctx, addr);
}

static inline void ee_wr8(EEContext *ctx, uint32_t addr, uint8_t val) {
    if (EE_LIKELY(EE_IS_RAM(addr))) { *EE_RAM_PTR(addr) = val; return; }
    if (EE_IS_SPR(addr)) { *EE_SPR_PTR(addr) = val; return; }
    ee_mmio_wr32(ctx, addr, val);
}

static inline void ee_wr16(EEContext *ctx, uint32_t addr, uint16_t val) {
    if (EE_LIKELY(EE_IS_RAM(addr))) { memcpy(EE_RAM_PTR(addr), &val, 2); return; }
    if (EE_IS_SPR(addr)) { memcpy(EE_SPR_PTR(addr), &val, 2); return; }
    ee_mmio_wr32(ctx, addr, val);
}

static inline void ee_wr32(EEContext *ctx, uint32_t addr, uint32_t val) {
    if (EE_LIKELY(EE_IS_RAM(addr))) { memcpy(EE_RAM_PTR(addr), &val, 4); return; }
    if (EE_IS_SPR(addr)) { memcpy(EE_SPR_PTR(addr), &val, 4); return; }
    ee_mmio_wr32(ctx, addr, val);
}

static inline void ee_wr64(EEContext *ctx, uint32_t addr, uint64_t val) {
    if (EE_LIKELY(EE_IS_RAM(addr))) { memcpy(EE_RAM_PTR(addr), &val, 8); return; }
    if (EE_IS_SPR(addr)) { memcpy(EE_SPR_PTR(addr), &val, 8); return; }
    ee_mmio_wr64(ctx, addr, val);
}

/* 128-bit LQ/SQ: inline RAM/scratchpad fast path (most are stack saves in prologues and
 * epilogues); MMIO goes to the out-of-line slow path in ee_mem.c. */
void ee_lq_mmio(EEContext *ctx, int rt, uint32_t addr);
void ee_sq_mmio(EEContext *ctx, int rt, uint32_t addr);
void ee_sq_mmio_v(EEContext *ctx, uint32_t addr, uint64_t lo, uint64_t hi);

static inline void ee_lq(EEContext *ctx, int rt, uint32_t addr) {
    if (rt == 0) return;
    addr &= ~15u;
    if (EE_LIKELY(EE_IS_RAM(addr))) { memcpy(&ctx->r[rt], EE_RAM_PTR(addr), 16); return; }
    if (EE_IS_SPR(addr)) { memcpy(&ctx->r[rt], EE_SPR_PTR(addr), 16); return; }
    ee_lq_mmio(ctx, rt, addr);
}

static inline void ee_sq(EEContext *ctx, int rt, uint32_t addr) {
    addr &= ~15u;
    if (EE_LIKELY(EE_IS_RAM(addr))) { memcpy(EE_RAM_PTR(addr), &ctx->r[rt], 16); return; }
    if (EE_IS_SPR(addr)) { memcpy(EE_SPR_PTR(addr), &ctx->r[rt], 16); return; }
    ee_sq_mmio(ctx, rt, addr);
}

/* LQC2/SQC2 (VU0 vf registers). vf0 always stores (0,0,0,1). */
void ee_lqc2_mmio(EEContext *ctx, int rt, uint32_t addr);
void ee_sqc2_mmio(EEContext *ctx, int rt, uint32_t addr);
static inline void ee_lqc2(EEContext *ctx, int rt, uint32_t addr) {
    if (rt == 0) return;
    addr &= ~15u;
    if (EE_LIKELY(EE_IS_RAM(addr))) memcpy(&ctx->vf[rt], EE_RAM_PTR(addr), 16);
    else if (EE_IS_SPR(addr)) memcpy(&ctx->vf[rt], EE_SPR_PTR(addr), 16);
    else ee_lqc2_mmio(ctx, rt, addr);
}

static inline void ee_sqc2(EEContext *ctx, int rt, uint32_t addr) {
    addr &= ~15u;
    if (EE_LIKELY(EE_IS_RAM(addr))) _mm_storeu_ps((float *)EE_RAM_PTR(addr), vu0_ld(ctx, (uint32_t)rt));
    else if (EE_IS_SPR(addr)) _mm_storeu_ps((float *)EE_SPR_PTR(addr), vu0_ld(ctx, (uint32_t)rt));
    else ee_sqc2_mmio(ctx, rt, addr);
}
void ee_lwl(EEContext *ctx, int rt, uint32_t addr);
void ee_lwr(EEContext *ctx, int rt, uint32_t addr);
void ee_swl(EEContext *ctx, int rt, uint32_t addr);
void ee_swr(EEContext *ctx, int rt, uint32_t addr);
void ee_ldl(EEContext *ctx, int rt, uint32_t addr);
void ee_ldr(EEContext *ctx, int rt, uint32_t addr);
void ee_sdl(EEContext *ctx, int rt, uint32_t addr);
void ee_sdr(EEContext *ctx, int rt, uint32_t addr);
