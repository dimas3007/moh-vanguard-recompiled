#pragma once
#include <stdint.h>
#include "ee_ctx.h"

#define VU0_CODE_SIZE 4096u
extern uint8_t g_vu0_code[VU0_CODE_SIZE];
extern EEU128  g_vu0_mem[256]; /* defined in runtime/ee_ops.c, read by macro-mode VLQI & co. */

void     vif0_feed(EEContext *ctx, const void *src, uint32_t words);
void     vif0_dma_kick(EEContext *ctx, uint32_t chcr, uint32_t *madr, uint32_t *qwc, uint32_t *tadr);
uint32_t vif0_rd32(uint32_t phys);
void     vif0_wr32(uint32_t phys, uint32_t val);
/* Run a VU0 microprogram to its E bit; pc in 64-bit instructions, 0xFFFFFFFF = continue. */
void     vu0_start_micro(EEContext *ctx, uint32_t pc);
