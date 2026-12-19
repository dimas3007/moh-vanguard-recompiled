#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include "gs.h"
#include "ee_mem.h"

/* PS2 Graphics Synthesizer (GS) HLE:
 * - 4 MB VRAM + 32-bit Z-buffer
 * - GIF DMA Normal & Chain + PACKED / REGLIST / IMAGE parser
 * - TEX0_1 (PSMCT32 / PSMCT16 / PSMT8 / PSMT4 + CLUT), UV & perspective ST/Q
 * - ALPHA_1 blending + TEST_1 alpha/depth test + exact barycentric triangle & sprite rasterizer
 * Feeds the native Rust wgpu (DX12 / Vulkan) GPU presenter.
 */
static uint8_t  g_vram[GS_VRAM_SIZE];
static uint32_t g_zbuf[640 * 448];
static uint32_t g_present_fb[640 * 448];
static int      g_present_valid = 0;
static uint64_t g_gif_kicks = 0;
static uint64_t g_draw_prims = 0;
static uint64_t g_hwreg_bytes = 0;

/* Privileged registers */
static uint64_t g_dispfb1 = 0, g_dispfb2 = 0;
static uint64_t g_display1 = 0, g_display2 = 0;
static uint64_t g_pmode = 0;

/* Internal GS registers */
static uint32_t g_frame_fbp = 0;   /* base pointer in 2048-word (8KB) blocks */
static uint32_t g_frame_fbw = 10;  /* width in 64-pixel units (10 = 640px) */
static uint32_t g_frame_psm = 0;   /* 0=PSMCT32, 2=PSMCT16 */
static uint32_t g_frame_fbmsk = 0; /* 32-bit write mask: 1 = protect bit */
static int32_t  g_xyoff_x = 0, g_xyoff_y = 0; /* 12.4 fixed-point */
static int32_t  g_sc_x0 = 0, g_sc_x1 = 639, g_sc_y0 = 0, g_sc_y1 = 447;

/* TEX0_1 */
static uint32_t g_tex_tbp = 0;     /* 64-word (256-byte) blocks */
static uint32_t g_tex_tbw = 1;     /* 64-pixel units */
static uint32_t g_tex_psm = 0;
static uint32_t g_tex_tw  = 64;
static uint32_t g_tex_th  = 64;
static uint32_t g_tex_tcc = 1;     /* 0=RGB, 1=RGBA */
static uint32_t g_tex_tfx = 0;     /* 0=MODULATE, 1=DECAL */
static uint32_t g_tex_cbp = 0;     /* CLUT base in 256-byte blocks */
static uint32_t g_tex_cpsm = 0;
static uint32_t g_tex_csm = 0;
static uint32_t g_tex_csa = 0;

/* TEST_1 & ALPHA_1 */
static uint64_t g_test1  = 0x0000000000030000ull; /* ZTE=1, ZTST=GEQUAL */
static uint64_t g_alpha1 = 0x0000000000000044ull; /* (Cs - Cd) * As + Cd */
static uint32_t g_zmsk   = 0;
static uint32_t g_colclamp = 1;  /* COLCLAMP: 1 = clamp 0..255, 0 = wrap */
static uint32_t g_pabe = 0;      /* PABE: blend only pixels whose source alpha MSB is set */
static uint32_t g_fba = 0;       /* FBA_1: force alpha MSB on write */
static int      g_px_rgb_only = 0; /* AFAIL=RGB_ONLY for the pixel being written */

/* BITBLTBUF / TRXPOS / TRXREG / TRXDIR state */
static uint32_t g_dbp = 0, g_dbw = 10, g_dpsm = 0;
static uint32_t g_dsax = 0, g_dsay = 0;
static uint32_t g_rrw = 0, g_rrh = 0;
static uint32_t g_trx_x = 0, g_trx_y = 0;
static int      g_trx_active = 0;
static uint8_t  g_trx24_buf[3];
static int      g_trx24_len = 0;

/* Current primitive & vertex queue */
static uint32_t g_prim = 0;
static uint32_t g_prmode = 0;
static uint32_t g_prmodecont = 1;
static uint32_t g_rgba = 0x80808080u;

static inline uint32_t gs_eff_prim(void) {
    return g_prmodecont ? g_prim : ((g_prim & 7u) | (g_prmode & ~7u));
}
static float    g_st_s = 0.0f, g_st_t = 0.0f, g_st_q = 1.0f;
static float    g_uv_u = 0.0f, g_uv_v = 0.0f;

typedef struct {
    int32_t  x, y;
    uint32_t z;
    uint32_t rgba;
    float    u, v;
    float    s, t, q;
} GsVtx;

/* PATH3 pacing during movies (see p3_pump below) */
static int g_p3_pump_req;
static void p3_draw_used_tex(uint32_t tbp);
static void p3_flush_all(void);

static GsVtx g_vq[4];
static int   g_vq_len = 0;

/* Native Hardware GPU Draw-List (double-buffered between EE thread & wgpu render thread) */
#define GS_GPU_MAX_VTX 262144u
#define GS_GPU_MAX_CMD 16384u
static CRITICAL_SECTION g_gpu_lock;
static int              g_gpu_lock_init = 0;
static int              g_gpu_mode = 0;
static uint32_t         g_vram_gen = 1;
static int              g_gpu_seen_8c = 0;

static GsGpuVertex g_gpu_vtx_back[GS_GPU_MAX_VTX];
static uint32_t    g_gpu_vtx_back_cnt = 0;
static GsGpuCmd    g_gpu_cmd_back[GS_GPU_MAX_CMD];
static uint32_t    g_gpu_cmd_back_cnt = 0;

static GsGpuVertex g_gpu_vtx_front[GS_GPU_MAX_VTX];
static uint32_t    g_gpu_vtx_front_cnt = 0;
static GsGpuCmd    g_gpu_cmd_front[GS_GPU_MAX_CMD];
static uint32_t    g_gpu_cmd_front_cnt = 0;

#define GS_GPU_TEX_SLOTS 128u
typedef struct {
    uint32_t  tbp, tbw, psm, tw, th, cbp, cpsm, csa;
    uint32_t  vram_gen;
    uint32_t  snap_id;
    uint32_t *pixels;
    uint32_t  cap_px;
} GsTexSnap;

static GsTexSnap g_tex_snaps[GS_GPU_TEX_SLOTS];
static uint32_t  g_tex_snap_cursor = 0;
static uint32_t  g_tex_snap_next_id = 1;

static uint32_t gs_gpu_capture_tex(uint32_t tbp, uint32_t tbw, uint32_t psm,
                                   uint32_t tw, uint32_t th, uint32_t cbp) {
    if (tw == 0) tw = 1; if (tw > 1024) tw = 1024;
    if (th == 0) th = 1; if (th > 1024) th = 1024;
    for (uint32_t i = 0; i < GS_GPU_TEX_SLOTS; i++) {
        GsTexSnap *s = &g_tex_snaps[i];
        if (s->snap_id != 0 && s->vram_gen == g_vram_gen &&
            s->tbp == tbp && s->tbw == tbw && s->psm == psm &&
            s->tw == tw && s->th == th && s->cbp == cbp &&
            s->cpsm == g_tex_cpsm && s->csa == g_tex_csa) {
            return s->snap_id;
        }
    }
    if (g_gpu_lock_init) EnterCriticalSection(&g_gpu_lock);
    GsTexSnap *s = &g_tex_snaps[g_tex_snap_cursor % GS_GPU_TEX_SLOTS];
    g_tex_snap_cursor++;
    uint32_t need_px = tw * th;
    if (s->cap_px < need_px) {
        uint32_t *nb = (uint32_t *)realloc(s->pixels, (size_t)need_px * 4u);
        if (nb) { s->pixels = nb; s->cap_px = need_px; }
    }
    uint32_t id = 0;
    if (s->pixels && s->cap_px >= need_px) {
        gs_decode_texture_rgba(tbp, tbw, psm, tw, th, cbp, s->pixels);
        s->tbp = tbp; s->tbw = tbw; s->psm = psm;
        s->tw = tw; s->th = th; s->cbp = cbp;
        s->cpsm = g_tex_cpsm; s->csa = g_tex_csa;
        s->vram_gen = g_vram_gen;
        id = g_tex_snap_next_id++;
        if (g_tex_snap_next_id == 0) g_tex_snap_next_id = 1;
        s->snap_id = id;
    }
    if (g_gpu_lock_init) LeaveCriticalSection(&g_gpu_lock);
    return id;
}

const uint32_t *gs_gpu_get_tex_pixels(uint32_t snap_id, uint32_t *out_w, uint32_t *out_h) {
    if (snap_id == 0) return NULL;
    for (uint32_t i = 0; i < GS_GPU_TEX_SLOTS; i++) {
        GsTexSnap *s = &g_tex_snaps[i];
        if (s->snap_id == snap_id && s->pixels) {
            if (out_w) *out_w = s->tw;
            if (out_h) *out_h = s->th;
            return s->pixels;
        }
    }
    return NULL;
}

static void gs_gpu_publish_frame(void) {
    if (!g_gpu_lock_init) return;
    EnterCriticalSection(&g_gpu_lock);
    if (g_gpu_cmd_back_cnt > 0 && g_gpu_vtx_back_cnt > 0) {
        memcpy(g_gpu_vtx_front, g_gpu_vtx_back, (size_t)g_gpu_vtx_back_cnt * sizeof(GsGpuVertex));
        memcpy(g_gpu_cmd_front, g_gpu_cmd_back, (size_t)g_gpu_cmd_back_cnt * sizeof(GsGpuCmd));
        g_gpu_vtx_front_cnt = g_gpu_vtx_back_cnt;
        g_gpu_cmd_front_cnt = g_gpu_cmd_back_cnt;
    }
    g_gpu_vtx_back_cnt = 0;
    g_gpu_cmd_back_cnt = 0;
    LeaveCriticalSection(&g_gpu_lock);
}

static void gs_gpu_push_verts(const GsGpuVertex *verts, uint32_t vcnt, uint32_t ep, int is_3d_tri) {
    if (g_gpu_vtx_back_cnt + vcnt > GS_GPU_MAX_VTX) return;
    uint32_t textured = (ep >> 4) & 1u;
    uint32_t abe      = (ep >> 6) & 1u;
    uint32_t ate      = (uint32_t)(g_test1 & 1u);
    uint32_t zte      = (uint32_t)((g_test1 >> 16) & 1u);
    uint32_t flags    = (textured ? 1u : 0u) | (abe ? 2u : 0u) | (is_3d_tri ? 4u : 0u)
                      | (ate ? 8u : 0u) | (zte ? 16u : 0u) | (g_zmsk ? 32u : 0u);
    uint32_t alpha_lo  = (uint32_t)(g_alpha1 & 0xFFFFFFFFu);
    uint32_t alpha_fix = (uint32_t)((g_alpha1 >> 32) & 0xFFu);
    uint32_t test_lo   = (uint32_t)(g_test1 & 0xFFFFFFFFu);

    uint32_t first_v = g_gpu_vtx_back_cnt;
    memcpy(&g_gpu_vtx_back[first_v], verts, (size_t)vcnt * sizeof(GsGpuVertex));
    g_gpu_vtx_back_cnt += vcnt;

    uint32_t snap_id = textured
        ? gs_gpu_capture_tex(g_tex_tbp, g_tex_tbw, g_tex_psm,
                             g_tex_tw ? g_tex_tw : 1u, g_tex_th ? g_tex_th : 1u, g_tex_cbp)
        : 0u;

    /* Batch with previous command if state matches identically */
    if (g_gpu_cmd_back_cnt > 0) {
        GsGpuCmd *prev = &g_gpu_cmd_back[g_gpu_cmd_back_cnt - 1];
        if (prev->flags == flags &&
            prev->alpha_lo == alpha_lo && prev->alpha_fix == alpha_fix &&
            prev->test_lo == test_lo &&
            prev->sc_x0 == g_sc_x0 && prev->sc_y0 == g_sc_y0 &&
            prev->sc_x1 == g_sc_x1 && prev->sc_y1 == g_sc_y1 &&
            (!textured || (prev->tbp == g_tex_tbp && prev->tbw == g_tex_tbw &&
                           prev->psm == g_tex_psm && prev->tw == g_tex_tw &&
                           prev->th == g_tex_th && prev->cbp == g_tex_cbp &&
                           prev->tcc == g_tex_tcc && prev->tfx == g_tex_tfx &&
                           prev->vram_gen == snap_id))) {
            prev->vertex_count += vcnt;
            return;
        }
    }
    if (g_gpu_cmd_back_cnt >= GS_GPU_MAX_CMD) return;
    GsGpuCmd *c = &g_gpu_cmd_back[g_gpu_cmd_back_cnt++];
    c->first_vertex = first_v;
    c->vertex_count = vcnt;
    c->tbp = g_tex_tbp; c->tbw = g_tex_tbw; c->psm = g_tex_psm;
    c->tw = g_tex_tw ? g_tex_tw : 1u; c->th = g_tex_th ? g_tex_th : 1u;
    c->cbp = g_tex_cbp; c->tcc = g_tex_tcc; c->tfx = g_tex_tfx;
    c->flags = flags;
    c->alpha_lo = alpha_lo; c->alpha_fix = alpha_fix;
    c->test_lo = test_lo;
    c->sc_x0 = g_sc_x0; c->sc_y0 = g_sc_y0; c->sc_x1 = g_sc_x1; c->sc_y1 = g_sc_y1;
    c->vram_gen = snap_id;
}

void gs_set_gpu_mode(int enabled) {
    g_gpu_mode = enabled ? 1 : 0;
}

void gs_gpu_acquire_frame(const GsGpuVertex **out_vtx, uint32_t *out_vtx_cnt,
                          const GsGpuCmd **out_cmd, uint32_t *out_cmd_cnt) {
    if (g_gpu_lock_init) EnterCriticalSection(&g_gpu_lock);
    if (out_vtx)     *out_vtx     = g_gpu_vtx_front;
    if (out_vtx_cnt) *out_vtx_cnt = g_gpu_vtx_front_cnt;
    if (out_cmd)     *out_cmd     = g_gpu_cmd_front;
    if (out_cmd_cnt) *out_cmd_cnt = g_gpu_cmd_front_cnt;
}

void gs_gpu_release_frame(void) {
    if (g_gpu_lock_init) LeaveCriticalSection(&g_gpu_lock);
}

void gs_init(void) {
    if (!g_gpu_lock_init) {
        InitializeCriticalSection(&g_gpu_lock);
        g_gpu_lock_init = 1;
    }
    memset(g_vram, 0, sizeof(g_vram));
    memset(g_zbuf, 0, sizeof(g_zbuf));
    g_gif_kicks = 0;
    g_draw_prims = 0;
    g_hwreg_bytes = 0;
    g_frame_fbp = 0;
    g_frame_fbw = 10;
    g_frame_psm = 0;
    g_frame_fbmsk = 0;
    g_trx_active = 0;
    g_vq_len = 0;
    g_st_q = 1.0f;
    g_vram_gen = 1;
    g_gpu_seen_8c = 0;
    g_gpu_vtx_back_cnt = 0;
    g_gpu_cmd_back_cnt = 0;
    g_gpu_vtx_front_cnt = 0;
    g_gpu_cmd_front_cnt = 0;
}

void gs_reset(void) {
    g_trx_active = 0;
    g_vq_len = 0;
}

static inline uint32_t vram_get_px32(uint32_t bp_blk, uint32_t bw_64, int32_t x, int32_t y);

/* MOH_GS_STATS=1: per displayed frame, print prim counts per (FRAME, ZBUF, TEST) state and time spent rasterizing. */
static int g_stats_on = -1;
typedef struct { uint32_t fbp, fpsm, fbmsk, zbp, zpsm, zmsk, test; uint32_t prims, tex; uint64_t px; uint32_t prim, alpha, tbp, tpsm, tw, th, rgba; } GsStatRow;
static GsStatRow *g_stat_cur = NULL;
static GsStatRow g_stat_rows[24];
static int g_stat_n = 0;
static uint64_t g_stat_raster_ticks = 0;
static uint32_t g_zbuf_zbp = 0, g_zbuf_psm = 0;
static void gs_stat_prim(int textured) {
    if (g_stats_on <= 0) return;
    uint32_t t = (uint32_t)g_test1;
    for (int i = 0; i < g_stat_n; i++) {
        GsStatRow *r = &g_stat_rows[i];
        if (r->fbp == g_frame_fbp && r->fpsm == g_frame_psm && r->fbmsk == g_frame_fbmsk &&
            r->zbp == g_zbuf_zbp && r->zpsm == g_zbuf_psm && r->zmsk == g_zmsk && r->test == t &&
            r->prim == (gs_eff_prim() & 0x7F8u) && r->alpha == (uint32_t)(g_alpha1 & 0xFF) && r->tbp == g_tex_tbp) {
            r->prims++; r->tex += (uint32_t)textured; g_stat_cur = r; return;
        }
    }
    if (g_stat_n < 24) {
        GsStatRow r = { g_frame_fbp, g_frame_psm, g_frame_fbmsk, g_zbuf_zbp, g_zbuf_psm, g_zmsk, t, 1, (uint32_t)textured, 0,
                        gs_eff_prim() & 0x7F8u, (uint32_t)(g_alpha1 & 0xFF), g_tex_tbp, g_tex_psm, g_tex_tw, g_tex_th, g_rgba };
        g_stat_rows[g_stat_n] = r;
        g_stat_cur = &g_stat_rows[g_stat_n++];
    }
}
static void gs_stat_flush(uint64_t dispfb) {
    if (g_stats_on < 0) { const char *e = getenv("MOH_GS_STATS"); g_stats_on = (e && *e && *e != '0') ? 1 : 0; }
    if (g_stats_on <= 0) return;
    static LARGE_INTEGER freq, last;
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    if (!freq.QuadPart) { QueryPerformanceFrequency(&freq); last = now; }
    double frame_ms = (double)(now.QuadPart - last.QuadPart) * 1000.0 / (double)freq.QuadPart;
    double rast_ms = (double)g_stat_raster_ticks * 1000.0 / (double)freq.QuadPart;
    last = now;
    printf("[GS-STATS] flip dispfb=0x%llX frame=%.1fms raster=%.1fms rows=%d\n",
           (unsigned long long)dispfb, frame_ms, rast_ms, g_stat_n);
    for (int i = 0; i < g_stat_n; i++) {
        GsStatRow *r = &g_stat_rows[i];
        printf("    fbp=0x%03X psm=0x%02X fbmsk=0x%08X zbp=0x%03X zpsm=0x%02X zmsk=%u test=0x%05X prims=%u tex=%u px=%llu"
               " prim=0x%03X alpha=0x%02X tbp=0x%04X tpsm=0x%02X %ux%u rgba=0x%08X\n",
               r->fbp, r->fpsm, r->fbmsk, r->zbp, r->zpsm, r->zmsk, r->test, r->prims, r->tex, (unsigned long long)r->px,
               r->prim, r->alpha, r->tbp, r->tpsm, r->tw, r->th, r->rgba);
    }
    g_stat_n = 0;
    g_stat_cur = NULL;
    g_stat_raster_ticks = 0;
}

void gs_priv_wr64(uint32_t phys, uint64_t val) {
    switch (phys) {
        case 0x12000000u: g_pmode = val; break;
        case 0x12000070u: g_dispfb1 = val; break;
        case 0x12000080u: g_display1 = val; break;
        case 0x12000090u: { /* DISPFB2: front-buffer swap -> snapshot tear-free frame! */
            g_dispfb2 = val;
            p3_flush_all();
            gs_stat_flush(val);
            if (!g_gpu_mode) {
                uint32_t fbp = (uint32_t)(val & 0x1FFu);
                uint32_t fbw = (uint32_t)((val >> 9) & 0x3Fu);
                if (fbw == 0) fbw = 10;
                for (int y = 0; y < 448; y++) {
                    for (int x = 0; x < 640; x++) {
                        g_present_fb[y * 640 + x] = vram_get_px32(fbp * 32u, fbw, x, y);
                    }
                }
                g_present_valid = 1;
            } else if (g_gpu_cmd_back_cnt > 0) {
                gs_gpu_publish_frame();
            }
            break;
        }
        case 0x120000A0u: g_display2 = val; break;
        case 0x12001000u: /* GS_CSR */
            if (val & 0x200u) gs_reset();
            break;
        default: break;
    }
}

uint64_t gs_priv_rd64(uint32_t phys) {
    static uint32_t csr_cnt = 0;
    if (phys == 0x12001000u) {
        csr_cnt++;
        return 0x00000008ull | ((uint64_t)(csr_cnt & 1u) << 13);
    }
    return 0;
}

/* Exact PS2 GS VRAM Page/Block/Column Swizzle Bit-Permutations (PCSX2 / Sony GS Manual)
 * Required because EAGL uploads PSMT4/PSMT8 textures via PSMCT32 DMA swizzling! */
static inline uint32_t gs_addr_psmct32(uint32_t bp_blk, uint32_t bw_64, uint32_t x, uint32_t y) {
    uint32_t bw = bw_64 ? bw_64 : 1u;
    uint32_t px = x & 63u, py = y & 31u;
    uint32_t bx = px >> 3, by = py >> 3;
    uint32_t blk = (bx & 1u) | ((by & 1u) << 1) | ((bx & 2u) << 1) | ((by & 2u) << 2) | ((bx & 4u) << 2);
    uint32_t col = (px & 1u) | ((px & 6u) << 1) | ((py & 1u) << 1) | ((py & 6u) << 3);
    uint32_t page = (y >> 5) * bw + (x >> 6);
    return (((bp_blk + page * 32u + blk) * 256u) + col * 4u) & (GS_VRAM_SIZE - 1u);
}

static inline uint32_t gs_addr_psmct16(uint32_t bp_blk, uint32_t bw_64, uint32_t x, uint32_t y, int is_16s) {
    static const uint8_t b16s[8][4] = {
        { 0, 2,16,18 }, { 1, 3,17,19 }, { 8,10,24,26 }, { 9,11,25,27 },
        { 4, 6,20,22 }, { 5, 7,21,23 }, {12,14,28,30 }, {13,15,29,31 }
    };
    uint32_t bw = bw_64 ? bw_64 : 1u;
    uint32_t px = x & 63u, py = y & 63u;
    uint32_t bx = px >> 4, by = py >> 3;
    uint32_t blk = is_16s ? b16s[by][bx]
                          : ((by & 1u) | ((bx & 1u) << 1) | ((by & 2u) << 1) | ((bx & 2u) << 2) | ((by & 4u) << 2));
    uint32_t col = ((px & 1u) << 1) | ((px & 2u) << 2) | ((px & 4u) << 2) | ((px & 8u) >> 3) |
                   ((py & 1u) << 2) | ((py & 6u) << 4);
    uint32_t page = (y >> 6) * bw + (x >> 6);
    return (((bp_blk + page * 32u + blk) * 256u) + col * 2u) & (GS_VRAM_SIZE - 1u);
}

static inline uint32_t gs_addr_psmt8(uint32_t bp_blk, uint32_t bw_64, uint32_t x, uint32_t y) {
    uint32_t bw = (bw_64 + 1u) >> 1;
    if (bw == 0) bw = 1u;
    uint32_t px = x & 127u, py = y & 63u;
    uint32_t bx = px >> 4, by = py >> 4;
    uint32_t blk = (bx & 1u) | ((by & 1u) << 1) | ((bx & 2u) << 1) | ((by & 2u) << 2) | ((bx & 4u) << 2);
    uint32_t col = ((px & 1u) << 2) | ((px & 2u) << 3) | ((px & 4u) << 3) | ((px & 8u) >> 2) |
                   ((py & 1u) << 3) | ((py & 2u) >> 1) | ((py & 4u) << 4) | ((py & 8u) << 4);
    col ^= (((py >> 1) ^ (py >> 2)) & 1u) << 5;
    uint32_t page = (y >> 6) * bw + (x >> 7);
    return (((bp_blk + page * 32u + blk) * 256u) + col) & (GS_VRAM_SIZE - 1u);
}

/* Returns nibble index (byte_off = ret >> 1, high_nibble = ret & 1) */
static inline uint32_t gs_nibble_psmt4(uint32_t bp_blk, uint32_t bw_64, uint32_t x, uint32_t y) {
    uint32_t bw = (bw_64 + 1u) >> 1;
    if (bw == 0) bw = 1u;
    uint32_t px = x & 127u, py = y & 127u;
    uint32_t bx = px >> 5, by = py >> 4;
    uint32_t blk = (by & 1u) | ((bx & 1u) << 1) | ((by & 2u) << 1) | ((bx & 2u) << 2) | ((by & 4u) << 2);
    uint32_t col = ((px & 1u) << 3) | ((px & 2u) << 4) | ((px & 4u) << 4) | ((px & 8u) >> 2) |
                   ((px & 16u) >> 2) | ((py & 1u) << 4) | ((py & 2u) >> 1) | ((py & 4u) << 5) | ((py & 8u) << 5);
    col ^= (((py >> 1) ^ (py >> 2)) & 1u) << 6;
    uint32_t page = (y >> 7) * bw + (x >> 7);
    uint32_t byte_base = ((bp_blk + page * 32u + blk) * 256u) & (GS_VRAM_SIZE - 1u);
    return (byte_base << 1) + col;
}

static inline uint32_t vram_get_px32(uint32_t bp_blk, uint32_t bw_64, int32_t x, int32_t y) {
    if (x < 0 || y < 0) return 0;
    uint32_t off = gs_addr_psmct32(bp_blk, bw_64, (uint32_t)x, (uint32_t)y);
    uint32_t px;
    memcpy(&px, g_vram + off, 4);
    return px;
}

static inline void vram_put_px32(uint32_t fbp_8k, uint32_t fbw_64, int32_t x, int32_t y, uint32_t rgba) {
    uint32_t msk = g_frame_fbmsk;
    if (g_px_rgb_only) msk |= 0xFF000000u;
    if (g_frame_psm == 1u) msk |= 0xFF000000u; /* PSMCT24: no alpha channel */
    if (x < 0 || y < 0 || fbw_64 == 0 || msk == 0xFFFFFFFFu) return;
    if ((uint32_t)x >= fbw_64 * 64u || y >= 2048) return;
    if (g_fba) rgba |= 0x80000000u;
    uint32_t off = gs_addr_psmct32(fbp_8k * 32u, fbw_64, (uint32_t)x, (uint32_t)y);
    if (msk != 0u) {
        uint32_t old_px;
        memcpy(&old_px, g_vram + off, 4);
        rgba = (old_px & msk) | (rgba & ~msk);
    }
    memcpy(g_vram + off, &rgba, 4);
}

static void gs_hwreg_write64(uint64_t val) {
    if (!g_trx_active || g_rrw == 0 || g_rrh == 0) return;
    g_hwreg_bytes += 8;
    if (g_dpsm == 0) { /* PSMCT32 */
        for (int i = 0; i < 2; i++) {
            uint32_t px = (uint32_t)((val >> (i * 32)) & 0xFFFFFFFFu);
            uint32_t off = gs_addr_psmct32(g_dbp, g_dbw, g_dsax + g_trx_x, g_dsay + g_trx_y);
            memcpy(g_vram + off, &px, 4);
            if (++g_trx_x >= g_rrw) { g_trx_x = 0; if (++g_trx_y >= g_rrh) { g_trx_active = 0; break; } }
        }
    } else if (g_dpsm == 1) { /* PSMCT24: 3 bytes/pixel, preserves upper 8 bits [off+3] */
        for (int i = 0; i < 8; i++) {
            g_trx24_buf[g_trx24_len++] = (uint8_t)((val >> (i * 8)) & 0xFFu);
            if (g_trx24_len == 3) {
                uint32_t off = gs_addr_psmct32(g_dbp, g_dbw, g_dsax + g_trx_x, g_dsay + g_trx_y);
                g_vram[off + 0] = g_trx24_buf[0];
                g_vram[off + 1] = g_trx24_buf[1];
                g_vram[off + 2] = g_trx24_buf[2];
                g_trx24_len = 0;
                if (++g_trx_x >= g_rrw) { g_trx_x = 0; if (++g_trx_y >= g_rrh) { g_trx_active = 0; break; } }
            }
        }
    } else if (g_dpsm == 2 || g_dpsm == 10) { /* PSMCT16 / PSMCT16S */
        int is_16s = (g_dpsm == 10);
        for (int i = 0; i < 4; i++) {
            uint16_t p16 = (uint16_t)((val >> (i * 16)) & 0xFFFFu);
            uint32_t off = gs_addr_psmct16(g_dbp, g_dbw, g_dsax + g_trx_x, g_dsay + g_trx_y, is_16s);
            memcpy(g_vram + off, &p16, 2);
            if (++g_trx_x >= g_rrw) { g_trx_x = 0; if (++g_trx_y >= g_rrh) { g_trx_active = 0; break; } }
        }
    } else if (g_dpsm == 0x13) { /* PSMT8 */
        for (int i = 0; i < 8; i++) {
            uint8_t idx = (uint8_t)((val >> (i * 8)) & 0xFFu);
            uint32_t off = gs_addr_psmt8(g_dbp, g_dbw, g_dsax + g_trx_x, g_dsay + g_trx_y);
            g_vram[off] = idx;
            if (++g_trx_x >= g_rrw) { g_trx_x = 0; if (++g_trx_y >= g_rrh) { g_trx_active = 0; break; } }
        }
    } else if (g_dpsm == 0x14) { /* PSMT4 */
        for (int i = 0; i < 16; i++) {
            uint8_t idx = (uint8_t)((val >> (i * 4)) & 0xFu);
            uint32_t nib = gs_nibble_psmt4(g_dbp, g_dbw, g_dsax + g_trx_x, g_dsay + g_trx_y);
            uint32_t off = nib >> 1;
            if (nib & 1u) g_vram[off] = (uint8_t)((g_vram[off] & 0x0Fu) | (idx << 4));
            else          g_vram[off] = (uint8_t)((g_vram[off] & 0xF0u) | idx);
            if (++g_trx_x >= g_rrw) { g_trx_x = 0; if (++g_trx_y >= g_rrh) { g_trx_active = 0; break; } }
        }
    } else if (g_dpsm == 0x1B) { /* PSMT8H: upper 8 bits of PSMCT32 */
        for (int i = 0; i < 8; i++) {
            uint8_t idx = (uint8_t)((val >> (i * 8)) & 0xFFu);
            uint32_t off = gs_addr_psmct32(g_dbp, g_dbw, g_dsax + g_trx_x, g_dsay + g_trx_y);
            g_vram[off + 3] = idx;
            if (++g_trx_x >= g_rrw) { g_trx_x = 0; if (++g_trx_y >= g_rrh) { g_trx_active = 0; break; } }
        }
    } else if (g_dpsm == 0x24 || g_dpsm == 0x2C) { /* PSMT4HL / PSMT4HH: bits 24..27 or 28..31 of PSMCT32 */
        for (int i = 0; i < 16; i++) {
            uint8_t idx = (uint8_t)((val >> (i * 4)) & 0xFu);
            uint32_t off = gs_addr_psmct32(g_dbp, g_dbw, g_dsax + g_trx_x, g_dsay + g_trx_y);
            if (g_dpsm == 0x2C) g_vram[off + 3] = (uint8_t)((g_vram[off + 3] & 0x0Fu) | (idx << 4));
            else                g_vram[off + 3] = (uint8_t)((g_vram[off + 3] & 0xF0u) | idx);
            if (++g_trx_x >= g_rrw) { g_trx_x = 0; if (++g_trx_y >= g_rrh) { g_trx_active = 0; break; } }
        }
    }
}

static inline uint32_t gs_clut_read(uint32_t cbp, uint32_t idx, int is_8bit) {
    uint32_t ci;
    if (is_8bit) {
        ci = (idx & 0xE7u) | ((idx & 0x08u) << 1) | ((idx & 0x10u) >> 1);
    } else {
        ci = (idx & 0xFu) + ((g_tex_csa & 0xFu) << 4);
    }
    int32_t cx = is_8bit ? (int32_t)(ci & 15u) : (int32_t)(ci & 7u);
    int32_t cy = is_8bit ? (int32_t)(ci >> 4)  : (int32_t)(ci >> 3);
    if (g_tex_cpsm == 2u || g_tex_cpsm == 10u) {
        uint32_t off = gs_addr_psmct16(cbp, 1u, (uint32_t)cx, (uint32_t)cy, g_tex_cpsm == 10u);
        uint16_t p16;
        memcpy(&p16, g_vram + off, 2);
        uint32_t r = ((p16 >> 0) & 31u) << 3;
        uint32_t g = ((p16 >> 5) & 31u) << 3;
        uint32_t b = ((p16 >> 10) & 31u) << 3;
        uint32_t a = (p16 & 0x8000u) ? 0x80u : 0x00u;
        return r | (g << 8) | (b << 16) | (a << 24);
    }
    return vram_get_px32(cbp, 1u, cx, cy);
}

static inline uint32_t gs_sample_tex_params(uint32_t tbp, uint32_t tbw, uint32_t psm,
                                            uint32_t tw, uint32_t th, uint32_t cbp,
                                            uint32_t tx, uint32_t ty) {
    if (psm == 0 || psm == 1) {
        uint32_t px = vram_get_px32(tbp, tbw, (int32_t)tx, (int32_t)ty);
        if (psm == 1) px = (px & 0x00FFFFFFu) | 0x80000000u; /* PSMCT24 -> opaque alpha 0x80 */
        return px;
    } else if (psm == 2 || psm == 10) {
        uint32_t off = gs_addr_psmct16(tbp, tbw, tx, ty, psm == 10);
        uint16_t p16;
        memcpy(&p16, g_vram + off, 2);
        uint32_t r = ((p16 >> 0) & 31u) << 3;
        uint32_t g = ((p16 >> 5) & 31u) << 3;
        uint32_t b = ((p16 >> 10) & 31u) << 3;
        uint32_t a = (p16 & 0x8000u) ? 0x80u : 0x00u;
        return r | (g << 8) | (b << 16) | (a << 24);
    } else if (psm == 0x13) { /* PSMT8 + 16x16 CSM1 CLUT */
        uint32_t off = gs_addr_psmt8(tbp, tbw, tx, ty);
        return gs_clut_read(cbp, g_vram[off], 1);
    } else if (psm == 0x14) { /* PSMT4 + 8x2 CLUT */
        uint32_t nib = gs_nibble_psmt4(tbp, tbw, tx, ty);
        uint8_t b = g_vram[nib >> 1];
        uint8_t idx = (nib & 1u) ? (b >> 4) : (b & 0x0Fu);
        return gs_clut_read(cbp, idx, 0);
    } else if (psm == 0x1B) { /* PSMT8H + 16x16 CSM1 CLUT */
        uint32_t off = gs_addr_psmct32(tbp, tbw, tx, ty);
        return gs_clut_read(cbp, g_vram[off + 3], 1);
    } else if (psm == 0x24 || psm == 0x2C) { /* PSMT4HL / PSMT4HH + 8x2 CLUT */
        uint32_t off = gs_addr_psmct32(tbp, tbw, tx, ty);
        uint8_t b = g_vram[off + 3];
        uint8_t idx = (psm == 0x2C) ? (b >> 4) : (b & 0x0Fu);
        return gs_clut_read(cbp, idx, 0);
    }
    (void)tw; (void)th;
    {
        static uint32_t s_unk_psm_mask = 0;
        if (psm < 32 && !(s_unk_psm_mask & (1u << psm))) {
            s_unk_psm_mask |= (1u << psm);
            printf("[GS-WARN] Unsupported texture PSM=0x%X tbp=0x%X cbp=0x%X\n", psm, tbp, cbp);
        }
    }
    return 0x80808080u;
}

static inline uint32_t gs_sample_tex(int32_t u, int32_t v) {
    uint32_t tw = g_tex_tw ? g_tex_tw : 1u;
    uint32_t th = g_tex_th ? g_tex_th : 1u;
    uint32_t tx = (uint32_t)u & (tw - 1u);
    uint32_t ty = (uint32_t)v & (th - 1u);
    return gs_sample_tex_params(g_tex_tbp, g_tex_tbw, g_tex_psm, tw, th, g_tex_cbp, tx, ty);
}

void gs_decode_texture_rgba(uint32_t tbp, uint32_t tbw, uint32_t psm,
                            uint32_t tw, uint32_t th, uint32_t cbp, uint32_t *out_rgba) {
    if (!out_rgba || tw == 0 || th == 0) return;
    if (tw > 1024) tw = 1024;
    if (th > 1024) th = 1024;
    for (uint32_t y = 0; y < th; y++) {
        for (uint32_t x = 0; x < tw; x++) {
            out_rgba[y * tw + x] = gs_sample_tex_params(tbp, tbw, psm, tw, th, cbp, x, y);
        }
    }
}

static inline int gs_shade_and_blend(int32_t x, int32_t y, uint32_t z, uint32_t vcol, int textured, int32_t tu, int32_t tv, uint32_t *out_px) {
    if (g_stat_cur) g_stat_cur->px++;
    g_px_rgb_only = 0;
    if ((g_test1 >> 14) & 1u) { /* DATE: destination alpha test on the MSB of the stored alpha */
        uint32_t dst = vram_get_px32(g_frame_fbp * 32u, g_frame_fbw ? g_frame_fbw : 10u, x, y);
        uint32_t datm = (uint32_t)((g_test1 >> 15) & 1u);
        if (((dst >> 31) & 1u) != datm) return 0;
    }
    /* Depth test (TEST_1 ZTE bit 16, ZTST bits 17..18) - Z-write happens AFTER alpha test! */
    int zte = (int)((g_test1 >> 16) & 1u);
    int ztst = (int)((g_test1 >> 17) & 3u);
    {   /* Z beyond the Z buffer format's range is clamped (PSMZ24: 24 bits, PSMZ16/16S: 16 bits) */
        uint32_t zmax = (g_zbuf_psm == 0x31u) ? 0xFFFFFFu : (g_zbuf_psm >= 0x32u) ? 0xFFFFu : 0xFFFFFFFFu;
        if (z > zmax) z = zmax;
    }
    if (zte && x >= 0 && x < 640 && y >= 0 && y < 448) {
        uint32_t oldz = g_zbuf[y * 640 + x];
        int pass = 1;
        if (ztst == 0) pass = 0;
        else if (ztst == 2) pass = (z >= oldz);
        else if (ztst == 3) pass = (z > oldz);
        if (!pass) return 0;
    }

    uint32_t sr = vcol & 0xFFu;
    uint32_t sg = (vcol >> 8) & 0xFFu;
    uint32_t sb = (vcol >> 16) & 0xFFu;
    uint32_t sa = (vcol >> 24) & 0xFFu;

    if (textured) {
        uint32_t tc = gs_sample_tex(tu, tv);
        uint32_t tr = tc & 0xFFu;
        uint32_t tg = (tc >> 8) & 0xFFu;
        uint32_t tb = (tc >> 16) & 0xFFu;
        uint32_t ta = g_tex_tcc ? ((tc >> 24) & 0xFFu) : 0x80u;
        if (g_tex_tfx == 1) { /* DECAL */
            sr = tr; sg = tg; sb = tb; sa = ta;
        } else { /* MODULATE */
            sr = (tr * sr) >> 7; if (sr > 255) sr = 255;
            sg = (tg * sg) >> 7; if (sg > 255) sg = 255;
            sb = (tb * sb) >> 7; if (sb > 255) sb = 255;
            sa = g_tex_tcc ? ((ta * sa) >> 7) : sa;
            if (sa > 255) sa = 255;
        }
    }

    /* Alpha test (TEST_1 ATE bit 0, ATST bits 1..3, AREF bits 4..11, AFAIL bits 12..13) */
    int write_fb = 1, write_z = 1;
    if (g_test1 & 1u) {
        uint32_t atst = (uint32_t)((g_test1 >> 1) & 7u);
        uint32_t aref = (uint32_t)((g_test1 >> 4) & 0xFFu);
        int apass = 1;
        switch (atst) {
            case 0: apass = 0; break;
            case 2: apass = (sa < aref); break;
            case 3: apass = (sa <= aref); break;
            case 4: apass = (sa == aref); break;
            case 5: apass = (sa >= aref); break;
            case 6: apass = (sa > aref); break;
            case 7: apass = (sa != aref); break;
            default: break;
        }
        if (!apass) {
            switch ((uint32_t)((g_test1 >> 12) & 3u)) {
                case 0: return 0;                          /* KEEP */
                case 1: write_z = 0; break;                /* FB_ONLY */
                case 2: write_fb = 0; break;               /* ZB_ONLY */
                default: write_z = 0; g_px_rgb_only = 1; break; /* RGB_ONLY */
            }
        }
    }

    if (write_z && zte && !g_zmsk && x >= 0 && x < 640 && y >= 0 && y < 448) {
        g_zbuf[y * 640 + x] = z;
    }
    if (!write_fb) return 0;

    /* Alpha blending (PRIM/PRMODE ABE bit 6); PABE limits it to pixels with As MSB set */
    if ((gs_eff_prim() & (1u << 6)) && !(g_pabe && sa < 0x80u)) {
        uint32_t dst = vram_get_px32(g_frame_fbp * 32u, g_frame_fbw ? g_frame_fbw : 10u, x, y);
        uint32_t dr = dst & 0xFFu, dg = (dst >> 8) & 0xFFu, db = (dst >> 16) & 0xFFu;
        uint32_t a_sel = (uint32_t)(g_alpha1 & 3u);
        uint32_t b_sel = (uint32_t)((g_alpha1 >> 2) & 3u);
        uint32_t c_sel = (uint32_t)((g_alpha1 >> 4) & 3u);
        uint32_t d_sel = (uint32_t)((g_alpha1 >> 6) & 3u);
        uint32_t fix   = (uint32_t)((g_alpha1 >> 32) & 0xFFu);
        uint32_t ar = (a_sel == 0) ? sr : (a_sel == 1) ? dr : 0;
        uint32_t ag = (a_sel == 0) ? sg : (a_sel == 1) ? dg : 0;
        uint32_t ab = (a_sel == 0) ? sb : (a_sel == 1) ? db : 0;
        uint32_t br = (b_sel == 0) ? sr : (b_sel == 1) ? dr : 0;
        uint32_t bg = (b_sel == 0) ? sg : (b_sel == 1) ? dg : 0;
        uint32_t bb = (b_sel == 0) ? sb : (b_sel == 1) ? db : 0;
        uint32_t cf = (c_sel == 0) ? sa : (c_sel == 1) ? ((dst >> 24) & 0xFFu) : fix;
        uint32_t dr2 = (d_sel == 0) ? sr : (d_sel == 1) ? dr : 0;
        uint32_t dg2 = (d_sel == 0) ? sg : (d_sel == 1) ? dg : 0;
        uint32_t db2 = (d_sel == 0) ? sb : (d_sel == 1) ? db : 0;
        int32_t rr = (((int32_t)ar - (int32_t)br) * (int32_t)cf >> 7) + (int32_t)dr2;
        int32_t rg = (((int32_t)ag - (int32_t)bg) * (int32_t)cf >> 7) + (int32_t)dg2;
        int32_t rb = (((int32_t)ab - (int32_t)bb) * (int32_t)cf >> 7) + (int32_t)db2;
        if (g_colclamp) {
            sr = (rr < 0) ? 0u : (rr > 255) ? 255u : (uint32_t)rr;
            sg = (rg < 0) ? 0u : (rg > 255) ? 255u : (uint32_t)rg;
            sb = (rb < 0) ? 0u : (rb > 255) ? 255u : (uint32_t)rb;
        } else {
            sr = (uint32_t)rr & 0xFFu; sg = (uint32_t)rg & 0xFFu; sb = (uint32_t)rb & 0xFFu;
        }
    }

    /* The frame buffer keeps the raw 8-bit GS alpha (0x80 = 1.0); it is not rescaled. */
    *out_px = sr | (sg << 8) | (sb << 16) | ((sa & 0xFFu) << 24);
    return 1;
}

static void gs_draw_sprite(GsVtx v0, GsVtx v1) {
    int32_t x0 = v0.x < v1.x ? v0.x : v1.x;
    int32_t x1 = v0.x > v1.x ? v0.x : v1.x;
    int32_t y0 = v0.y < v1.y ? v0.y : v1.y;
    int32_t y1 = v0.y > v1.y ? v0.y : v1.y;
    if (x1 == x0 || y1 == y0) return;

    int cx0 = x0 < g_sc_x0 ? g_sc_x0 : x0;
    int cx1 = x1 > g_sc_x1 ? g_sc_x1 : x1;
    int cy0 = y0 < g_sc_y0 ? g_sc_y0 : y0;
    int cy1 = y1 > g_sc_y1 ? g_sc_y1 : y1;

    uint32_t ep  = gs_eff_prim();
    int textured = (int)((ep >> 4) & 1u);
    int use_uv   = (int)((ep >> 8) & 1u);
    gs_stat_prim(textured);
    if (textured) p3_draw_used_tex(g_tex_tbp);

    /* Native Hardware GPU Draw-List Emission (1920x1080 wgpu DX12/Vulkan) */
    if (g_gpu_mode) {
        if (g_frame_fbp == 0x8Cu) g_gpu_seen_8c = 1;
        /* Skip EAGL's 20-strip back-buffer clear on fbp=0x8C (0x8C->0x0 blit publishes once per frame cleanly!) */
        if (g_frame_fbp == 0x8Cu && !textured && (v1.rgba & 0x00FFFFFFu) == 0u &&
            (x1 - x0) == 32 && (y1 - y0) >= 440) {
            g_draw_prims++;
            return;
        }
        /* Skip EAGL's 20-strip 640x448 copy blit (tbp=0x1180 = 0x8C*32 -> fbp=0x0) */
        if (g_frame_fbp == 0u && textured && g_tex_tbp == 0x1180u) {
            g_draw_prims++;
            return;
        }
        /* Only emit draws targeting the active main render target (0x8C, or 0x0 during early boot) */
        if ((g_frame_fbp == 0x8Cu || (!g_gpu_seen_8c && g_frame_fbp == 0u)) && g_frame_fbmsk != 0xFFFFFFFFu) {
            float tw = (float)(g_tex_tw ? g_tex_tw : 1u);
            float th = (float)(g_tex_th ? g_tex_th : 1u);
            float u0 = use_uv ? (v0.u / tw) : v0.s;
            float v0t = use_uv ? (v0.v / th) : v0.t;
            float u1 = use_uv ? (v1.u / tw) : v1.s;
            float v1t = use_uv ? (v1.v / th) : v1.t;
            float zf = (float)(v1.z & 0xFFFFFFu) / 16777215.0f;
            float fx0 = (float)v0.x, fy0 = (float)v0.y;
            float fx1 = (float)v1.x, fy1 = (float)v1.y;
            GsGpuVertex qv[6] = {
                { fx0, fy0, zf, u0, v0t, v1.rgba },
                { fx1, fy0, zf, u1, v0t, v1.rgba },
                { fx1, fy1, zf, u1, v1t, v1.rgba },
                { fx0, fy0, zf, u0, v0t, v1.rgba },
                { fx1, fy1, zf, u1, v1t, v1.rgba },
                { fx0, fy1, zf, u0, v1t, v1.rgba },
            };
            gs_gpu_push_verts(qv, 6, ep, 0);
        }
        g_draw_prims++;
        return;
    }

    float inv_dx = 1.0f / (float)(v1.x - v0.x);
    float inv_dy = 1.0f / (float)(v1.y - v0.y);

    for (int32_t y = cy0; y < cy1; y++) {
        float ty = (float)(y - v0.y) * inv_dy;
        for (int32_t x = cx0; x < cx1; x++) {
            int32_t tu = 0, tv = 0;
            if (textured) {
                float tx = (float)(x - v0.x) * inv_dx;
                if (use_uv) {
                    tu = (int32_t)(v0.u + (v1.u - v0.u) * tx);
                    tv = (int32_t)(v0.v + (v1.v - v0.v) * ty);
                } else {
                    float s = v0.s + (v1.s - v0.s) * tx;
                    float t = v0.t + (v1.t - v0.t) * ty;
                    tu = (int32_t)(s * (float)g_tex_tw);
                    tv = (int32_t)(t * (float)g_tex_th);
                }
            }
            uint32_t px = 0;
            if (gs_shade_and_blend(x, y, v1.z, v1.rgba, textured, tu, tv, &px)) {
                vram_put_px32(g_frame_fbp, g_frame_fbw, x, y, px);
            }
        }
    }
    g_draw_prims++;
}

static inline int32_t edge_fn(int32_t ax, int32_t ay, int32_t bx, int32_t by, int32_t px, int32_t py) {
    return (px - ax) * (by - ay) - (py - ay) * (bx - ax);
}

static void gs_draw_tri(GsVtx v0, GsVtx v1, GsVtx v2) {
    int32_t area = edge_fn(v0.x, v0.y, v1.x, v1.y, v2.x, v2.y);
    if (area == 0) return;
    if (area < 0) { GsVtx tmp = v1; v1 = v2; v2 = tmp; area = -area; }

    int32_t minx = v0.x < v1.x ? (v0.x < v2.x ? v0.x : v2.x) : (v1.x < v2.x ? v1.x : v2.x);
    int32_t maxx = v0.x > v1.x ? (v0.x > v2.x ? v0.x : v2.x) : (v1.x > v2.x ? v1.x : v2.x);
    int32_t miny = v0.y < v1.y ? (v0.y < v2.y ? v0.y : v2.y) : (v1.y < v2.y ? v1.y : v2.y);
    int32_t maxy = v0.y > v1.y ? (v0.y > v2.y ? v0.y : v2.y) : (v1.y > v2.y ? v1.y : v2.y);
    if (minx < g_sc_x0) minx = g_sc_x0;
    if (maxx > g_sc_x1) maxx = g_sc_x1;
    if (miny < g_sc_y0) miny = g_sc_y0;
    if (maxy > g_sc_y1) maxy = g_sc_y1;

    uint32_t ep  = gs_eff_prim();
    int textured = (int)((ep >> 4) & 1u);
    int use_uv   = (int)((ep >> 8) & 1u);
    int gouraud  = (int)((ep >> 3) & 1u);
    gs_stat_prim(textured);
    if (textured) p3_draw_used_tex(g_tex_tbp);

    if (g_gpu_mode) {
        if (g_frame_fbp == 0x8Cu) g_gpu_seen_8c = 1;
        if ((g_frame_fbp == 0x8Cu || (!g_gpu_seen_8c && g_frame_fbp == 0u)) && g_frame_fbmsk != 0xFFFFFFFFu) {
            float tw = (float)(g_tex_tw ? g_tex_tw : 1u);
            float th = (float)(g_tex_th ? g_tex_th : 1u);
            GsVtx vs[3] = { v0, v1, v2 };
            GsGpuVertex tv[3];
            for (int k = 0; k < 3; k++) {
                float u, v;
                if (use_uv) {
                    u = vs[k].u / tw;
                    v = vs[k].v / th;
                } else {
                    float inv_q = (vs[k].q != 0.0f) ? (1.0f / vs[k].q) : 1.0f;
                    u = vs[k].s * inv_q;
                    v = vs[k].t * inv_q;
                }
                tv[k].x = (float)vs[k].x;
                tv[k].y = (float)vs[k].y;
                tv[k].z = (float)(vs[k].z & 0xFFFFFFu) / 16777215.0f;
                tv[k].u = u;
                tv[k].v = v;
                tv[k].rgba = gouraud ? vs[k].rgba : v2.rgba;
            }
            gs_gpu_push_verts(tv, 3, ep, 1);
        }
        g_draw_prims++;
        return;
    }

    float inv_area = 1.0f / (float)area;

    /* Each edge function is linear in x: w = A*x + C(y). Solve w >= 0 per row for the covered
     * span instead of testing every pixel of the (often full-screen) bounding box. */
    const int32_t ex[3][4] = {
        { v1.x, v1.y, v2.x, v2.y }, { v2.x, v2.y, v0.x, v0.y }, { v0.x, v0.y, v1.x, v1.y }
    };
    for (int32_t y = miny; y <= maxy; y++) {
        int64_t xl = minx, xr = maxx;
        for (int e = 0; e < 3 && xl <= xr; e++) {
            int64_t ax = ex[e][0], ay = ex[e][1], bx = ex[e][2], by = ex[e][3];
            int64_t A = by - ay;
            int64_t C = -ax * A - ((int64_t)y - ay) * (bx - ax);
            if (A > 0) {        /* x >= -C/A */
                int64_t n = -C, b;
                b = (n >= 0) ? (n + A - 1) / A : -((-n) / A);
                if (b > xl) xl = b;
            } else if (A < 0) { /* x <= C/(-A) */
                int64_t n = C, d = -A, b;
                b = (n >= 0) ? n / d : -((-n + d - 1) / d);
                if (b < xr) xr = b;
            } else if (C < 0) {
                xr = xl - 1;
            }
        }
        for (int32_t x = (int32_t)xl; x <= (int32_t)xr; x++) {
            int32_t w0 = edge_fn(v1.x, v1.y, v2.x, v2.y, x, y);
            int32_t w1 = edge_fn(v2.x, v2.y, v0.x, v0.y, x, y);
            int32_t w2 = edge_fn(v0.x, v0.y, v1.x, v1.y, x, y);
            if (w0 < 0 || w1 < 0 || w2 < 0) continue;

            float b0 = (float)w0 * inv_area;
            float b1 = (float)w1 * inv_area;
            float b2 = (float)w2 * inv_area;
            uint32_t z = (uint32_t)(b0 * (float)v0.z + b1 * (float)v1.z + b2 * (float)v2.z);

            uint32_t col = v2.rgba;
            if (gouraud) {
                uint32_t r = (uint32_t)(b0*(v0.rgba&0xFFu) + b1*(v1.rgba&0xFFu) + b2*(v2.rgba&0xFFu));
                uint32_t g = (uint32_t)(b0*((v0.rgba>>8)&0xFFu) + b1*((v1.rgba>>8)&0xFFu) + b2*((v2.rgba>>8)&0xFFu));
                uint32_t b = (uint32_t)(b0*((v0.rgba>>16)&0xFFu) + b1*((v1.rgba>>16)&0xFFu) + b2*((v2.rgba>>16)&0xFFu));
                uint32_t a = (uint32_t)(b0*((v0.rgba>>24)&0xFFu) + b1*((v1.rgba>>24)&0xFFu) + b2*((v2.rgba>>24)&0xFFu));
                col = (r & 0xFFu) | ((g & 0xFFu) << 8) | ((b & 0xFFu) << 16) | ((a & 0xFFu) << 24);
            }

            int32_t tu = 0, tv = 0;
            if (textured) {
                if (use_uv) {
                    tu = (int32_t)(b0 * v0.u + b1 * v1.u + b2 * v2.u);
                    tv = (int32_t)(b0 * v0.v + b1 * v1.v + b2 * v2.v);
                } else {
                    float q = b0 * v0.q + b1 * v1.q + b2 * v2.q;
                    float inv_q = (q != 0.0f) ? (1.0f / q) : 1.0f;
                    float s = (b0 * v0.s + b1 * v1.s + b2 * v2.s) * inv_q;
                    float t = (b0 * v0.t + b1 * v1.t + b2 * v2.t) * inv_q;
                    tu = (int32_t)(s * (float)g_tex_tw);
                    tv = (int32_t)(t * (float)g_tex_th);
                }
            }
            uint32_t px = 0;
            if (gs_shade_and_blend(x, y, z, col, textured, tu, tv, &px)) {
                vram_put_px32(g_frame_fbp, g_frame_fbw, x, y, px);
            }
        }
    }
    g_draw_prims++;
}

static void gs_kick_vertex(int32_t x16, int32_t y16, uint32_t z, int draw) {
    GsVtx v;
    v.x = (x16 - g_xyoff_x) >> 4;
    v.y = (y16 - g_xyoff_y) >> 4;
    v.z = z;
    v.rgba = g_rgba;
    v.u = g_uv_u; v.v = g_uv_v;
    v.s = g_st_s; v.t = g_st_t; v.q = g_st_q;

    uint32_t ptype = g_prim & 7u;
    if (g_vq_len < 3) g_vq[g_vq_len++] = v;
    else { g_vq[0] = g_vq[1]; g_vq[1] = g_vq[2]; g_vq[2] = v; }

    if (ptype == 6 && g_vq_len >= 2) { /* SPRITE */
        if (draw) gs_draw_sprite(g_vq[0], g_vq[1]);
        g_vq_len = 0;
    } else if (ptype == 3 && g_vq_len >= 3) { /* TRI */
        if (draw) gs_draw_tri(g_vq[0], g_vq[1], g_vq[2]);
        g_vq_len = 0;
    } else if (ptype == 4 && g_vq_len >= 3) { /* TRISTRIP */
        if (draw) gs_draw_tri(g_vq[0], g_vq[1], g_vq[2]);
        g_vq[0] = g_vq[1]; g_vq[1] = g_vq[2]; g_vq_len = 2;
    } else if (ptype == 5 && g_vq_len >= 3) { /* TRIFAN */
        if (draw) gs_draw_tri(g_vq[0], g_vq[1], g_vq[2]);
        g_vq[1] = g_vq[2]; g_vq_len = 2;
    }
}

static void gs_write_reg(uint8_t reg, uint64_t val) {
    switch (reg) {
        case 0x00: /* PRIM */
            g_prim = (uint32_t)(val & 0x7FFu);
            g_vq_len = 0;
            break;
        case 0x01: { /* RGBAQ */
            g_rgba = (uint32_t)(val & 0xFFFFFFFFu);
            uint32_t qu = (uint32_t)(val >> 32);
            if (qu != 0) memcpy(&g_st_q, &qu, 4);
            break;
        }
        case 0x02: { /* ST */
            uint32_t su = (uint32_t)(val & 0xFFFFFFFFu);
            uint32_t tu = (uint32_t)(val >> 32);
            memcpy(&g_st_s, &su, 4);
            memcpy(&g_st_t, &tu, 4);
            break;
        }
        case 0x03: /* UV (10.4 fixed-point) */
            g_uv_u = (float)(val & 0x3FFFu) * (1.0f / 16.0f);
            g_uv_v = (float)((val >> 16) & 0x3FFFu) * (1.0f / 16.0f);
            break;
        case 0x04: /* XYZF2 */
            gs_kick_vertex((int32_t)(val & 0xFFFFu), (int32_t)((val >> 16) & 0xFFFFu), (uint32_t)((val >> 32) & 0xFFFFFFu), 1);
            break;
        case 0x05: /* XYZ2 */
            gs_kick_vertex((int32_t)(val & 0xFFFFu), (int32_t)((val >> 16) & 0xFFFFu), (uint32_t)(val >> 32), 1);
            break;
        case 0x06: /* TEX0_1 */
            g_tex_tbp  = (uint32_t)(val & 0x3FFFu);
            g_tex_tbw  = (uint32_t)((val >> 14) & 0x3Fu);
            g_tex_psm  = (uint32_t)((val >> 20) & 0x3Fu);
            g_tex_tw   = 1u << ((val >> 26) & 0xFu);
            g_tex_th   = 1u << ((val >> 30) & 0xFu);
            g_tex_tcc  = (uint32_t)((val >> 34) & 1u);
            g_tex_tfx  = (uint32_t)((val >> 35) & 3u);
            g_tex_cbp  = (uint32_t)((val >> 37) & 0x3FFFu);
            g_tex_cpsm = (uint32_t)((val >> 51) & 0xFu);
            g_tex_csm  = (uint32_t)((val >> 55) & 1u);
            g_tex_csa  = (uint32_t)((val >> 56) & 0x1Fu);
            if ((g_tex_psm == 0x13u || g_tex_psm == 0x14u) && (g_tex_cpsm != 0 || g_tex_csa != 0 || g_tex_csm != 0)) {
                static int s_clut_log = 0;
                if (s_clut_log++ < 25) {
                    printf("[GS-CLUT] TEX0_1: psm=0x%X tbp=0x%X cbp=0x%X cpsm=0x%X csm=%u csa=%u (%ux%u)\n",
                           g_tex_psm, g_tex_tbp, g_tex_cbp, g_tex_cpsm, g_tex_csm, g_tex_csa, g_tex_tw, g_tex_th);
                }
            }
            break;
        case 0x07: /* TEX0_2 (Context 2 - keep separate from Context 1) */
            break;
        case 0x0C: /* XYZF3 (no kick) */
            gs_kick_vertex((int32_t)(val & 0xFFFFu), (int32_t)((val >> 16) & 0xFFFFu), (uint32_t)((val >> 32) & 0xFFFFFFu), 0);
            break;
        case 0x0D: /* XYZ3 (no kick) */
            gs_kick_vertex((int32_t)(val & 0xFFFFu), (int32_t)((val >> 16) & 0xFFFFu), (uint32_t)(val >> 32), 0);
            break;
        case 0x1A: /* PRMODECONT */
            g_prmodecont = (uint32_t)(val & 1u);
            break;
        case 0x1B: /* PRMODE */
            g_prmode = (uint32_t)(val & 0x7FFu);
            break;
        case 0x18: /* XYOFFSET_1 */
            g_xyoff_x = (int32_t)(val & 0xFFFFu);
            g_xyoff_y = (int32_t)((val >> 32) & 0xFFFFu);
            break;
        case 0x19: /* XYOFFSET_2 */
            break;
        case 0x40: /* SCISSOR_1 */
            g_sc_x0 = (int32_t)(val & 0x7FFu);
            g_sc_x1 = (int32_t)((val >> 16) & 0x7FFu);
            g_sc_y0 = (int32_t)((val >> 32) & 0x7FFu);
            g_sc_y1 = (int32_t)((val >> 48) & 0x7FFu);
            break;
        case 0x41: /* SCISSOR_2 */
            break;
        case 0x42: /* ALPHA_1 */
            g_alpha1 = val;
            break;
        case 0x43: /* ALPHA_2 */
            break;
        case 0x47: /* TEST_1 */
            g_test1 = val;
            break;
        case 0x46: /* COLCLAMP */
            g_colclamp = (uint32_t)(val & 1u);
            break;
        case 0x49: /* PABE */
            g_pabe = (uint32_t)(val & 1u);
            break;
        case 0x4A: /* FBA_1 */
            g_fba = (uint32_t)(val & 1u);
            break;
        case 0x48: /* TEST_2 */
            break;
        case 0x4C: /* FRAME_1 */
            g_frame_fbp   = (uint32_t)(val & 0x1FFu);
            g_frame_fbw   = (uint32_t)((val >> 16) & 0x3Fu);
            g_frame_psm   = (uint32_t)((val >> 24) & 0x3Fu);
            g_frame_fbmsk = (uint32_t)(val >> 32);
            break;
        case 0x4D: /* FRAME_2 */
            break;
        case 0x4E: /* ZBUF_1 */
            g_zmsk = (uint32_t)((val >> 32) & 1u);
            g_zbuf_zbp = (uint32_t)(val & 0x1FFu);
            g_zbuf_psm = (uint32_t)((val >> 24) & 0xFu) | 0x30u;
            break;
        case 0x4F: /* ZBUF_2 */
            break;
        case 0x50: /* BITBLTBUF */
            g_dbp  = (uint32_t)((val >> 32) & 0x3FFFu);
            g_dbw  = (uint32_t)((val >> 48) & 0x3Fu);
            g_dpsm = (uint32_t)((val >> 56) & 0x3Fu);
            break;
        case 0x51: /* TRXPOS */
            g_dsax = (uint32_t)((val >> 32) & 0x7FFu);
            g_dsay = (uint32_t)((val >> 48) & 0x7FFu);
            break;
        case 0x52: /* TRXREG */
            g_rrw = (uint32_t)(val & 0xFFFu);
            g_rrh = (uint32_t)((val >> 32) & 0xFFFu);
            break;
        case 0x53: /* TRXDIR */
            if ((val & 3u) == 0) {
                g_trx_x = 0; g_trx_y = 0;
                g_trx24_len = 0;
                g_trx_active = 1;
                g_vram_gen++;
            } else {
                g_trx_active = 0;
            }
            break;
        case 0x54: /* HWREG */
            gs_hwreg_write64(val);
            break;
        default:
            break;
    }
}

static uint32_t gs_gif_feed_inner(const uint8_t *data, uint32_t qwc, int stop_at_eop);
static void p3_pump(void);
static uint32_t gs_gif_feed_timed_raw(const uint8_t *data, uint32_t qwc, int stop_at_eop) {
    if (g_stats_on > 0) {
        LARGE_INTEGER a, b;
        QueryPerformanceCounter(&a);
        uint32_t n = gs_gif_feed_inner(data, qwc, stop_at_eop);
        QueryPerformanceCounter(&b);
        g_stat_raster_ticks += (uint64_t)(b.QuadPart - a.QuadPart);
        return n;
    }
    return gs_gif_feed_inner(data, qwc, stop_at_eop);
}

static uint32_t gs_gif_feed_timed(const uint8_t *data, uint32_t qwc, int stop_at_eop) {
    uint32_t n = gs_gif_feed_timed_raw(data, qwc, stop_at_eop);
    if (g_p3_pump_req) p3_pump();   /* a draw used a texture PATH3 is waiting to overwrite */
    return n;
}

/* PATH2/PATH3 stream: may hold several packets back to back. */
void gs_gif_feed(const uint8_t *data, uint32_t qwc) { gs_gif_feed_timed(data, qwc, 0); }

/* PATH1 (VU1 XGKICK): exactly one packet, ending at the first tag with EOP=1. Whatever follows
 * in VU memory is unrelated data and must not be parsed. Returns qwords consumed. */
uint32_t gs_gif_feed_packet(const uint8_t *data, uint32_t max_qwc) { return gs_gif_feed_timed(data, max_qwc, 1); }

static uint32_t gs_gif_feed_inner(const uint8_t *data, uint32_t qwc, int stop_at_eop) {
    uint32_t pos = 0;
    while (pos < qwc) {
        uint64_t lo, hi;
        memcpy(&lo, data + pos * 16u, 8);
        memcpy(&hi, data + pos * 16u + 8, 8);
        pos++;

        uint32_t nloop = (uint32_t)(lo & 0x7FFFu);
        int      eop   = (int)((lo >> 15) & 1u);
        int      pre   = (int)((lo >> 46) & 1u);
        uint32_t prim  = (uint32_t)((lo >> 47) & 0x7FFu);
        uint32_t flg   = (uint32_t)((lo >> 58) & 3u);
        uint32_t nreg  = (uint32_t)((lo >> 60) & 0xFu);
        if (nreg == 0) nreg = 16;

        if (pre) {
            g_prim = prim;
            g_vq_len = 0;
        }
        if (nloop == 0) {
            if (eop && stop_at_eop) break;
            continue;
        }

        if (flg == 0) { /* PACKED */
            for (uint32_t l = 0; l < nloop && pos < qwc; l++) {
                for (uint32_t r = 0; r < nreg && pos < qwc; r++) {
                    uint8_t reg = (uint8_t)((hi >> (r * 4)) & 0xFu);
                    uint64_t qlo, qhi;
                    memcpy(&qlo, data + pos * 16u, 8);
                    memcpy(&qhi, data + pos * 16u + 8, 8);
                    pos++;
                    if (reg == 0x0E) { /* A+D */
                        gs_write_reg((uint8_t)(qhi & 0xFFu), qlo);
                    } else if (reg == 0x00) { /* PRIM packed */
                        g_prim = (uint32_t)(qlo & 0x7FFu);
                        g_vq_len = 0;
                    } else if (reg == 0x01) { /* RGBAQ packed */
                        uint32_t c = (uint32_t)((qlo & 0xFFu) | (((qlo >> 32) & 0xFFu) << 8) |
                                                ((qhi & 0xFFu) << 16) | (((qhi >> 32) & 0xFFu) << 24));
                        g_rgba = c;
                    } else if (reg == 0x02) { /* ST packed (S, T, Q) */
                        uint32_t su = (uint32_t)(qlo & 0xFFFFFFFFu);
                        uint32_t tu = (uint32_t)(qlo >> 32);
                        uint32_t qu = (uint32_t)(qhi & 0xFFFFFFFFu);
                        memcpy(&g_st_s, &su, 4);
                        memcpy(&g_st_t, &tu, 4);
                        memcpy(&g_st_q, &qu, 4);
                    } else if (reg == 0x03) { /* UV packed */
                        g_uv_u = (float)(qlo & 0x3FFFu) * (1.0f / 16.0f);
                        g_uv_v = (float)((qlo >> 32) & 0x3FFFu) * (1.0f / 16.0f);
                    } else if (reg == 0x04) { /* XYZF2 packed */
                        int32_t x = (int32_t)(qlo & 0xFFFFu);
                        int32_t y = (int32_t)((qlo >> 32) & 0xFFFFu);
                        uint32_t z = (uint32_t)((qhi >> 4) & 0xFFFFFFu);
                        int adc = (int)((qhi >> 47) & 1u);
                        gs_kick_vertex(x, y, z, !adc);
                    } else if (reg == 0x05) { /* XYZ2 packed: Z is bits 64..95 */
                        int32_t x = (int32_t)(qlo & 0xFFFFu);
                        int32_t y = (int32_t)((qlo >> 32) & 0xFFFFu);
                        uint32_t z = (uint32_t)(qhi & 0xFFFFFFFFu);
                        int adc = (int)((qhi >> 47) & 1u);
                        gs_kick_vertex(x, y, z, !adc);
                    } else if (reg == 0x0C) { /* XYZF3 packed (no kick) */
                        int32_t x = (int32_t)(qlo & 0xFFFFu);
                        int32_t y = (int32_t)((qlo >> 32) & 0xFFFFu);
                        uint32_t z = (uint32_t)((qhi >> 4) & 0xFFFFFFu);
                        gs_kick_vertex(x, y, z, 0);
                    } else if (reg == 0x0D) { /* XYZ3 packed (no kick): Z is bits 64..95 */
                        int32_t x = (int32_t)(qlo & 0xFFFFu);
                        int32_t y = (int32_t)((qlo >> 32) & 0xFFFFu);
                        uint32_t z = (uint32_t)(qhi & 0xFFFFFFFFu);
                        gs_kick_vertex(x, y, z, 0);
                    } else if (reg == 0x0A) { /* FOG packed: bits 100..107 */
                        /* fog not rendered */
                    } else if (reg != 0x0F) { /* TEX0/CLAMP/TEX1/... packed: low 64 bits are the register */
                        gs_write_reg(reg, qlo);
                    }
                }
            }
        } else if (flg == 1) { /* REGLIST */
            uint32_t total_regs = nloop * nreg;
            uint32_t q_needed = (total_regs + 1u) / 2u;
            for (uint32_t i = 0; i < total_regs && (pos + i / 2u) < qwc; i++) {
                uint8_t reg = (uint8_t)((hi >> ((i % nreg) * 4)) & 0xFu);
                uint64_t val;
                memcpy(&val, data + (pos + i / 2u) * 16u + (i & 1u) * 8u, 8);
                gs_write_reg(reg, val);
            }
            pos += q_needed;
        } else { /* IMAGE (flg == 2 or 3) */
            for (uint32_t l = 0; l < nloop && pos < qwc; l++) {
                uint64_t qlo, qhi;
                memcpy(&qlo, data + pos * 16u, 8);
                memcpy(&qhi, data + pos * 16u + 8, 8);
                pos++;
                gs_hwreg_write64(qlo);
                gs_hwreg_write64(qhi);
            }
        }
        if (eop && (stop_at_eop || pos >= qwc)) break;
    }
    return pos;
}

static uint8_t *g_gif_stream = NULL;
static uint32_t g_gif_stream_cap = 0;

static void gif_stream_push(uint32_t *qwc_io, const void *src, uint32_t qwc) {
    if (!src || qwc == 0) return;
    uint32_t need = *qwc_io + qwc;
    if (need > g_gif_stream_cap) {
        uint32_t ncap = g_gif_stream_cap ? g_gif_stream_cap * 2u : 16384u;
        while (ncap < need) ncap *= 2u;
        uint8_t *nb = (uint8_t *)realloc(g_gif_stream, (size_t)ncap * 16u);
        if (!nb) return;
        g_gif_stream = nb;
        g_gif_stream_cap = ncap;
    }
    memcpy(g_gif_stream + (*qwc_io) * 16u, src, (size_t)qwc * 16u);
    *qwc_io = need;
}

/* ---- PATH3 pacing during movies ----
 * The movie player (hle/ipu.c) uploads the 40 16x448 columns of a frame through PATH3 into 5
 * texture slots in turn, and draws the columns through PATH1 (one VU1 XGKICK per column). On the
 * PS2, GIF arbitration interleaves the two paths, so each column is drawn before its slot is
 * reused. Here a GIF DMA runs to completion when kicked, which leaves the last 5 columns in the
 * slots. While a movie plays, the PATH3 stream is queued instead and fed one upload at a time; an
 * upload stops while its destination still holds an earlier upload of the same kick that no draw
 * has used yet. Each textured draw releases its texture and the queue resumes after that packet.
 * The rest is fed at the next GIF kick or frame flip. */
#include "ipu.h"   /* ipu_movie_active() */
static uint8_t *g_p3q = NULL;
static uint32_t g_p3q_cap = 0, g_p3q_qwc = 0, g_p3q_pos = 0;
static uint32_t g_p3_held[16];
static int g_p3_nheld = 0, g_p3_feeding = 0;

/* Length of the next PATH3 segment (GIF tags up to an IMAGE tag's data or an EOP), and the BITBLTBUF
 * destination it sets (-1 if none). */
static uint32_t p3_segment(const uint8_t *d, uint32_t avail, int32_t *dbp) {
    uint32_t pos = 0;
    *dbp = -1;
    while (pos < avail) {
        uint64_t lo, hi;
        memcpy(&lo, d + pos * 16u, 8);
        memcpy(&hi, d + pos * 16u + 8, 8);
        pos++;
        uint32_t nloop = (uint32_t)(lo & 0x7FFFu), flg = (uint32_t)((lo >> 58) & 3u);
        uint32_t nreg = (uint32_t)((lo >> 60) & 0xFu);
        int eop = (int)((lo >> 15) & 1u);
        if (nreg == 0) nreg = 16;
        if (flg == 0) {
            for (uint32_t k = 0; k < nloop * nreg && pos < avail; k++, pos++) {
                if (((hi >> ((k % nreg) * 4)) & 0xFu) == 0x0Eu) {
                    uint64_t qlo, qhi;
                    memcpy(&qlo, d + pos * 16u, 8);
                    memcpy(&qhi, d + pos * 16u + 8, 8);
                    if ((qhi & 0xFFu) == 0x50u) *dbp = (int32_t)((qlo >> 32) & 0x3FFFu);
                }
            }
        } else if (flg == 1) {
            pos += (nloop * nreg + 1u) / 2u;
        } else {
            pos += nloop;
            if (pos > avail) pos = avail;
            return pos;
        }
        if (pos > avail) pos = avail;
        if (eop) return pos;
    }
    return pos;
}

static void p3_feed(const uint8_t *d, uint32_t qwc) {
    g_p3_feeding = 1;
    gs_gif_feed_timed_raw(d, qwc, 0);
    g_p3_feeding = 0;
}

static void p3_pump(void) {
    g_p3_pump_req = 0;
    if (g_p3_feeding) return;
    while (g_p3q_pos < g_p3q_qwc) {
        int32_t dbp;
        uint32_t n = p3_segment(g_p3q + g_p3q_pos * 16u, g_p3q_qwc - g_p3q_pos, &dbp);
        if (n == 0) { g_p3q_pos = g_p3q_qwc; break; }
        if (dbp >= 0) {
            int held = 0;
            for (int k = 0; k < g_p3_nheld; k++) if (g_p3_held[k] == (uint32_t)dbp) held = 1;
            if (held) return;                         /* wait for a draw to use that slot */
            if (g_p3_nheld < 16) g_p3_held[g_p3_nheld++] = (uint32_t)dbp;
        }
        p3_feed(g_p3q + g_p3q_pos * 16u, n);
        g_p3q_pos += n;
    }
    g_p3q_pos = g_p3q_qwc = 0;
    g_p3_nheld = 0;
}

static void p3_draw_used_tex(uint32_t tbp) {
    if (g_p3q_pos >= g_p3q_qwc) return;
    for (int k = 0; k < g_p3_nheld; k++) {
        if (g_p3_held[k] == tbp) {
            g_p3_held[k] = g_p3_held[--g_p3_nheld];
            g_p3_pump_req = 1;
            return;
        }
    }
}

static void p3_flush_all(void) {
    if (g_p3q_pos < g_p3q_qwc && !g_p3_feeding) p3_feed(g_p3q + g_p3q_pos * 16u, g_p3q_qwc - g_p3q_pos);
    g_p3q_pos = g_p3q_qwc = 0;
    g_p3_nheld = 0;
    g_p3_pump_req = 0;
}

static int p3_queue(const uint8_t *d, uint32_t qwc) {
    if (!ipu_movie_active()) return 0;
    if (qwc > g_p3q_cap) {
        uint8_t *nb = (uint8_t *)realloc(g_p3q, (size_t)qwc * 16u);
        if (!nb) return 0;
        g_p3q = nb;
        g_p3q_cap = qwc;
    }
    memcpy(g_p3q, d, (size_t)qwc * 16u);
    g_p3q_qwc = qwc;
    g_p3q_pos = 0;
    g_p3_nheld = 0;
    p3_pump();
    return 1;
}

void gs_gif_dma_kick(EEContext *ctx, uint32_t chcr, uint32_t madr, uint32_t qwc, uint32_t tadr) {
    g_gif_kicks++;
    uint32_t mode = (chcr >> 2) & 3u;
    p3_flush_all();
    if (mode == 0) { /* Normal mode */
        uint8_t *p = ee_ptr(ctx, madr);
        if (p && qwc > 0 && !p3_queue(p, qwc)) gs_gif_feed(p, qwc);
        return;
    }
    /* Chain mode: flatten CNT/REF/NEXT/REFE/END into one contiguous GIF stream */
    uint32_t total_qwc = 0;
    uint32_t cur_tadr = tadr;
    int guard = 0;
    while (guard++ < 4096) {
        uint8_t *tp = ee_ptr(ctx, cur_tadr);
        if (!tp) break;
        uint64_t tag;
        memcpy(&tag, tp, 8);
        uint32_t t_qwc  = (uint32_t)(tag & 0xFFFFu);
        uint32_t t_id   = (uint32_t)((tag >> 28) & 7u);
        uint32_t t_addr = (uint32_t)((tag >> 32) & 0x7FFFFFF0u);

        if (t_id == 0) { /* REFE */
            uint8_t *dp = ee_ptr(ctx, t_addr);
            if (dp && t_qwc) gif_stream_push(&total_qwc, dp, t_qwc);
            break;
        } else if (t_id == 1) { /* CNT */
            if (t_qwc) gif_stream_push(&total_qwc, tp + 16, t_qwc);
            cur_tadr += 16u + t_qwc * 16u;
        } else if (t_id == 2) { /* NEXT */
            if (t_qwc) gif_stream_push(&total_qwc, tp + 16, t_qwc);
            cur_tadr = t_addr;
        } else if (t_id == 3 || t_id == 4) { /* REF / REFS */
            uint8_t *dp = ee_ptr(ctx, t_addr);
            if (dp && t_qwc) gif_stream_push(&total_qwc, dp, t_qwc);
            cur_tadr += 16u;
        } else if (t_id == 7) { /* END */
            if (t_qwc) gif_stream_push(&total_qwc, tp + 16, t_qwc);
            break;
        } else {
            break;
        }
    }
    if (total_qwc > 0 && !p3_queue(g_gif_stream, total_qwc)) {
        gs_gif_feed(g_gif_stream, total_qwc);
    }
}

void gs_get_framebuffer(uint32_t *out_rgba, int *out_w, int *out_h) {
    int w = 640, h = 448;
    if (out_w) *out_w = w;
    if (out_h) *out_h = h;
    if (!out_rgba) return;

    if (g_present_valid) {
        memcpy(out_rgba, g_present_fb, (size_t)w * (size_t)h * 4u);
        return;
    }
    uint32_t fbp = g_dispfb2 ? (uint32_t)(g_dispfb2 & 0x1FFu) : g_frame_fbp;
    uint32_t fbw = g_dispfb2 ? (uint32_t)((g_dispfb2 >> 9) & 0x3Fu) : g_frame_fbw;
    if (fbw == 0) fbw = 10;
    for (int y = 0; y < h; y++) {
        for (int x = 0; x < w; x++) {
            out_rgba[y * w + x] = vram_get_px32(fbp * 32u, fbw, x, y);
        }
    }
}

uint64_t gs_get_kick_count(void) { return g_gif_kicks; }
uint64_t gs_get_draw_count(void) { return g_draw_prims; }

int gs_dump_fbp_ppm(const char *path, uint32_t fbp, uint32_t fbw) {
    FILE *f = fopen(path, "wb");
    if (!f) return -1;
    fprintf(f, "P6\n640 448\n255\n");
    for (int y = 0; y < 448; y++) {
        for (int x = 0; x < 640; x++) {
            uint32_t c = vram_get_px32(fbp * 32u, fbw, x, y);
            uint8_t rgb[3] = { (uint8_t)(c & 0xFFu), (uint8_t)((c >> 8) & 0xFFu), (uint8_t)((c >> 16) & 0xFFu) };
            fwrite(rgb, 1, 3, f);
        }
    }
    fclose(f);
    return 0;
}

int gs_dump_ppm(const char *path) {
    int w = 640, h = 448;
    uint32_t *fb = (uint32_t *)malloc((size_t)w * (size_t)h * 4u);
    if (!fb) return -1;
    gs_get_framebuffer(fb, &w, &h);
    FILE *f = fopen(path, "wb");
    if (!f) { free(fb); return -1; }
    fprintf(f, "P6\n%d %d\n255\n", w, h);
    for (int i = 0; i < w * h; i++) {
        uint32_t c = fb[i];
        uint8_t rgb[3] = { (uint8_t)(c & 0xFFu), (uint8_t)((c >> 8) & 0xFFu), (uint8_t)((c >> 16) & 0xFFu) };
        fwrite(rgb, 1, 3, f);
    }
    fclose(f);
    free(fb);
    return 0;
}
