#pragma once
/* Interface between the GS register front end (gs/gs.c, gs/gs_hw_front.h) and the hardware renderer
 * (render/src/gs_hw.rs). All moh_hw_* calls come from the GS thread unless noted. */
#include <stdint.h>

typedef struct {
    float    x, y;        /* window coordinates in GS pixels (XYOFFSET removed) */
    float    z;           /* depth / 2^32 (Z32), 2^24 (Z24) or 2^16 (Z16) */
    uint32_t rgba;
    float    s, t, q;     /* STQ, or UV in texels with q = 1 */
    uint32_t fog;         /* 0..255 */
} GsHwVtx;

typedef struct {
    float    x0, y0, x1, y1;    /* first and second vertex, GS pixels */
    float    u0, v0, u1, v1;    /* texels at the vertices */
    float    z;
    uint32_t rgba, fog, pad;
} GsHwSpr;

enum { GSHW_TEX = 1, GSHW_ABE = 2, GSHW_FGE = 4, GSHW_FBA = 8, GSHW_PABE = 16, GSHW_COLCLAMP = 32,
       GSHW_BILINEAR = 64, GSHW_PERSP = 128, GSHW_DITHER = 256, GSHW_ZWRITE = 512, GSHW_SPRITE = 1024 };

/* One batch of primitives that share all state. The first part (up to `v`) is compared with memcmp. */
typedef struct {
    uint32_t flags;             /* GSHW_*; PERSP and SPRITE are set per batch */
    uint32_t fbp, fbw, fpsm, fbmsk;
    uint32_t zbp, zpsm, ztst;   /* ztst: 0 never, 1 always, 2 gequal, 3 greater (ZTE = 0 -> 1) */
    uint32_t test;              /* TEST register, low bits */
    uint32_t alpha, fix;        /* ALPHA register: A B C D in bits 0..7, FIX */
    uint32_t fogcol, texa;      /* TEXA: TA0 | TA1 << 8 | AEM << 16 */
    uint32_t tbp, tbw, tpsm, tcc, tfx;
    int32_t  tw, th;
    uint32_t wms, wmt;
    int32_t  minu, maxu, minv, maxv;
    int32_t  sc[4];             /* scissor x0, y0, x1, y1 (exclusive), GS pixels */
    uint32_t palver;            /* identity of the palette */
    uint32_t pal_n;             /* 0, 16 or 256 entries */
    uint64_t pal_hash;
    const uint32_t *pal;
    /* batch */
    int32_t  bb[4];             /* covered pixels x0, y0, x1, y1 (exclusive), inside the scissor */
    float    uvb[4];            /* texel bounds of the vertices */
    uint32_t amin, amax;        /* vertex alpha range */
    const GsHwVtx  *v;
    const uint32_t *idx;
    const GsHwSpr  *spr;
    uint32_t nv, ni, nspr, pad;
} GsHwDraw;

/* gs.c -> renderer */
void moh_hw_draw(const GsHwDraw *d);
/* The CPU wrote a rectangle of GS memory (upload, software raster, local copy): the memory wins there. */
void moh_hw_cpu_wrote(uint32_t bp, uint32_t bw, uint32_t psm, int32_t x, int32_t y, int32_t w, int32_t h);
/* Is any part of the rectangle newer on the GPU than in GS memory? */
int  moh_hw_gpu_owned(uint32_t bp, uint32_t bw, uint32_t psm, int32_t x, int32_t y, int32_t w, int32_t h);
/* Copy such parts back to GS memory (waits for the GPU). */
void moh_hw_read_back(uint32_t bp, uint32_t bw, uint32_t psm, int32_t x, int32_t y, int32_t w, int32_t h);
void moh_hw_flip(uint32_t fbp, uint32_t fbw, uint32_t psm, uint32_t w, uint32_t h);
/* Everything may have changed (state load, start of hardware rendering): GS memory is the truth. */
void moh_hw_reset(const uint8_t *vram);
int  moh_hw_ready(void);                 /* 1 once a GPU device exists */
/* Last displayed frame as RGBA8: native 640x448 (scaled = 0) or in render resolution (any thread). */
int  moh_hw_capture(uint32_t *out, uint32_t cap_px, uint32_t *w, uint32_t *h, int scaled);
/* Device without a window, for tools and headless runs (any thread). 1 on success. */
int  moh_hw_init_offscreen(void);
void moh_hw_finish(void);                /* wait until the GPU has done everything */
void moh_hw_stats(char *buf, uint32_t cap);

/* renderer -> gs.c: GS memory access in pixel coordinates (rectangles that do not wrap) */
void     gs_hw_read_rect(uint32_t bp, uint32_t bw, uint32_t psm, int32_t x, int32_t y, int32_t w, int32_t h, uint32_t *raw);
void     gs_hw_write_rect(uint32_t bp, uint32_t bw, uint32_t psm, int32_t x, int32_t y, int32_t w, int32_t h, const uint32_t *raw);
/* Decode a texture rectangle to RGBA8 (raw GS alpha) with the given palette and TEXA */
void     gs_hw_decode(uint32_t bp, uint32_t bw, uint32_t psm, int32_t x, int32_t y, int32_t w, int32_t h,
                      const uint32_t *pal, uint32_t texa, uint32_t *out);
/* 256-byte blocks (0..16383) that a rectangle touches, each once; returns the count (at most cap) */
uint32_t gs_hw_blocks(uint32_t bp, uint32_t bw, uint32_t psm, int32_t x, int32_t y, int32_t w, int32_t h, uint16_t *out, uint32_t cap);
/* Hash of the contents of such blocks */
uint64_t gs_hw_hash_blocks(const uint16_t *blk, uint32_t n, uint64_t seed);
/* Byte address of a pixel (PSMT4: nibble address) */
uint32_t gs_hw_addr(uint32_t bp, uint32_t bw, uint32_t psm, uint32_t x, uint32_t y);
