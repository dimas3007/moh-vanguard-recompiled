#pragma once
#include <stdint.h>
#include "ee_ctx.h"

/* HLE of the IOP memory card server (MCSERV, SIF RPC sid 0x80000400) used by the game's libmc.
 * Handles one RPC call synchronously; the caller (hle_sceSifCallRpc) then runs the libmc end
 * function, which copies results out of the end parameter block and signals libmc's semaphore
 * so that sceMcSync sees the command as finished. Writes the command result to recv[0]. */
void hle_mc_rpc(EEContext *ctx, uint32_t fn, uint32_t send_ptr, uint32_t send_size,
                uint32_t recv_ptr, uint32_t recv_size);

/* 1 while the game holds a card file open (a save or load is in progress). Any thread. */
int hle_mc_busy(void);
