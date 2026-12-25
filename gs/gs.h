#pragma once
#include <stdint.h>
#include "ee_ctx.h"

#define GS_VRAM_SIZE (4u * 1024u * 1024u)

void gs_init(void);
void gs_reset(void);
void gs_shutdown(void); /* drain the rasterizer queue and join its threads (GS thread only) */
/* Use the hardware renderer (gs/gs_hw_front.h) from the next displayed frame on / is it drawing? */
void gs_hw_enable(int on);
int  gs_hw_active(void);
/* 1 while the displayed frames contain 3D geometry (0: movies, loading art, flat menus). */
int  gs_frame_is_3d(void);

/* Privileged GS register writes (0x12000000..0x12001080) */
void gs_priv_wr64(uint32_t phys, uint64_t val);
uint64_t gs_priv_rd64(uint32_t phys);

/* EE read-back of a GIF local->host transfer (VIF1 DMA with DIR = 0): waits for the GS */
void gs_local_to_host(uint8_t *dst, uint32_t qwc);
/* Wait until the GS thread has processed everything queued so far (gs/gs_async.c) */
void gs_async_sync(void);
/* VIF1/VU1 on its own thread (gs/gs_async.c): vu1_async_vif queues complete VIF1 commands;
 * vu1_async_sync must run before the EE thread touches VU1 state directly. */
int  vu1_async_on(void);
void vu1_async_vif(const uint32_t *words, uint32_t count);
void vu1_async_sync(void);
void gs_async_wait_stats(uint64_t *us, uint64_t *count);
/* VBLANKs since boot by the guest clock, delivered or not yet (hle/kernel.c); drives CSR.VSINT/FIELD */
uint64_t moh_vblank_index(void);
uint64_t moh_vsint_cleared(void); /* the same when CSR.VSINT is cleared: the index that counts as seen */

/* GIF DMA kick (normal or chain mode from EE RAM) */
uint32_t gs_gif_dma_kick(EEContext *ctx, uint32_t chcr, uint32_t madr, uint32_t qwc, uint32_t *tadr_io);

/* Submit raw qwords directly to GIF (from GIF FIFO or VIF1 DIRECT/DIRECTHL) */
void gs_gif_feed(const uint8_t *data, uint32_t qwc);
uint32_t gs_gif_feed_packet(const uint8_t *data, uint32_t max_qwc);

/* Read back current display framebuffer as RGBA8888 (width x height) */
void gs_get_framebuffer(uint32_t *out_rgba, int *out_w, int *out_h);

/* Stats & headless verification dump */
uint64_t gs_get_kick_count(void);
void     gs_set_raster(int on);
uint64_t gs_get_draw_count(void);
uint32_t gs_get_flip_count(void);
/* Record the GIF stream of the next <flips> displayed frames for tools/gsreplay.c */
void     gs_record_request(const char *path, int flips);
/* CPU time (ms, cumulative) of the rasterizer workers, the GS thread and the VU1 thread */
double   gs_worker_cpu_ms(void);
void     gs_async_cpu_ms(double *gs_ms, double *vu_ms);
void     gs_async_note_input(void);  /* game thread: the pad state for this frame is read now */
void     gs_async_pace_report(void); /* print frame interval and input latency percentiles */
int      gs_dump_ppm(const char *path);
int      gs_dump_fbp_ppm(const char *path, uint32_t fbp, uint32_t fbw);
