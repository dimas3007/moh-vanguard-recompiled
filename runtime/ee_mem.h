#pragma once
#include <stdint.h>
#include <string.h>
#include "ee_ctx.h"

uint32_t ee_mmio_rd32(EEContext *ctx, uint32_t addr);
uint64_t ee_mmio_rd64(EEContext *ctx, uint32_t addr);
void     ee_mmio_wr32(EEContext *ctx, uint32_t addr, uint32_t val);
void     ee_mmio_wr64(EEContext *ctx, uint32_t addr, uint64_t val);

/* 0x20000000 (uncached) and 0x30000000 (uncached accelerated) mirror RAM too: mask 0x0FFFFFFF
 * there, or 0x3xxxxxxx would become 0x1xxxxxxx and fall into MMIO (the movie player writes its
 * bitstream there, with sb/sw/sd/sq). */
#define EE_PHYS_MASK(addr) ((((addr) >> 29) == 1u) ? 0x0FFFFFFFu : 0x1FFFFFFFu)

static inline uint8_t *ee_ptr(EEContext *ctx, uint32_t addr) {
    /* Strip uncached / KSEG0 / KSEG1 mirrors (and the 0x2/0x3 uncached RAM mirrors) */
    uint32_t phys = addr & EE_PHYS_MASK(addr);
    if ((addr & 0xFFFFC000u) == 0x70000000u) {
        return ctx->spr + (addr & (EE_SPR_SIZE - 1u));
    }
    if (phys < EE_RAM_SIZE) {
        return ctx->ram + phys;
    }
    return NULL;
}

static inline uint8_t ee_rd8(EEContext *ctx, uint32_t addr) {
    uint8_t *p = ee_ptr(ctx, addr);
    if (p) return *p;
    return (uint8_t)(ee_mmio_rd32(ctx, addr & ~3u) >> ((addr & 3u) * 8u));
}

static inline uint16_t ee_rd16(EEContext *ctx, uint32_t addr) {
    uint8_t *p = ee_ptr(ctx, addr);
    if (p) { uint16_t v; memcpy(&v, p, 2); return v; }
    return (uint16_t)(ee_mmio_rd32(ctx, addr & ~3u) >> ((addr & 2u) * 8u));
}

static inline uint32_t ee_rd32(EEContext *ctx, uint32_t addr) {
    uint8_t *p = ee_ptr(ctx, addr);
    if (p) { uint32_t v; memcpy(&v, p, 4); return v; }
    return ee_mmio_rd32(ctx, addr);
}

static inline uint64_t ee_rd64(EEContext *ctx, uint32_t addr) {
    uint8_t *p = ee_ptr(ctx, addr);
    if (p) { uint64_t v; memcpy(&v, p, 8); return v; }
    return ee_mmio_rd64(ctx, addr);
}

static inline void ee_wr8(EEContext *ctx, uint32_t addr, uint8_t val) {
    uint8_t *p = ee_ptr(ctx, addr);
    if (p) { *p = val; return; }
    ee_mmio_wr32(ctx, addr, val);
}

static inline void ee_wr16(EEContext *ctx, uint32_t addr, uint16_t val) {
    uint8_t *p = ee_ptr(ctx, addr);
    if (p) { memcpy(p, &val, 2); return; }
    ee_mmio_wr32(ctx, addr, val);
}

static inline void ee_wr32(EEContext *ctx, uint32_t addr, uint32_t val) {
    uint8_t *p = ee_ptr(ctx, addr);
    if (p) { memcpy(p, &val, 4); return; }
    ee_mmio_wr32(ctx, addr, val);
}

static inline void ee_wr64(EEContext *ctx, uint32_t addr, uint64_t val) {
    uint8_t *p = ee_ptr(ctx, addr);
    if (p) { memcpy(p, &val, 8); return; }
    ee_mmio_wr64(ctx, addr, val);
}

void ee_lq(EEContext *ctx, int rt, uint32_t addr);
void ee_sq(EEContext *ctx, int rt, uint32_t addr);
void ee_lwl(EEContext *ctx, int rt, uint32_t addr);
void ee_lwr(EEContext *ctx, int rt, uint32_t addr);
void ee_swl(EEContext *ctx, int rt, uint32_t addr);
void ee_swr(EEContext *ctx, int rt, uint32_t addr);
void ee_ldl(EEContext *ctx, int rt, uint32_t addr);
void ee_ldr(EEContext *ctx, int rt, uint32_t addr);
void ee_sdl(EEContext *ctx, int rt, uint32_t addr);
void ee_sdr(EEContext *ctx, int rt, uint32_t addr);
