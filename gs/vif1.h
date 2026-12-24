#pragma once
#include <stdint.h>
#include "ee_ctx.h"

void vif1_init(void);
uint32_t vif1_dma_kick(EEContext *ctx, uint32_t chcr, uint32_t madr, uint32_t qwc, uint32_t *tadr);
uint32_t vif1_rd32(uint32_t phys);
void     vif1_wr32(uint32_t phys, uint32_t val);
uint64_t vif1_get_kick_count(void);
uint64_t vif1_get_direct_qwc(void);
uint64_t vif1_get_mscal_count(void);
void     vif1_fifo_write(EEContext *ctx, const uint32_t qw[4]);

/* VIF0 (gs/vif0.c) */
uint32_t vif0_dma_kick(EEContext *ctx, uint32_t chcr, uint32_t madr, uint32_t qwc, uint32_t *tadr);
uint32_t vif0_rd32(uint32_t phys);
void     vif0_wr32(uint32_t phys, uint32_t val);
void     vif0_fifo_write(EEContext *ctx, const uint32_t qw[4]);
