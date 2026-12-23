#ifndef MOH_VU0_H
#define MOH_VU0_H

#include "vu1.h"
#include "ee_ctx.h"

extern Vu1State g_vu0;
Vu1Reg *vu1_reg_window(uint32_t idx); /* gs/vu1.c */

void vu0_write_code(uint32_t byte_addr, const uint8_t *src, uint32_t bytes);
/* Run a program at instruction 'start' (or continue at TPC) on the registers of ctx.
 * pc: guest address of the vcallms, 0 when started by VIF0 (statistics only). */
void vu0_run_ctx(EEContext *ctx, uint32_t pc, uint32_t start, int is_continue);

#endif
