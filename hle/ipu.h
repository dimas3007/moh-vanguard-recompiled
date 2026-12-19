#pragma once
#include <stdint.h>
#include "ee_ctx.h"

/* PS2 IPU (MPEG-2 macroblock decoder, 0x10002000) with its FIFOs (0x10007000/0x10007010) and
 * the two IPU DMA channels: ch3 fromIPU (0x1000B000) and ch4 toIPU (0x1000B400),
 * plus the scratchpad DMA channels ch8 fromSPR (0x1000D000) and ch9 toSPR (0x1000D400).
 * Each function returns 1 when the address belongs to the IPU and was handled.
 * The emulation is live only around movie playback (see ipu_hle_enabled in ipu.c);
 * outside it these registers keep the old stub behaviour. */
int ipu_mmio_rd32(EEContext *ctx, uint32_t phys, uint32_t *val);
int ipu_mmio_wr32(EEContext *ctx, uint32_t phys, uint32_t val);
int ipu_mmio_wr64(EEContext *ctx, uint32_t phys, uint64_t val);

/* Cheap page test for the callers: the IPU (0x10002000), IPU FIFOs (0x10007000),
 * ch3/ch4 (0x1000B000/0x1000B400) and ch8/ch9 (0x1000D000/0x1000D400). */
int ipu_hle_enabled(void);
/* A movie is decoding (a CSC within the last 120 GIF kicks); gs/gs.c paces PATH3 then. */
int ipu_movie_active(void);
/* FILEIO HLE: a movie file was opened (+1) or closed (-1). */
void ipu_movie_file(int delta);
static inline int ipu_owns_addr(uint32_t phys) {
    uint32_t page = phys & 0xFFFFFF00u;
    return (page == 0x10002000u || page == 0x10007000u ||
            (phys & 0xFFFFFB00u) == 0x1000B000u || (phys & 0xFFFFFB00u) == 0x1000D000u) &&
           ipu_hle_enabled();
}
