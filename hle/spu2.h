#pragma once
#include <stdint.h>

/* SPU2 voice mixer driven by the libsd calls of the emulated IOP (hle/iop.c).
 * 2 cores x 24 voices, PS-ADPCM, ADSR, per-voice volume/pitch, core input (BlockTrans PCM),
 * core0 -> core1 external input, master volume. No reverb, no pitch modulation. */

#define SPU2_RAM_SIZE 0x200000u
#define SPU2_RATE     48000
extern uint8_t g_spu_ram[SPU2_RAM_SIZE];

void     sd_init(void);
void     sd_set_param(uint32_t entry, uint32_t value);
uint32_t sd_get_param(uint32_t entry);
void     sd_set_switch(uint32_t entry, uint32_t value);
uint32_t sd_get_switch(uint32_t entry);
void     sd_set_addr(uint32_t entry, uint32_t value);
uint32_t sd_get_addr(uint32_t entry);
void     sd_set_core_attr(uint32_t entry, uint32_t value);

/* Core input (memin) block transfer from IOP RAM, the libsd sceSdBlockTrans model. */
void     spu2_block_start(int ch, uint32_t iop_addr, uint32_t size, int loop);
void     spu2_block_stop(int ch);
int      spu2_block_active(int ch);
uint32_t spu2_block_status(int ch);              /* (half << 24) | addr */
int      spu2_frames_to_irq(int ch);             /* frames until the next half boundary */

/* Render n stereo frames into out (interleaved L/R). Returns a bitmask of block-transfer
 * channels whose half-buffer boundary was crossed (libsd transfer interrupts to raise). */
uint32_t spu2_render(int16_t *out, int frames, const uint8_t *iop_ram);
void     spu2_debug_dump(void);
