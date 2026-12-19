#pragma once
#include <stdint.h>
#include "ee_ctx.h"

/* Minimal IOP (R3000A) emulation that runs EA's SNDDRV.IRX (SND9 IOP driver) for real.
 * See hle/iop.c for the design notes. */

#define IOP_RAM_SIZE 0x200000u
extern uint8_t g_iop_ram[IOP_RAM_SIZE];

int  iop_enabled(void);                 /* MOH_AUDIO_IOP != 0 */
int  iop_snd_active(void);              /* SNDDRV loaded and running */
void iop_snd_load(void);                /* load + start SNDDRV.IRX (idempotent) */
int  iop_rpc_call(uint32_t sid, uint32_t fn, EEContext *ctx, uint32_t send, uint32_t ssize,
                  uint32_t recv, uint32_t rsize);   /* 1 if handled */
void iop_ee_set_dma(EEContext *ctx, uint32_t list, uint32_t count);
int  iop_advance(EEContext *ctx, int max_chunks); /* advance IOP/SPU2 time to the wall clock */
int  iop_tick_due(void);                /* audio behind and the EE has answered the last tick */
int  iop_pop_ee_packet(uint32_t *cid, uint8_t *buf, uint32_t *psize); /* IOP -> EE SIF commands */
void iop_debug_dump(void);

/* IOP heap shared with the EE's sceSifAllocIopHeap (sid 0x80000003). */
uint32_t iop_heap_alloc(uint32_t size);
void     iop_heap_free(uint32_t addr);

/* Called by the IOP side to queue a SIF command packet for the EE (dispatched in iop_pump). */
void iop_queue_ee_packet(uint32_t cid, const uint8_t *pkt, uint32_t psize);
