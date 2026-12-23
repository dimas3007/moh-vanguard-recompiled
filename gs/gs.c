#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include "gs.h"
#include "ee_mem.h"

/* PS2 Graphics Synthesizer (GS) HLE:
 * - 4 MB VRAM; colour and Z buffers both live in VRAM (FRAME/ZBUF PSM + swizzle)
 * - GIF DMA Normal & Chain + PACKED / REGLIST / IMAGE parser
 * - Two drawing contexts (PRIM.CTXT): FRAME, ZBUF, TEST, ALPHA, TEX0/1, CLAMP, XYOFFSET, SCISSOR, FBA
 * - Textures: PSMCT32/24/16/16S, PSMT8/4/8H/4HL/4HH (CLUT buffer with CLD/CSM/CSA), PSMZ*; TEXA
 * - Rasterizer: POINT, LINE, LINESTRIP, TRI, TRISTRIP, TRIFAN, SPRITE; fog, alpha/depth/dest-alpha test
 * Feeds the native Rust wgpu (DX12 / Vulkan) GPU presenter.
 */
static uint8_t  g_vram[GS_VRAM_SIZE];
static uint32_t g_present_fb[640 * 448];
static int      g_present_valid = 0;
static uint64_t g_gif_kicks = 0;
static uint64_t g_draw_prims = 0;
static uint64_t g_hwreg_bytes = 0;

/* Privileged registers */
static uint64_t g_dispfb1 = 0, g_dispfb2 = 0;
static uint64_t g_display1 = 0, g_display2 = 0;
static uint64_t g_pmode = 0;

/* Per-context drawing registers (index = PRIM.CTXT) */
typedef struct {
    /* FRAME_n */
    uint32_t fbp;      /* base pointer in 2048-word (8KB) pages */
    uint32_t fbw;      /* width in 64-pixel units */
    uint32_t fpsm;     /* 0=CT32 1=CT24 2=CT16 0xA=CT16S 0x30..=Z formats */
    uint32_t fbmsk;    /* 32-bit write mask: 1 = protect bit */
    /* ZBUF_n */
    uint32_t zbp, zpsm, zmsk;
    /* XYOFFSET_n (12.4 fixed point) */
    int32_t  xyoff_x, xyoff_y;
    /* SCISSOR_n */
    int32_t  sc_x0, sc_x1, sc_y0, sc_y1;
    /* TEST_n / ALPHA_n / FBA_n */
    uint64_t test, alpha;
    uint32_t fba;
    /* TEX0_n */
    uint32_t tbp, tbw, tpsm, tw, th, tcc, tfx, cbp, cpsm, csm, csa;
    /* CLAMP_n */
    uint32_t wms, wmt, minu, maxu, minv, maxv;
    /* TEX1_n */
    uint64_t tex1;
} GsCtx;

static GsCtx  g_ctxs[2];
static GsCtx *g_cx = &g_ctxs[0];   /* context of the primitive being drawn */

/* Context-independent drawing registers */
static uint32_t g_colclamp = 1;    /* COLCLAMP: 1 = clamp 0..255, 0 = wrap */
static uint32_t g_pabe = 0;        /* PABE: blend only pixels whose source alpha MSB is set */
static uint32_t g_ta0 = 0x00, g_ta1 = 0x80, g_aem = 0; /* TEXA */
static uint32_t g_fogcol = 0;      /* FOGCOL (BGR) */
static uint32_t g_fog = 0xFF;      /* current vertex fog coefficient (FOG / XYZF) */
static uint32_t g_clut_cbw = 1, g_clut_cou = 0, g_clut_cov = 0; /* TEXCLUT */
static uint32_t g_scanmsk = 0;
static uint32_t g_dthe = 0;        /* DTHE: dither 16-bit targets */
static int8_t   g_dimx[4][4];      /* DIMX: signed 3-bit dither matrix, [y & 3][x & 3] */

/* CLUT buffer (1KB, 512 halfwords). CT32 entry i: low half at [i], high half at [i + 256]. */
static uint16_t g_clut[512];
static uint32_t g_clut_cbp0 = 0xFFFFFFFFu, g_clut_cbp1 = 0xFFFFFFFFu;
static uint32_t g_clut_gen = 1;

/* BITBLTBUF / TRXPOS / TRXREG / TRXDIR state */
static uint32_t g_dbp = 0, g_dbw = 10, g_dpsm = 0;
static uint32_t g_dsax = 0, g_dsay = 0;
static uint32_t g_sbp = 0, g_sbw = 10, g_spsm = 0;
static uint32_t g_ssax = 0, g_ssay = 0;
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
static inline void gs_select_ctx(void) {
    g_cx = &g_ctxs[(gs_eff_prim() >> 9) & 1u];
}
static float    g_st_s = 0.0f, g_st_t = 0.0f, g_st_q = 1.0f;
static float    g_uv_u = 0.0f, g_uv_v = 0.0f;

typedef struct {
    int32_t  x, y;      /* window coordinates, 12.4 fixed point (XYOFFSET already removed) */
    uint32_t z;
    uint32_t rgba;
    float    u, v;
    float    s, t, q;
    uint32_t f;
} GsVtx;

static GsVtx g_vq[4];
static int   g_vq_len = 0;

static void gs_ctx_defaults(GsCtx *c) {
    memset(c, 0, sizeof(*c));
    c->fbw = 10;
    c->zpsm = 0x30u;
    c->sc_x1 = 639; c->sc_y1 = 447;
    c->test = 0x0000000000030000ull;  /* ZTE=1, ZTST=GEQUAL */
    c->alpha = 0x0000000000000044ull; /* (Cs - Cd) * As + Cd */
    c->tbw = 1; c->tw = 64; c->th = 64; c->tcc = 1;
}

static inline int gs_psm_is_indexed(uint32_t psm) {
    return psm == 0x13u || psm == 0x14u || psm == 0x1Bu || psm == 0x24u || psm == 0x2Cu;
}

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
    uint32_t  clut_gen;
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
    uint32_t clut_gen = gs_psm_is_indexed(psm) ? g_clut_gen : 0u;
    for (uint32_t i = 0; i < GS_GPU_TEX_SLOTS; i++) {
        GsTexSnap *s = &g_tex_snaps[i];
        if (s->snap_id != 0 && s->vram_gen == g_vram_gen && s->clut_gen == clut_gen &&
            s->tbp == tbp && s->tbw == tbw && s->psm == psm &&
            s->tw == tw && s->th == th && s->cbp == cbp &&
            s->cpsm == g_cx->cpsm && s->csa == g_cx->csa) {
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
        s->cpsm = g_cx->cpsm; s->csa = g_cx->csa;
        s->vram_gen = g_vram_gen;
        s->clut_gen = clut_gen;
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
    const GsCtx *c = g_cx;
    uint32_t textured = (ep >> 4) & 1u;
    uint32_t abe      = (ep >> 6) & 1u;
    uint32_t ate      = (uint32_t)(c->test & 1u);
    uint32_t zte      = (uint32_t)((c->test >> 16) & 1u);
    uint32_t flags    = (textured ? 1u : 0u) | (abe ? 2u : 0u) | (is_3d_tri ? 4u : 0u)
                      | (ate ? 8u : 0u) | (zte ? 16u : 0u) | (c->zmsk ? 32u : 0u);
    uint32_t alpha_lo  = (uint32_t)(c->alpha & 0xFFFFFFFFu);
    uint32_t alpha_fix = (uint32_t)((c->alpha >> 32) & 0xFFu);
    uint32_t test_lo   = (uint32_t)(c->test & 0xFFFFFFFFu);

    uint32_t first_v = g_gpu_vtx_back_cnt;
    memcpy(&g_gpu_vtx_back[first_v], verts, (size_t)vcnt * sizeof(GsGpuVertex));
    g_gpu_vtx_back_cnt += vcnt;

    uint32_t snap_id = textured
        ? gs_gpu_capture_tex(c->tbp, c->tbw, c->tpsm,
                             c->tw ? c->tw : 1u, c->th ? c->th : 1u, c->cbp)
        : 0u;

    /* Batch with previous command if state matches identically */
    if (g_gpu_cmd_back_cnt > 0) {
        GsGpuCmd *prev = &g_gpu_cmd_back[g_gpu_cmd_back_cnt - 1];
        if (prev->flags == flags &&
            prev->alpha_lo == alpha_lo && prev->alpha_fix == alpha_fix &&
            prev->test_lo == test_lo &&
            prev->sc_x0 == c->sc_x0 && prev->sc_y0 == c->sc_y0 &&
            prev->sc_x1 == c->sc_x1 && prev->sc_y1 == c->sc_y1 &&
            (!textured || (prev->tbp == c->tbp && prev->tbw == c->tbw &&
                           prev->psm == c->tpsm && prev->tw == c->tw &&
                           prev->th == c->th && prev->cbp == c->cbp &&
                           prev->tcc == c->tcc && prev->tfx == c->tfx &&
                           prev->vram_gen == snap_id))) {
            prev->vertex_count += vcnt;
            return;
        }
    }
    if (g_gpu_cmd_back_cnt >= GS_GPU_MAX_CMD) return;
    GsGpuCmd *cm = &g_gpu_cmd_back[g_gpu_cmd_back_cnt++];
    cm->first_vertex = first_v;
    cm->vertex_count = vcnt;
    cm->tbp = c->tbp; cm->tbw = c->tbw; cm->psm = c->tpsm;
    cm->tw = c->tw ? c->tw : 1u; cm->th = c->th ? c->th : 1u;
    cm->cbp = c->cbp; cm->tcc = c->tcc; cm->tfx = c->tfx;
    cm->flags = flags;
    cm->alpha_lo = alpha_lo; cm->alpha_fix = alpha_fix;
    cm->test_lo = test_lo;
    cm->sc_x0 = c->sc_x0; cm->sc_y0 = c->sc_y0; cm->sc_x1 = c->sc_x1; cm->sc_y1 = c->sc_y1;
    cm->vram_gen = snap_id;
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
    memset(g_clut, 0, sizeof(g_clut));
    g_dthe = 0; memset(g_dimx, 0, sizeof(g_dimx));
    gs_ctx_defaults(&g_ctxs[0]);
    gs_ctx_defaults(&g_ctxs[1]);
    g_cx = &g_ctxs[0];
    g_clut_cbp0 = g_clut_cbp1 = 0xFFFFFFFFu;
    g_gif_kicks = 0;
    g_draw_prims = 0;
    g_hwreg_bytes = 0;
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
static uint32_t gs_read_display_px(uint32_t fbp, uint32_t fbw, uint32_t psm, int32_t x, int32_t y);

/* MOH_GS_STATS=1: per displayed frame, print prim counts per (FRAME, ZBUF, TEST) state and time spent rasterizing. */
static int g_stats_on = -1;
static uint32_t g_flip_count = 0;
static uint64_t g_stat_type[8], g_stat_line_it, g_stat_clut, g_stat_setup, g_stat_bil[2], g_stat_tri0;
typedef struct { uint32_t fbp, fpsm, fbmsk, zbp, zpsm, zmsk, test; uint32_t prims, tex; uint64_t px; uint32_t prim, alpha, tbp, tpsm, tw, th, rgba, tex1; } GsStatRow;
static GsStatRow *g_stat_cur = NULL;
static GsStatRow g_stat_rows[24];
static int g_stat_n = 0;
static uint64_t g_stat_raster_ticks = 0;
static uint64_t g_stat_raster_cyc = 0;
static void gs_stat_prim(int textured) {
    if (g_stats_on <= 0) return;
    g_stat_type[g_prim & 7u]++;
    const GsCtx *c = g_cx;
    uint32_t t = (uint32_t)c->test;
    for (int i = 0; i < g_stat_n; i++) {
        GsStatRow *r = &g_stat_rows[i];
        if (r->fbp == c->fbp && r->fpsm == c->fpsm && r->fbmsk == c->fbmsk &&
            r->zbp == c->zbp && r->zpsm == c->zpsm && r->zmsk == c->zmsk && r->test == t &&
            r->prim == (gs_eff_prim() & 0x7FFu) && r->alpha == (uint32_t)(c->alpha & 0xFF) && r->tbp == c->tbp) {
            r->prims++; r->tex += (uint32_t)textured; g_stat_cur = r; return;
        }
    }
    if (g_stat_n < 24) {
        GsStatRow r = { c->fbp, c->fpsm, c->fbmsk, c->zbp, c->zpsm, c->zmsk, t, 1, (uint32_t)textured, 0,
                        gs_eff_prim() & 0x7FFu, (uint32_t)(c->alpha & 0xFF), c->tbp, c->tpsm, c->tw, c->th, g_rgba, (uint32_t)c->tex1 };
        g_stat_rows[g_stat_n] = r;
        g_stat_cur = &g_stat_rows[g_stat_n++];
    } else {
        g_stat_cur = NULL;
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
    printf("[GS-STATS] rcyc=%.2fM flip dispfb=0x%llX frame=%.1fms raster=%.1fms rows=%d types=%llu/%llu/%llu/%llu/%llu/%llu/%llu lineit=%llu clut=%llu setup=%llu bil=%llu/%llu tri0=%llu\n",
           (double)g_stat_raster_cyc / 1e6, (unsigned long long)dispfb, frame_ms, rast_ms, g_stat_n,
           (unsigned long long)g_stat_type[0], (unsigned long long)g_stat_type[1], (unsigned long long)g_stat_type[2],
           (unsigned long long)g_stat_type[3], (unsigned long long)g_stat_type[4], (unsigned long long)g_stat_type[5],
           (unsigned long long)g_stat_type[6], (unsigned long long)g_stat_line_it, (unsigned long long)g_stat_clut,
           (unsigned long long)g_stat_setup, (unsigned long long)g_stat_bil[0], (unsigned long long)g_stat_bil[1], (unsigned long long)g_stat_tri0);
    memset(g_stat_type, 0, sizeof g_stat_type); g_stat_line_it = g_stat_clut = g_stat_setup = 0; g_stat_bil[0] = g_stat_bil[1] = 0; g_stat_tri0 = 0;
    for (int i = 0; i < g_stat_n; i++) {
        GsStatRow *r = &g_stat_rows[i];
        printf("    fbp=0x%03X psm=0x%02X fbmsk=0x%08X zbp=0x%03X zpsm=0x%02X zmsk=%u test=0x%05X prims=%u tex=%u px=%llu"
               " prim=0x%03X alpha=0x%02X tbp=0x%04X tpsm=0x%02X %ux%u rgba=0x%08X tex1=0x%X\n",
               r->fbp, r->fpsm, r->fbmsk, r->zbp, r->zpsm, r->zmsk, r->test, r->prims, r->tex, (unsigned long long)r->px,
               r->prim, r->alpha, r->tbp, r->tpsm, r->tw, r->th, r->rgba, r->tex1);
    }
    g_stat_n = 0;
    g_stat_cur = NULL;
    g_stat_raster_ticks = 0;
    g_stat_raster_cyc = 0;
}

void gs_priv_wr64_sync(uint32_t phys, uint64_t val) {
    switch (phys) {
        case 0x12000000u: g_pmode = val; break;
        case 0x12000070u: g_dispfb1 = val; break;
        case 0x12000080u: g_display1 = val; break;
        case 0x12000090u: { /* DISPFB2: front-buffer swap -> snapshot tear-free frame! */
            g_dispfb2 = val;
            g_flip_count++;
            gs_stat_flush(val);
            if (!g_gpu_mode) {
                uint32_t fbp = (uint32_t)(val & 0x1FFu);
                uint32_t fbw = (uint32_t)((val >> 9) & 0x3Fu);
                uint32_t psm = (uint32_t)((val >> 15) & 0x1Fu);
                if (fbw == 0) fbw = 10;
                for (int y = 0; y < 448; y++) {
                    for (int x = 0; x < 640; x++) {
                        g_present_fb[y * 640 + x] = gs_read_display_px(fbp, fbw, psm, x, y);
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
 * Required because EAGL uploads PSMT4/PSMT8 textures via PSMCT32 DMA swizzling!
 * Z formats use the colour layout of the same bit depth with the block index XOR 0x18. */
#define GS_ZBLK_XOR 0x18u
static inline uint32_t gs_addr_psmct32x(uint32_t bp_blk, uint32_t bw_64, uint32_t x, uint32_t y, uint32_t blk_xor) {
    uint32_t bw = bw_64 ? bw_64 : 1u;
    uint32_t px = x & 63u, py = y & 31u;
    uint32_t bx = px >> 3, by = py >> 3;
    uint32_t blk = (bx & 1u) | ((by & 1u) << 1) | ((bx & 2u) << 1) | ((by & 2u) << 2) | ((bx & 4u) << 2);
    uint32_t col = (px & 1u) | ((px & 6u) << 1) | ((py & 1u) << 1) | ((py & 6u) << 3);
    uint32_t page = (y >> 5) * bw + (x >> 6);
    return (((bp_blk + page * 32u + (blk ^ blk_xor)) * 256u) + col * 4u) & (GS_VRAM_SIZE - 1u);
}
static inline uint32_t gs_addr_psmct32(uint32_t bp_blk, uint32_t bw_64, uint32_t x, uint32_t y) {
    return gs_addr_psmct32x(bp_blk, bw_64, x, y, 0u);
}

static inline uint32_t gs_addr_psmct16x(uint32_t bp_blk, uint32_t bw_64, uint32_t x, uint32_t y, int is_16s, uint32_t blk_xor) {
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
    return (((bp_blk + page * 32u + (blk ^ blk_xor)) * 256u) + col * 2u) & (GS_VRAM_SIZE - 1u);
}
static inline uint32_t gs_addr_psmct16(uint32_t bp_blk, uint32_t bw_64, uint32_t x, uint32_t y, int is_16s) {
    return gs_addr_psmct16x(bp_blk, bw_64, x, y, is_16s, 0u);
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

static inline uint16_t vram_get16(uint32_t off) { uint16_t v; memcpy(&v, g_vram + off, 2); return v; }
static inline uint32_t vram_get32(uint32_t off) { uint32_t v; memcpy(&v, g_vram + off, 4); return v; }

/* Raw pixel access in any storage format (used by local->local transfers).
 * Values: CT32/Z32 32-bit, CT24/Z24 low 24 bits, CT16/CT16S/Z16/Z16S 16-bit, T8/T8H 8-bit index, T4/T4HL/T4HH 4-bit index. */
static uint32_t gs_px_read(uint32_t psm, uint32_t bp, uint32_t bw, uint32_t x, uint32_t y) {
    x &= 2047u; y &= 2047u;
    uint32_t zx = ((psm & 0x30u) == 0x30u) ? GS_ZBLK_XOR : 0u;
    switch (psm) {
        case 0x00: case 0x30: return vram_get32(gs_addr_psmct32x(bp, bw, x, y, zx));
        case 0x01: case 0x31: return vram_get32(gs_addr_psmct32x(bp, bw, x, y, zx)) & 0xFFFFFFu;
        case 0x02: case 0x0A: case 0x32: case 0x3A:
            return vram_get16(gs_addr_psmct16x(bp, bw, x, y, (psm & 8u) != 0u, zx));
        case 0x13: return g_vram[gs_addr_psmt8(bp, bw, x, y)];
        case 0x14: { uint32_t n = gs_nibble_psmt4(bp, bw, x, y); uint8_t b = g_vram[n >> 1]; return (n & 1u) ? (b >> 4) : (b & 15u); }
        case 0x1B: return g_vram[gs_addr_psmct32(bp, bw, x, y) + 3u];
        case 0x24: return g_vram[gs_addr_psmct32(bp, bw, x, y) + 3u] & 15u;
        case 0x2C: return g_vram[gs_addr_psmct32(bp, bw, x, y) + 3u] >> 4;
        default: return 0;
    }
}
static void gs_px_write(uint32_t psm, uint32_t bp, uint32_t bw, uint32_t x, uint32_t y, uint32_t v) {
    x &= 2047u; y &= 2047u;
    uint32_t zx = ((psm & 0x30u) == 0x30u) ? GS_ZBLK_XOR : 0u;
    switch (psm) {
        case 0x00: case 0x30: { uint32_t o = gs_addr_psmct32x(bp, bw, x, y, zx); memcpy(g_vram + o, &v, 4); break; }
        case 0x01: case 0x31: { uint32_t o = gs_addr_psmct32x(bp, bw, x, y, zx);
            g_vram[o] = (uint8_t)v; g_vram[o + 1] = (uint8_t)(v >> 8); g_vram[o + 2] = (uint8_t)(v >> 16); break; }
        case 0x02: case 0x0A: case 0x32: case 0x3A: {
            uint16_t h = (uint16_t)v; memcpy(g_vram + gs_addr_psmct16x(bp, bw, x, y, (psm & 8u) != 0u, zx), &h, 2); break; }
        case 0x13: g_vram[gs_addr_psmt8(bp, bw, x, y)] = (uint8_t)v; break;
        case 0x14: { uint32_t n = gs_nibble_psmt4(bp, bw, x, y), o = n >> 1;
            g_vram[o] = (n & 1u) ? (uint8_t)((g_vram[o] & 0x0Fu) | ((v & 15u) << 4)) : (uint8_t)((g_vram[o] & 0xF0u) | (v & 15u)); break; }
        case 0x1B: g_vram[gs_addr_psmct32(bp, bw, x, y) + 3u] = (uint8_t)v; break;
        case 0x24: { uint32_t o = gs_addr_psmct32(bp, bw, x, y) + 3u; g_vram[o] = (uint8_t)((g_vram[o] & 0xF0u) | (v & 15u)); break; }
        case 0x2C: { uint32_t o = gs_addr_psmct32(bp, bw, x, y) + 3u; g_vram[o] = (uint8_t)((g_vram[o] & 0x0Fu) | ((v & 15u) << 4)); break; }
        default: break;
    }
}

/* 16-bit colour (A1 B5 G5 R5) -> 32-bit with frame buffer alpha semantics (A bit -> 0x80) */
static inline uint32_t gs_c16_to_32(uint32_t p16) {
    return (((p16 >> 0) & 31u) << 3) | ((((p16 >> 5) & 31u) << 3) << 8) |
           ((((p16 >> 10) & 31u) << 3) << 16) | ((p16 & 0x8000u) ? 0x80000000u : 0u);
}
static inline uint32_t gs_c32_to_16(uint32_t c) {
    return ((c >> 3) & 0x1Fu) | ((c >> 6) & 0x3E0u) | ((c >> 9) & 0x7C00u) | ((c >> 16) & 0x8000u);
}

/* Display read-out (PMODE/DISPFB PSM): CT32/CT24/CT16/CT16S */
static uint32_t gs_read_display_px(uint32_t fbp, uint32_t fbw, uint32_t psm, int32_t x, int32_t y) {
    if (psm == 2u || psm == 10u) {
        return gs_c16_to_32(vram_get16(gs_addr_psmct16(fbp * 32u, fbw, (uint32_t)x, (uint32_t)y, psm == 10u)));
    }
    return vram_get_px32(fbp * 32u, fbw, x, y);
}

static void gs_hwreg_write64(uint64_t val) {
    if (!g_trx_active || g_rrw == 0 || g_rrh == 0) return;
    g_hwreg_bytes += 8;
    uint32_t zx = ((g_dpsm & 0x30u) == 0x30u) ? GS_ZBLK_XOR : 0u; /* PSMZ* uploads */
    uint32_t dpsm = zx ? (g_dpsm & 0x0Fu) : g_dpsm;               /* Z32->CT32, Z24->CT24, Z16->CT16, Z16S->CT16S */
    if (dpsm == 0) { /* PSMCT32 */
        for (int i = 0; i < 2; i++) {
            uint32_t px = (uint32_t)((val >> (i * 32)) & 0xFFFFFFFFu);
            uint32_t off = gs_addr_psmct32x(g_dbp, g_dbw, g_dsax + g_trx_x, g_dsay + g_trx_y, zx);
            memcpy(g_vram + off, &px, 4);
            if (++g_trx_x >= g_rrw) { g_trx_x = 0; if (++g_trx_y >= g_rrh) { g_trx_active = 0; break; } }
        }
    } else if (dpsm == 1) { /* PSMCT24: 3 bytes/pixel, preserves upper 8 bits [off+3] */
        for (int i = 0; i < 8; i++) {
            g_trx24_buf[g_trx24_len++] = (uint8_t)((val >> (i * 8)) & 0xFFu);
            if (g_trx24_len == 3) {
                uint32_t off = gs_addr_psmct32x(g_dbp, g_dbw, g_dsax + g_trx_x, g_dsay + g_trx_y, zx);
                g_vram[off + 0] = g_trx24_buf[0];
                g_vram[off + 1] = g_trx24_buf[1];
                g_vram[off + 2] = g_trx24_buf[2];
                g_trx24_len = 0;
                if (++g_trx_x >= g_rrw) { g_trx_x = 0; if (++g_trx_y >= g_rrh) { g_trx_active = 0; break; } }
            }
        }
    } else if (dpsm == 2 || dpsm == 10) { /* PSMCT16 / PSMCT16S */
        int is_16s = (dpsm == 10);
        for (int i = 0; i < 4; i++) {
            uint16_t p16 = (uint16_t)((val >> (i * 16)) & 0xFFFFu);
            uint32_t off = gs_addr_psmct16x(g_dbp, g_dbw, g_dsax + g_trx_x, g_dsay + g_trx_y, is_16s, zx);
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

/* ---- CLUT buffer ----------------------------------------------------------------------------
 * TEX0/TEX2 CLD decides whether the CLUT is (re)loaded from VRAM into the 1KB CLUT buffer at the
 * time the register is written. CSM1: CT32 8-bit is a 16x16 block-ordered region, 4-bit an 8x2
 * region (buffer width 64). CSM2: a linear row at (COU*16, COV) in a CBW-wide buffer (CT16 only).
 * CSA offsets 4-bit CLUTs in 16-entry steps (0..15 for CT32, 0..31 for CT16). */
static void gs_clut_load(uint32_t psm, uint32_t cbp, uint32_t cpsm, uint32_t csm, uint32_t csa, uint32_t cld) {
    if (!gs_psm_is_indexed(psm)) return;
    switch (cld) {
        case 0: return;
        case 1: break;
        case 2: g_clut_cbp0 = cbp; break;
        case 3: g_clut_cbp1 = cbp; break;
        case 4: if (g_clut_cbp0 == cbp) return; g_clut_cbp0 = cbp; break;
        case 5: if (g_clut_cbp1 == cbp) return; g_clut_cbp1 = cbp; break;
        default: return;
    }
    int is8 = (psm == 0x13u || psm == 0x1Bu);
    uint32_t n = is8 ? 256u : 16u;
    g_stat_clut++;
    int ct16 = (cpsm == 2u || cpsm == 10u);
    uint32_t bw = csm ? (g_clut_cbw ? g_clut_cbw : 1u) : 1u;
    for (uint32_t i = 0; i < n; i++) {
        uint32_t x, y;
        if (csm) {
            x = g_clut_cou * 16u + i; y = g_clut_cov;
        } else if (is8) {
            uint32_t ci = (i & 0xE7u) | ((i & 0x08u) << 1) | ((i & 0x10u) >> 1);
            x = ci & 15u; y = ci >> 4;
        } else {
            x = i & 7u; y = i >> 3;
        }
        if (ct16) {
            uint16_t p = vram_get16(gs_addr_psmct16(cbp, bw, x, y, cpsm == 10u));
            g_clut[(csa * 16u + i) & 511u] = p;
        } else {
            uint32_t p = vram_get32(gs_addr_psmct32(cbp, bw, x, y));
            uint32_t e = ((csa & 15u) * 16u + i) & 255u;
            g_clut[e] = (uint16_t)(p & 0xFFFFu);
            g_clut[e + 256u] = (uint16_t)(p >> 16);
        }
    }
    g_clut_gen++;
}

/* 16-bit texel / CLUT entry -> RGBA8 with TEXA alpha expansion */
static inline uint32_t gs_tex16_to_32(uint32_t p16) {
    uint32_t rgb = (((p16 >> 0) & 31u) << 3) | ((((p16 >> 5) & 31u) << 3) << 8) | ((((p16 >> 10) & 31u) << 3) << 16);
    uint32_t a = (p16 & 0x8000u) ? g_ta1 : ((g_aem && (p16 & 0x7FFFu) == 0u) ? 0u : g_ta0);
    return rgb | (a << 24);
}

static inline uint32_t gs_clut_read(uint32_t idx, int is_8bit) {
    uint32_t csa = g_cx->csa;
    if (g_cx->cpsm == 2u || g_cx->cpsm == 10u) {
        uint32_t e = is_8bit ? ((csa * 16u + idx) & 511u) : ((csa * 16u + (idx & 15u)) & 511u);
        return gs_tex16_to_32(g_clut[e]);
    }
    uint32_t e = ((csa & 15u) * 16u + idx) & 255u;
    return (uint32_t)g_clut[e] | ((uint32_t)g_clut[e + 256u] << 16);
}

static inline uint32_t gs_sample_tex_params(uint32_t tbp, uint32_t tbw, uint32_t psm,
                                            uint32_t tw, uint32_t th, uint32_t cbp,
                                            uint32_t tx, uint32_t ty) {
    (void)tw; (void)th; (void)cbp;
    switch (psm) {
        case 0x00: return vram_get32(gs_addr_psmct32(tbp, tbw, tx, ty));
        case 0x30: return vram_get32(gs_addr_psmct32x(tbp, tbw, tx, ty, GS_ZBLK_XOR));
        case 0x01: case 0x31: { /* PSMCT24 / PSMZ24: alpha from TEXA */
            uint32_t px = vram_get32(gs_addr_psmct32x(tbp, tbw, tx, ty, psm == 0x31u ? GS_ZBLK_XOR : 0u)) & 0x00FFFFFFu;
            uint32_t a = (g_aem && px == 0u) ? 0u : g_ta0;
            return px | (a << 24);
        }
        case 0x02: case 0x0A: case 0x32: case 0x3A:
            return gs_tex16_to_32(vram_get16(gs_addr_psmct16x(tbp, tbw, tx, ty, (psm & 8u) != 0u,
                                                              (psm & 0x30u) == 0x30u ? GS_ZBLK_XOR : 0u)));
        case 0x13: /* PSMT8 */
            return gs_clut_read(g_vram[gs_addr_psmt8(tbp, tbw, tx, ty)], 1);
        case 0x14: { /* PSMT4 */
            uint32_t nib = gs_nibble_psmt4(tbp, tbw, tx, ty);
            uint8_t b = g_vram[nib >> 1];
            return gs_clut_read((nib & 1u) ? (b >> 4) : (b & 0x0Fu), 0);
        }
        case 0x1B: /* PSMT8H */
            return gs_clut_read(g_vram[gs_addr_psmct32(tbp, tbw, tx, ty) + 3u], 1);
        case 0x24: case 0x2C: { /* PSMT4HL / PSMT4HH */
            uint8_t b = g_vram[gs_addr_psmct32(tbp, tbw, tx, ty) + 3u];
            return gs_clut_read((psm == 0x2Cu) ? (b >> 4) : (b & 0x0Fu), 0);
        }
        default: break;
    }
    {
        static uint64_t s_unk_psm_mask = 0;
        if (psm < 64 && !(s_unk_psm_mask & (1ull << psm))) {
            s_unk_psm_mask |= (1ull << psm);
            printf("[GS-WARN] Unsupported texture PSM=0x%X tbp=0x%X cbp=0x%X\n", psm, tbp, cbp);
        }
    }
    return 0x80808080u;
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

/* ---- Per-primitive derived state ------------------------------------------------------------ */
enum { FB_32 = 0, FB_24 = 1, FB_16 = 2 };
typedef struct {
    /* frame */
    uint32_t fb_bp, fbw, fb_wpx, fb_fmt, fb_16s, fb_xor;
    uint32_t fbmsk;        /* in target format (32-bit, or 16-bit for CT16) */
    int      fb_off;       /* every bit masked */
    /* depth */
    int      zte, zwrite;
    uint32_t ztst, z_bp, z_fmt, z_16s, zmax;
    /* texture */
    int      textured, use_uv;
    uint32_t tbp, tbw, tpsm, tcc, tfx;
    int32_t  tw, th;
    uint32_t wms, wmt;
    int32_t  minu, maxu, minv, maxv;
    int      bilinear;
    /* tests / blend */
    int      ate; uint32_t atst, aref, afail;
    int      date; uint32_t datm;
    int      abe; uint32_t asel, bsel, csel, dsel, fix;
    int      pabe, colclamp, fba;
    int      fge;
    uint32_t scanmsk;
    int      gouraud;
    int      dither;
} GsDraw;
static GsDraw g_d;

/* MOH_GS_TEXDUMP=<tbp hex>: write the decoded texture (RGB | alpha*2) of draws using that TBP,
 * at most once per 100 displayed frames, up to 6 files: gs_texdump_<tbp>_<n>.ppm */
static void gs_texdump_check(const GsCtx *c) {
    static int s_init = 0, s_n = 0; static uint32_t s_tbp = 0xFFFFFFFFu, s_last = 0;
    if (!s_init) { const char *e = getenv("MOH_GS_TEXDUMP"); if (e && *e) s_tbp = (uint32_t)strtoul(e, NULL, 16); s_init = 1; }
    if (c->tbp != s_tbp || s_n >= 6 || (s_n > 0 && g_flip_count - s_last < 100)) return;
    s_last = g_flip_count;
    uint32_t tw = c->tw > 1024 ? 1024 : c->tw, th = c->th > 1024 ? 1024 : c->th;
    uint32_t *px = (uint32_t *)malloc((size_t)tw * th * 4u);
    if (!px) return;
    gs_decode_texture_rgba(c->tbp, c->tbw, c->tpsm, tw, th, c->cbp, px);
    char name[96]; snprintf(name, sizeof name, "gs_texdump_%04X_%d.ppm", c->tbp, s_n++);
    FILE *f = fopen(name, "wb");
    if (f) {
        fprintf(f, "P6\n%u %u\n255\n", tw * 2u, th);
        for (uint32_t y = 0; y < th; y++) {
            for (uint32_t x = 0; x < tw; x++) { uint32_t q = px[y * tw + x]; uint8_t b[3] = { (uint8_t)q, (uint8_t)(q >> 8), (uint8_t)(q >> 16) }; fwrite(b, 1, 3, f); }
            for (uint32_t x = 0; x < tw; x++) { uint32_t a = (px[y * tw + x] >> 24) * 2u; if (a > 255) a = 255; uint8_t b[3] = { (uint8_t)a, (uint8_t)a, (uint8_t)a }; fwrite(b, 1, 3, f); }
        }
        fclose(f);
        printf("[GS-TEXDUMP] %s tbp=0x%X tbw=%u psm=0x%X %ux%u cbp=0x%X cpsm=0x%X csm=%u csa=%u\n", name, c->tbp, c->tbw, c->tpsm, tw, th, c->cbp, c->cpsm, c->csm, c->csa);
    }
    free(px);
}

/* MOH_GS_WATCH=<page hex>: log uploads and draws (frame or Z) whose page range covers that page. */
static int g_watch_init = 0;
static uint32_t g_watch_page = 0xFFFFFFFFu;
static uint32_t gs_watch_page(void) {
    if (!g_watch_init) { const char *e = getenv("MOH_GS_WATCH"); if (e && *e) g_watch_page = (uint32_t)strtoul(e, NULL, 16); g_watch_init = 1; }
    return g_watch_page;
}
static void gs_watch_draw(const GsCtx *c, uint32_t ep) {
    uint32_t wp = gs_watch_page();
    if (wp == 0xFFFFFFFFu) return;
    static uint32_t s_last_flip = 0xFFFFFFFFu, s_last_key[8]; static int s_nk = 0;
    uint32_t rows16 = ((c->fpsm & 0xFu) == 2u || (c->fpsm & 0xFu) == 0xAu) ? 64u : 32u;
    uint32_t zrows = ((c->zpsm & 0xFu) >= 2u) ? 64u : 32u;
    uint32_t h = (uint32_t)c->sc_y1 + 1u;
    uint32_t fend = c->fbp + c->fbw * ((h + rows16 - 1u) / rows16);
    uint32_t zend = c->zbp + c->fbw * ((h + zrows - 1u) / zrows);
    int fhit = (wp >= c->fbp && wp < fend && c->fbmsk != 0xFFFFFFFFu);
    int zhit = (((c->test >> 16) & 1u) && !c->zmsk && wp >= c->zbp && wp < zend);
    if (!fhit && !zhit) return;
    if (s_last_flip != g_flip_count) { s_last_flip = g_flip_count; s_nk = 0; }
    uint32_t key = (c->fbp << 20) ^ (c->zbp << 8) ^ (uint32_t)fhit ^ ((uint32_t)zhit << 1) ^ (ep << 3);
    for (int i = 0; i < s_nk; i++) if (s_last_key[i] == key) return;
    if (s_nk < 8) s_last_key[s_nk++] = key;
    printf("[GS-WATCH] flip=%u draw %s%s fbp=0x%X fbw=%u fpsm=0x%X fbmsk=0x%08X zbp=0x%X zpsm=0x%X sc=%d,%d-%d,%d prim=0x%X tbp=0x%X\n",
           g_flip_count, fhit ? "FRAME" : "", zhit ? "ZBUF" : "", c->fbp, c->fbw, c->fpsm, c->fbmsk, c->zbp, c->zpsm,
           c->sc_x0, c->sc_y0, c->sc_x1, c->sc_y1, ep, c->tbp);
}

static void gs_setup_draw(uint32_t ep) {
    const GsCtx *c = g_cx;
    GsDraw *d = &g_d;
    g_stat_setup++;
    gs_watch_draw(c, ep);
    d->fb_bp = c->fbp * 32u;
    d->fbw = c->fbw;
    d->fb_wpx = c->fbw * 64u;
    uint32_t fpsm = c->fpsm;
    d->fb_xor = ((fpsm & 0x30u) == 0x30u) ? GS_ZBLK_XOR : 0u;
    uint32_t base = fpsm & 0x0Fu;
    d->fb_16s = (base == 0x0Au);
    if (base == 2u || base == 0x0Au) {
        d->fb_fmt = FB_16;
        uint32_t m = c->fbmsk;
        d->fbmsk = ((m >> 3) & 0x1Fu) | ((m >> 6) & 0x3E0u) | ((m >> 9) & 0x7C00u) | ((m >> 16) & 0x8000u);
        d->fb_off = (d->fbmsk == 0xFFFFu);
    } else {
        d->fb_fmt = (base == 1u) ? FB_24 : FB_32;
        d->fbmsk = c->fbmsk | ((base == 1u) ? 0xFF000000u : 0u);
        d->fb_off = (d->fbmsk == 0xFFFFFFFFu);
    }
    if (c->fbw == 0) d->fb_off = 1;

    uint64_t t = c->test;
    d->ate = (int)(t & 1u);
    d->atst = (uint32_t)((t >> 1) & 7u);
    d->aref = (uint32_t)((t >> 4) & 0xFFu);
    d->afail = (uint32_t)((t >> 12) & 3u);
    d->date = (int)((t >> 14) & 1u);
    d->datm = (uint32_t)((t >> 15) & 1u);
    d->zte = (int)((t >> 16) & 1u);
    d->ztst = (uint32_t)((t >> 17) & 3u);
    d->z_bp = c->zbp * 32u;
    uint32_t zb = c->zpsm & 0x0Fu;
    d->z_fmt = (zb == 0u) ? FB_32 : (zb == 1u) ? FB_24 : FB_16;
    d->z_16s = (zb == 0x0Au);
    d->zmax = (d->z_fmt == FB_32) ? 0xFFFFFFFFu : (d->z_fmt == FB_24) ? 0xFFFFFFu : 0xFFFFu;
    d->zwrite = d->zte && !c->zmsk;

    d->textured = (int)((ep >> 4) & 1u);
    d->use_uv = (int)((ep >> 8) & 1u);
    d->gouraud = (int)((ep >> 3) & 1u);
    d->fge = (int)((ep >> 5) & 1u);
    d->abe = (int)((ep >> 6) & 1u);
    d->tbp = c->tbp; d->tbw = c->tbw; d->tpsm = c->tpsm;
    if (d->textured) gs_texdump_check(c);
    d->tcc = c->tcc; d->tfx = c->tfx;
    d->tw = (int32_t)(c->tw ? c->tw : 1u); if (d->tw > 1024) d->tw = 1024;
    d->th = (int32_t)(c->th ? c->th : 1u); if (d->th > 1024) d->th = 1024;
    d->wms = c->wms; d->wmt = c->wmt;
    d->minu = (int32_t)c->minu; d->maxu = (int32_t)c->maxu;
    d->minv = (int32_t)c->minv; d->maxv = (int32_t)c->maxv;
    /* Bilinear only for magnification with a fixed LOD (LCM=1 or FST=1 => LOD = K) */
    {
        uint64_t t1 = c->tex1;
        int lcm = (int)(t1 & 1u);
        int32_t k = (int32_t)((t1 >> 32) & 0xFFFu); if (k & 0x800) k -= 0x1000; /* signed 7.4 */
        int mmag = (int)((t1 >> 5) & 1u);
        uint32_t mmin = (uint32_t)((t1 >> 6) & 7u);
        int lin = 0;
        if (lcm || d->use_uv) lin = (k <= 0) ? mmag : (mmin == 1u || mmin == 4u || mmin == 5u);
        else lin = mmag; /* perspective LOD not modelled: use the magnification filter */
        static int s_bil = -1;
        if (s_bil < 0) { const char *e = getenv("MOH_GS_BILINEAR"); s_bil = (e && *e == '0') ? 0 : 1; }
        d->bilinear = lin && d->textured && s_bil;
    }

    d->asel = (uint32_t)(c->alpha & 3u);
    d->bsel = (uint32_t)((c->alpha >> 2) & 3u);
    d->csel = (uint32_t)((c->alpha >> 4) & 3u);
    d->dsel = (uint32_t)((c->alpha >> 6) & 3u);
    d->fix  = (uint32_t)((c->alpha >> 32) & 0xFFu);
    d->pabe = (int)g_pabe;
    d->colclamp = (int)g_colclamp;
    d->fba = (int)c->fba;
    d->scanmsk = g_scanmsk;
    d->dither = (d->fb_fmt == FB_16) && g_dthe;
}

static inline uint32_t gs_fb_addr(int32_t x, int32_t y) {
    return (g_d.fb_fmt == FB_16)
        ? gs_addr_psmct16x(g_d.fb_bp, g_d.fbw, (uint32_t)x, (uint32_t)y, g_d.fb_16s, g_d.fb_xor)
        : gs_addr_psmct32x(g_d.fb_bp, g_d.fbw, (uint32_t)x, (uint32_t)y, g_d.fb_xor);
}
/* Destination colour as RGBA8: CT24 reads alpha as 0x80 (1.0), CT16 alpha bit -> 0x80 */
static inline uint32_t gs_fb_read(uint32_t off) {
    if (g_d.fb_fmt == FB_16) return gs_c16_to_32(vram_get16(off));
    uint32_t px = vram_get32(off);
    if (g_d.fb_fmt == FB_24) px = (px & 0x00FFFFFFu) | 0x80000000u;
    return px;
}
static inline void gs_fb_write(uint32_t off, uint32_t c, int rgb_only) {
    if (g_d.fb_fmt == FB_16) {
        uint32_t msk = g_d.fbmsk | (rgb_only ? 0x8000u : 0u);
        uint32_t v = gs_c32_to_16(c);
        if (msk) v = (vram_get16(off) & msk) | (v & ~msk);
        uint16_t v16 = (uint16_t)v;
        memcpy(g_vram + off, &v16, 2);
    } else {
        uint32_t msk = g_d.fbmsk | (rgb_only ? 0xFF000000u : 0u);
        if (msk) c = (vram_get32(off) & msk) | (c & ~msk);
        memcpy(g_vram + off, &c, 4);
    }
}
static inline uint32_t gs_z_addr(int32_t x, int32_t y) {
    return (g_d.z_fmt == FB_16)
        ? gs_addr_psmct16x(g_d.z_bp, g_d.fbw, (uint32_t)x, (uint32_t)y, g_d.z_16s, GS_ZBLK_XOR)
        : gs_addr_psmct32x(g_d.z_bp, g_d.fbw, (uint32_t)x, (uint32_t)y, GS_ZBLK_XOR);
}
static inline uint32_t gs_z_read(uint32_t off) {
    if (g_d.z_fmt == FB_16) return vram_get16(off);
    uint32_t z = vram_get32(off);
    return (g_d.z_fmt == FB_24) ? (z & 0xFFFFFFu) : z;
}
static inline void gs_z_write(uint32_t off, uint32_t z) {
    if (g_d.z_fmt == FB_16) { uint16_t v = (uint16_t)z; memcpy(g_vram + off, &v, 2); }
    else if (g_d.z_fmt == FB_24) { g_vram[off] = (uint8_t)z; g_vram[off + 1] = (uint8_t)(z >> 8); g_vram[off + 2] = (uint8_t)(z >> 16); }
    else memcpy(g_vram + off, &z, 4);
}

static inline int32_t gs_floor_i(float f) {
    int32_t i = (int32_t)f;
    return (f < (float)i) ? i - 1 : i;
}

static inline int32_t gs_wrap(int32_t c, uint32_t mode, int32_t size, int32_t mn, int32_t mx) {
    switch (mode) {
        case 0: return c & (size - 1);                                   /* REPEAT */
        case 1: return c < 0 ? 0 : (c >= size ? size - 1 : c);          /* CLAMP */
        case 2: return c < mn ? mn : (c > mx ? mx : c);                  /* REGION_CLAMP */
        default: return (c & mn) | mx;                                   /* REGION_REPEAT */
    }
}

static inline uint32_t gs_tex_texel(int32_t u, int32_t v) {
    u = gs_wrap(u, g_d.wms, g_d.tw, g_d.minu, g_d.maxu);
    v = gs_wrap(v, g_d.wmt, g_d.th, g_d.minv, g_d.maxv);
    return gs_sample_tex_params(g_d.tbp, g_d.tbw, g_d.tpsm, (uint32_t)g_d.tw, (uint32_t)g_d.th, 0u,
                                (uint32_t)u, (uint32_t)v);
}

/* Texture lookup at texel-space coordinates (u, v) (texel centres at +0.5 for bilinear) */
static inline uint32_t gs_tex_sample(float u, float v) {
    if (!g_d.bilinear) return gs_tex_texel(gs_floor_i(u), gs_floor_i(v));
    float fu = u - 0.5f, fv = v - 0.5f;
    int32_t iu = gs_floor_i(fu), iv = gs_floor_i(fv);
    uint32_t wu = (uint32_t)((fu - (float)iu) * 16.0f), wv = (uint32_t)((fv - (float)iv) * 16.0f);
    if (wu > 16u) wu = 16u;
    if (wv > 16u) wv = 16u;
    uint32_t c00 = gs_tex_texel(iu, iv);
    g_stat_bil[(wu | wv) != 0u]++;
    if ((wu | wv) == 0u) return c00; /* sampling exactly at a texel centre */
    uint32_t c10 = wu ? gs_tex_texel(iu + 1, iv) : c00;
    uint32_t c01 = wv ? gs_tex_texel(iu, iv + 1) : c00;
    uint32_t c11 = (wu && wv) ? gs_tex_texel(iu + 1, iv + 1) : (wu ? c10 : c01);
    uint32_t out = 0;
    for (int sh = 0; sh < 32; sh += 8) {
        uint32_t a = (c00 >> sh) & 0xFFu, b = (c10 >> sh) & 0xFFu;
        uint32_t c = (c01 >> sh) & 0xFFu, e = (c11 >> sh) & 0xFFu;
        uint32_t top = a * (16u - wu) + b * wu;
        uint32_t bot = c * (16u - wu) + e * wu;
        uint32_t r = (top * (16u - wv) + bot * wv) >> 8;
        out |= (r & 0xFFu) << sh;
    }
    return out;
}

/* Full GS pixel pipeline for one fragment: scissor is done by the caller.
 * Order: DATE, depth test, texture, fog, alpha test, Z write, blend, COLCLAMP, FBA, FBMSK write. */
static inline void gs_pixel(int32_t x, int32_t y, uint32_t z, uint32_t vcol, float tu, float tv, uint32_t fog) {
    if (g_stat_cur) g_stat_cur->px++;
    if (x < 0 || y < 0 || y >= 2048) return;
    if (g_d.scanmsk >= 2u && (uint32_t)(y & 1) == (g_d.scanmsk & 1u)) return;
    int fb_in = (uint32_t)x < g_d.fb_wpx;
    uint32_t fb_off = 0, dst = 0;
    int have_dst = 0;
    if (g_d.date && fb_in) {
        fb_off = gs_fb_addr(x, y);
        dst = gs_fb_read(fb_off);
        have_dst = 1;
        if ((dst >> 31) != g_d.datm) return;
    }

    uint32_t z_off = 0;
    int have_zoff = 0;
    if (g_d.zte) {
        if (z > g_d.zmax) z = g_d.zmax;
        if (g_d.ztst != 1u) {
            if (g_d.ztst == 0u) return;
            z_off = gs_z_addr(x, y);
            have_zoff = 1;
            uint32_t oldz = gs_z_read(z_off);
            if (g_d.ztst == 2u ? (z < oldz) : (z <= oldz)) return;
        }
    }

    uint32_t sr = vcol & 0xFFu;
    uint32_t sg = (vcol >> 8) & 0xFFu;
    uint32_t sb = (vcol >> 16) & 0xFFu;
    uint32_t sa = (vcol >> 24) & 0xFFu;

    if (g_d.textured) {
        uint32_t tc = gs_tex_sample(tu, tv);
        uint32_t tr = tc & 0xFFu;
        uint32_t tg = (tc >> 8) & 0xFFu;
        uint32_t tb = (tc >> 16) & 0xFFu;
        uint32_t ta = (tc >> 24) & 0xFFu;
        switch (g_d.tfx) {
            case 0: /* MODULATE */
                sr = (tr * sr) >> 7; if (sr > 255) sr = 255;
                sg = (tg * sg) >> 7; if (sg > 255) sg = 255;
                sb = (tb * sb) >> 7; if (sb > 255) sb = 255;
                if (g_d.tcc) { sa = (ta * sa) >> 7; if (sa > 255) sa = 255; }
                break;
            case 1: /* DECAL */
                sr = tr; sg = tg; sb = tb;
                if (g_d.tcc) sa = ta;
                break;
            default: { /* HIGHLIGHT / HIGHLIGHT2 */
                uint32_t af = sa;
                sr = ((tr * sr) >> 7) + af; if (sr > 255) sr = 255;
                sg = ((tg * sg) >> 7) + af; if (sg > 255) sg = 255;
                sb = ((tb * sb) >> 7) + af; if (sb > 255) sb = 255;
                if (g_d.tcc) { sa = (g_d.tfx == 2u) ? ta + af : ta; if (sa > 255) sa = 255; }
                break;
            }
        }
    }

    if (g_d.fge) { /* C = (F * C + (255 - F) * FOGCOL) >> 8 */
        uint32_t f = fog & 0xFFu, nf = 255u - f;
        sr = (f * sr + nf * (g_fogcol & 0xFFu)) >> 8;
        sg = (f * sg + nf * ((g_fogcol >> 8) & 0xFFu)) >> 8;
        sb = (f * sb + nf * ((g_fogcol >> 16) & 0xFFu)) >> 8;
    }

    int write_fb = 1, write_z = 1, rgb_only = 0;
    if (g_d.ate) {
        uint32_t aref = g_d.aref;
        int apass = 1;
        switch (g_d.atst) {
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
            switch (g_d.afail) {
                case 0: return;                          /* KEEP */
                case 1: write_z = 0; break;              /* FB_ONLY */
                case 2: write_fb = 0; break;             /* ZB_ONLY */
                default: write_z = 0; rgb_only = 1; break; /* RGB_ONLY */
            }
        }
    }

    if (write_z && g_d.zwrite) {
        if (!have_zoff) z_off = gs_z_addr(x, y);
        gs_z_write(z_off, z);
    }
    if (!write_fb || g_d.fb_off || !fb_in) return;
    if (!have_dst) fb_off = gs_fb_addr(x, y);

    /* Alpha blending (PRIM/PRMODE ABE); PABE limits it to pixels with As MSB set */
    if (g_d.abe && !(g_d.pabe && sa < 0x80u)) {
        if (!have_dst) dst = gs_fb_read(fb_off);
        uint32_t dr = dst & 0xFFu, dg = (dst >> 8) & 0xFFu, db = (dst >> 16) & 0xFFu;
        uint32_t a_sel = g_d.asel, b_sel = g_d.bsel, c_sel = g_d.csel, d_sel = g_d.dsel;
        int32_t ar = (a_sel == 0) ? (int32_t)sr : (a_sel == 1) ? (int32_t)dr : 0;
        int32_t ag = (a_sel == 0) ? (int32_t)sg : (a_sel == 1) ? (int32_t)dg : 0;
        int32_t ab = (a_sel == 0) ? (int32_t)sb : (a_sel == 1) ? (int32_t)db : 0;
        int32_t br = (b_sel == 0) ? (int32_t)sr : (b_sel == 1) ? (int32_t)dr : 0;
        int32_t bg = (b_sel == 0) ? (int32_t)sg : (b_sel == 1) ? (int32_t)dg : 0;
        int32_t bb = (b_sel == 0) ? (int32_t)sb : (b_sel == 1) ? (int32_t)db : 0;
        int32_t cf = (c_sel == 0) ? (int32_t)sa : (c_sel == 1) ? (int32_t)((dst >> 24) & 0xFFu) : (int32_t)g_d.fix;
        int32_t dr2 = (d_sel == 0) ? (int32_t)sr : (d_sel == 1) ? (int32_t)dr : 0;
        int32_t dg2 = (d_sel == 0) ? (int32_t)sg : (d_sel == 1) ? (int32_t)dg : 0;
        int32_t db2 = (d_sel == 0) ? (int32_t)sb : (d_sel == 1) ? (int32_t)db : 0;
        int32_t rr = ((ar - br) * cf >> 7) + dr2;
        int32_t rg = ((ag - bg) * cf >> 7) + dg2;
        int32_t rb = ((ab - bb) * cf >> 7) + db2;
        if (g_d.colclamp) {
            sr = (rr < 0) ? 0u : (rr > 255) ? 255u : (uint32_t)rr;
            sg = (rg < 0) ? 0u : (rg > 255) ? 255u : (uint32_t)rg;
            sb = (rb < 0) ? 0u : (rb > 255) ? 255u : (uint32_t)rb;
        } else {
            sr = (uint32_t)rr & 0xFFu; sg = (uint32_t)rg & 0xFFu; sb = (uint32_t)rb & 0xFFu;
        }
    }

    if (g_d.dither) { /* DTHE: add DIMX[y&3][x&3] before the colour is truncated to 5 bits */
        int32_t dm = g_dimx[y & 3][x & 3];
        int32_t r = (int32_t)sr + dm, g = (int32_t)sg + dm, b = (int32_t)sb + dm;
        if (g_d.colclamp) {
            sr = r < 0 ? 0u : r > 255 ? 255u : (uint32_t)r;
            sg = g < 0 ? 0u : g > 255 ? 255u : (uint32_t)g;
            sb = b < 0 ? 0u : b > 255 ? 255u : (uint32_t)b;
        } else {
            sr = (uint32_t)r & 0xFFu; sg = (uint32_t)g & 0xFFu; sb = (uint32_t)b & 0xFFu;
        }
    }
    /* The frame buffer keeps the raw 8-bit GS alpha (0x80 = 1.0); it is not rescaled. */
    uint32_t out = sr | (sg << 8) | (sb << 16) | ((sa & 0xFFu) << 24);
    if (g_d.fba) out |= 0x80000000u;
    gs_fb_write(fb_off, out, rgb_only);
}

/* Texel-space coordinates of a vertex (UV: already texels; STQ: s/q * tw) */
static inline void gs_vtx_tex(const GsVtx *v, float q, float *u, float *t) {
    if (g_d.use_uv) { *u = v->u; *t = v->v; return; }
    float iq = (q != 0.0f) ? 1.0f / q : 1.0f;
    *u = v->s * iq * (float)g_d.tw;
    *t = v->t * iq * (float)g_d.th;
}

static void gs_draw_sprite(GsVtx v0, GsVtx v1) {
    /* Pixel (x, y) is sampled at (x*16, y*16) in 12.4 space: covered when X0 <= x*16 < X1. */
    int32_t X0 = v0.x < v1.x ? v0.x : v1.x;
    int32_t X1 = v0.x > v1.x ? v0.x : v1.x;
    int32_t Y0 = v0.y < v1.y ? v0.y : v1.y;
    int32_t Y1 = v0.y > v1.y ? v0.y : v1.y;
    int32_t x0 = (X0 + 15) >> 4, x1 = (X1 + 15) >> 4;
    int32_t y0 = (Y0 + 15) >> 4, y1 = (Y1 + 15) >> 4;
    if (x1 == x0 || y1 == y0) return;

    const GsCtx *c = g_cx;
    int cx0 = x0 < c->sc_x0 ? c->sc_x0 : x0;
    int cx1 = x1 > c->sc_x1 + 1 ? c->sc_x1 + 1 : x1;
    int cy0 = y0 < c->sc_y0 ? c->sc_y0 : y0;
    int cy1 = y1 > c->sc_y1 + 1 ? c->sc_y1 + 1 : y1;

    uint32_t ep  = gs_eff_prim();
    int textured = (int)((ep >> 4) & 1u);
    int use_uv   = (int)((ep >> 8) & 1u);
    gs_stat_prim(textured);

    /* Native Hardware GPU Draw-List Emission (1920x1080 wgpu DX12/Vulkan) */
    if (g_gpu_mode) {
        if (c->fbp == 0x8Cu) g_gpu_seen_8c = 1;
        /* Skip EAGL's 20-strip back-buffer clear on fbp=0x8C (0x8C->0x0 blit publishes once per frame cleanly!) */
        if (c->fbp == 0x8Cu && !textured && (v1.rgba & 0x00FFFFFFu) == 0u &&
            (x1 - x0) == 32 && (y1 - y0) >= 440) {
            g_draw_prims++;
            return;
        }
        /* Skip EAGL's 20-strip 640x448 copy blit (tbp=0x1180 = 0x8C*32 -> fbp=0x0) */
        if (c->fbp == 0u && textured && c->tbp == 0x1180u) {
            g_draw_prims++;
            return;
        }
        /* Only emit draws targeting the active main render target (0x8C, or 0x0 during early boot) */
        if ((c->fbp == 0x8Cu || (!g_gpu_seen_8c && c->fbp == 0u)) && c->fbmsk != 0xFFFFFFFFu) {
            float tw = (float)(c->tw ? c->tw : 1u);
            float th = (float)(c->th ? c->th : 1u);
            float u0 = use_uv ? (v0.u / tw) : v0.s;
            float v0t = use_uv ? (v0.v / th) : v0.t;
            float u1 = use_uv ? (v1.u / tw) : v1.s;
            float v1t = use_uv ? (v1.v / th) : v1.t;
            float zf = (float)(v1.z & 0xFFFFFFu) / 16777215.0f;
            float fx0 = (float)v0.x * 0.0625f, fy0 = (float)v0.y * 0.0625f;
            float fx1 = (float)v1.x * 0.0625f, fy1 = (float)v1.y * 0.0625f;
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

    gs_setup_draw(ep);
    /* Sprites interpolate texture coordinates linearly; STQ sprites divide by the Q of the 2nd vertex. */
    float tu0 = 0, tv0 = 0, tu1 = 0, tv1 = 0;
    if (textured) {
        gs_vtx_tex(&v0, v1.q, &tu0, &tv0);
        gs_vtx_tex(&v1, v1.q, &tu1, &tv1);
    }
    float du = (tu1 - tu0) / (float)(v1.x - v0.x) * 16.0f;
    float dv = (tv1 - tv0) / (float)(v1.y - v0.y) * 16.0f;
    float ox = (float)v0.x * 0.0625f, oy = (float)v0.y * 0.0625f;

    for (int32_t y = cy0; y < cy1; y++) {
        float tv = tv0 + dv * ((float)y - oy);
        for (int32_t x = cx0; x < cx1; x++) {
            float tu = tu0 + du * ((float)x - ox);
            gs_pixel(x, y, v1.z, v1.rgba, tu, tv, v1.f);
        }
    }
    g_draw_prims++;
}

static inline int64_t edge_fn(int32_t ax, int32_t ay, int32_t bx, int32_t by, int32_t px, int32_t py) {
    return (int64_t)(px - ax) * (int64_t)(by - ay) - (int64_t)(py - ay) * (int64_t)(bx - ax);
}

/* Triangle in 12.4 space; pixel (x, y) sampled at (x*16, y*16); top-left fill rule. */
static void gs_draw_tri(GsVtx v0, GsVtx v1, GsVtx v2) {
    int64_t area = edge_fn(v0.x, v0.y, v1.x, v1.y, v2.x, v2.y);
    if (area == 0) {
        g_stat_tri0++;
        if (g_stat_tri0 < 3 && g_stats_on > 0)
            printf("[GS-TRI0] (%d,%d) (%d,%d) (%d,%d)\n", v0.x, v0.y, v1.x, v1.y, v2.x, v2.y);
        return;
    }
    GsVtx vlast = v2; /* flat shading takes the colour of the last vertex */
    if (area < 0) { GsVtx tmp = v1; v1 = v2; v2 = tmp; area = -area; }

    const GsCtx *c = g_cx;
    int32_t mnx = v0.x < v1.x ? (v0.x < v2.x ? v0.x : v2.x) : (v1.x < v2.x ? v1.x : v2.x);
    int32_t mxx = v0.x > v1.x ? (v0.x > v2.x ? v0.x : v2.x) : (v1.x > v2.x ? v1.x : v2.x);
    int32_t mny = v0.y < v1.y ? (v0.y < v2.y ? v0.y : v2.y) : (v1.y < v2.y ? v1.y : v2.y);
    int32_t mxy = v0.y > v1.y ? (v0.y > v2.y ? v0.y : v2.y) : (v1.y > v2.y ? v1.y : v2.y);
    int32_t minx = (mnx + 15) >> 4, maxx = mxx >> 4;
    int32_t miny = (mny + 15) >> 4, maxy = mxy >> 4;
    if (minx < c->sc_x0) minx = c->sc_x0;
    if (maxx > c->sc_x1) maxx = c->sc_x1;
    if (miny < c->sc_y0) miny = c->sc_y0;
    if (maxy > c->sc_y1) maxy = c->sc_y1;

    uint32_t ep  = gs_eff_prim();
    int textured = (int)((ep >> 4) & 1u);
    int use_uv   = (int)((ep >> 8) & 1u);
    int gouraud  = (int)((ep >> 3) & 1u);
    gs_stat_prim(textured);

    if (g_gpu_mode) {
        if (c->fbp == 0x8Cu) g_gpu_seen_8c = 1;
        if ((c->fbp == 0x8Cu || (!g_gpu_seen_8c && c->fbp == 0u)) && c->fbmsk != 0xFFFFFFFFu) {
            float tw = (float)(c->tw ? c->tw : 1u);
            float th = (float)(c->th ? c->th : 1u);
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
                tv[k].x = (float)vs[k].x * 0.0625f;
                tv[k].y = (float)vs[k].y * 0.0625f;
                tv[k].z = (float)(vs[k].z & 0xFFFFFFu) / 16777215.0f;
                tv[k].u = u;
                tv[k].v = v;
                tv[k].rgba = gouraud ? vs[k].rgba : vlast.rgba;
            }
            gs_gpu_push_verts(tv, 3, ep, 1);
        }
        g_draw_prims++;
        return;
    }
    if (minx > maxx || miny > maxy) { g_draw_prims++; return; }

    gs_setup_draw(ep);
    float inv_area = 1.0f / (float)area;
    double inv_area_d = 1.0 / (double)area;
    int zflat = (v0.z == v1.z && v1.z == v2.z);
    int fge = g_d.fge;

    /* Edge e (a -> b): w = (px - ax)*(by - ay) - (py - ay)*(bx - ax), linear in the pixel x:
     * w = A*x + C(y) with A = 16*(by - ay). Pixels with w + bias >= 0 are inside; bias = -1 on
     * edges that are neither top nor left so shared edges are drawn exactly once. Solve per row
     * for the covered span instead of testing every pixel of the bounding box. */
    const int32_t ex[3][4] = {
        { v1.x, v1.y, v2.x, v2.y }, { v2.x, v2.y, v0.x, v0.y }, { v0.x, v0.y, v1.x, v1.y }
    };
    int64_t bias[3], Ax[3];
    for (int e = 0; e < 3; e++) {
        int32_t dy = ex[e][3] - ex[e][1], dx = ex[e][2] - ex[e][0];
        int top_left = (dy > 0) || (dy == 0 && dx < 0);
        bias[e] = top_left ? 0 : -1;
        Ax[e] = 16 * (int64_t)dy;
    }
    for (int32_t y = miny; y <= maxy; y++) {
        int64_t xl = minx, xr = maxx;
        int64_t py = (int64_t)y * 16;
        for (int e = 0; e < 3 && xl <= xr; e++) {
            int64_t ax = ex[e][0], ay = ex[e][1], bx = ex[e][2], by = ex[e][3];
            int64_t A = Ax[e];
            int64_t C = -ax * (by - ay) - (py - ay) * (bx - ax) + bias[e];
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
        if (xl > xr) continue;
        int64_t w0 = edge_fn(v1.x, v1.y, v2.x, v2.y, (int32_t)xl * 16, y * 16);
        int64_t w1 = edge_fn(v2.x, v2.y, v0.x, v0.y, (int32_t)xl * 16, y * 16);
        int64_t w2 = edge_fn(v0.x, v0.y, v1.x, v1.y, (int32_t)xl * 16, y * 16);
        for (int32_t x = (int32_t)xl; x <= (int32_t)xr; x++, w0 += Ax[0], w1 += Ax[1], w2 += Ax[2]) {
            if (w0 + bias[0] < 0 || w1 + bias[1] < 0 || w2 + bias[2] < 0) continue;

            float b0 = (float)w0 * inv_area;
            float b1 = (float)w1 * inv_area;
            float b2 = (float)w2 * inv_area;
            /* Rounded so a constant-depth primitive keeps its exact Z (2D overlays drawn with
             * ZTST=GEQUAL against an equal depth must pass). */
            uint32_t z = v0.z;
            if (!zflat) {
                double zd = ((double)w0 * (double)v0.z + (double)w1 * (double)v1.z +
                             (double)w2 * (double)v2.z) * inv_area_d + 0.5;
                z = (zd >= 4294967295.0) ? 0xFFFFFFFFu : (zd <= 0.0) ? 0u : (uint32_t)zd;
            }

            uint32_t col = vlast.rgba;
            if (gouraud) {
                uint32_t r = (uint32_t)(b0*(v0.rgba&0xFFu) + b1*(v1.rgba&0xFFu) + b2*(v2.rgba&0xFFu));
                uint32_t g = (uint32_t)(b0*((v0.rgba>>8)&0xFFu) + b1*((v1.rgba>>8)&0xFFu) + b2*((v2.rgba>>8)&0xFFu));
                uint32_t b = (uint32_t)(b0*((v0.rgba>>16)&0xFFu) + b1*((v1.rgba>>16)&0xFFu) + b2*((v2.rgba>>16)&0xFFu));
                uint32_t a = (uint32_t)(b0*((v0.rgba>>24)&0xFFu) + b1*((v1.rgba>>24)&0xFFu) + b2*((v2.rgba>>24)&0xFFu));
                col = (r & 0xFFu) | ((g & 0xFFu) << 8) | ((b & 0xFFu) << 16) | ((a & 0xFFu) << 24);
            }
            uint32_t fog = 0xFFu;
            if (fge) fog = (uint32_t)(b0 * (float)v0.f + b1 * (float)v1.f + b2 * (float)v2.f) & 0xFFu;

            float tu = 0.0f, tv = 0.0f;
            if (textured) {
                if (use_uv) {
                    tu = b0 * v0.u + b1 * v1.u + b2 * v2.u;
                    tv = b0 * v0.v + b1 * v1.v + b2 * v2.v;
                } else {
                    float q = b0 * v0.q + b1 * v1.q + b2 * v2.q;
                    float inv_q = (q != 0.0f) ? (1.0f / q) : 1.0f;
                    tu = (b0 * v0.s + b1 * v1.s + b2 * v2.s) * inv_q * (float)g_d.tw;
                    tv = (b0 * v0.t + b1 * v1.t + b2 * v2.t) * inv_q * (float)g_d.th;
                }
            }
            gs_pixel(x, y, z, col, tu, tv, fog);
        }
    }
    g_draw_prims++;
}

static inline int gs_in_scissor(int32_t x, int32_t y) {
    const GsCtx *c = g_cx;
    return x >= c->sc_x0 && x <= c->sc_x1 && y >= c->sc_y0 && y <= c->sc_y1;
}

static void gs_draw_point(GsVtx v) {
    uint32_t ep = gs_eff_prim();
    gs_stat_prim((int)((ep >> 4) & 1u));
    g_draw_prims++;
    int32_t px = (v.x + 8) >> 4, py = (v.y + 8) >> 4;
    if (g_gpu_mode || !gs_in_scissor(px, py)) return;
    gs_setup_draw(ep);
    float tu = 0, tv = 0;
    if (g_d.textured) gs_vtx_tex(&v, v.q, &tu, &tv);
    gs_pixel(px, py, v.z, v.rgba, tu, tv, v.f);
}

/* DDA line, last pixel excluded; attributes interpolated linearly (perspective-correct STQ). */
static void gs_draw_line(GsVtx v0, GsVtx v1) {
    uint32_t ep = gs_eff_prim();
    gs_stat_prim((int)((ep >> 4) & 1u));
    g_draw_prims++;
    if (g_gpu_mode) return;
    int32_t lx0 = (v0.x + 8) >> 4, ly0 = (v0.y + 8) >> 4;
    int32_t dx = ((v1.x + 8) >> 4) - lx0, dy = ((v1.y + 8) >> 4) - ly0;
    int32_t adx = dx < 0 ? -dx : dx, ady = dy < 0 ? -dy : dy;
    int32_t n = adx > ady ? adx : ady;
    if (n == 0) return;
    gs_setup_draw(ep);
    float inv_n = 1.0f / (float)n;
    g_stat_line_it += (uint64_t)n;
    for (int32_t i = 0; i < n; i++) {
        float t = (float)i * inv_n, t0 = 1.0f - t;
        int32_t x = lx0 + (int32_t)lrintf((float)dx * t);
        int32_t y = ly0 + (int32_t)lrintf((float)dy * t);
        if (!gs_in_scissor(x, y)) continue;
        uint32_t z = (uint32_t)((double)v0.z + ((double)v1.z - (double)v0.z) * (double)t);
        uint32_t col = v1.rgba;
        if (g_d.gouraud) {
            col = 0;
            for (int sh = 0; sh < 32; sh += 8) {
                uint32_t ch = (uint32_t)(t0 * (float)((v0.rgba >> sh) & 0xFFu) + t * (float)((v1.rgba >> sh) & 0xFFu));
                col |= (ch & 0xFFu) << sh;
            }
        }
        uint32_t fog = (uint32_t)(t0 * (float)v0.f + t * (float)v1.f) & 0xFFu;
        float tu = 0, tv = 0;
        if (g_d.textured) {
            if (g_d.use_uv) {
                tu = t0 * v0.u + t * v1.u;
                tv = t0 * v0.v + t * v1.v;
            } else {
                float q = t0 * v0.q + t * v1.q;
                float iq = (q != 0.0f) ? 1.0f / q : 1.0f;
                tu = (t0 * v0.s + t * v1.s) * iq * (float)g_d.tw;
                tv = (t0 * v0.t + t * v1.t) * iq * (float)g_d.th;
            }
        }
        gs_pixel(x, y, z, col, tu, tv, fog);
    }
}

static void gs_kick_vertex(int32_t x16, int32_t y16, uint32_t z, int draw) {
    gs_select_ctx();
    GsVtx v;
    v.x = x16 - g_cx->xyoff_x;
    v.y = y16 - g_cx->xyoff_y;
    v.z = z;
    v.rgba = g_rgba;
    v.u = g_uv_u; v.v = g_uv_v;
    v.s = g_st_s; v.t = g_st_t; v.q = g_st_q;
    v.f = g_fog;

    uint32_t ptype = g_prim & 7u;
    if (g_vq_len < 3) g_vq[g_vq_len++] = v;
    else { g_vq[0] = g_vq[1]; g_vq[1] = g_vq[2]; g_vq[2] = v; }

    if (ptype == 0) { /* POINT */
        if (draw) gs_draw_point(g_vq[0]);
        g_vq_len = 0;
    } else if (ptype == 1 && g_vq_len >= 2) { /* LINE */
        if (draw) gs_draw_line(g_vq[0], g_vq[1]);
        g_vq_len = 0;
    } else if (ptype == 2 && g_vq_len >= 2) { /* LINESTRIP */
        if (draw) gs_draw_line(g_vq[0], g_vq[1]);
        g_vq[0] = g_vq[1]; g_vq_len = 1;
    } else if (ptype == 6 && g_vq_len >= 2) { /* SPRITE */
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
    } else if (ptype == 7) { /* reserved */
        g_vq_len = 0;
    }
}

static void gs_write_tex0(GsCtx *c, uint64_t val, int is_tex2) {
    if (!is_tex2) {
        c->tbp  = (uint32_t)(val & 0x3FFFu);
        c->tbw  = (uint32_t)((val >> 14) & 0x3Fu);
        c->tw   = 1u << ((val >> 26) & 0xFu);
        c->th   = 1u << ((val >> 30) & 0xFu);
        c->tcc  = (uint32_t)((val >> 34) & 1u);
        c->tfx  = (uint32_t)((val >> 35) & 3u);
    }
    c->tpsm = (uint32_t)((val >> 20) & 0x3Fu);
    c->cbp  = (uint32_t)((val >> 37) & 0x3FFFu);
    c->cpsm = (uint32_t)((val >> 51) & 0xFu);
    c->csm  = (uint32_t)((val >> 55) & 1u);
    c->csa  = (uint32_t)((val >> 56) & 0x1Fu);
    gs_clut_load(c->tpsm, c->cbp, c->cpsm, c->csm, c->csa, (uint32_t)((val >> 61) & 7u));
}

/* TRXDIR=2: local->local transfer (source/dest PSM may differ; pixels converted by raw value).
 * Copied through a temporary so overlapping rectangles behave like the TRXPOS DIR ordering intends. */
static void gs_local_copy(void) {
    uint32_t w = g_rrw, h = g_rrh;
    if (w == 0 || h == 0) return;
    uint32_t *tmp = (uint32_t *)malloc((size_t)w * h * 4u);
    if (!tmp) return;
    for (uint32_t y = 0; y < h; y++)
        for (uint32_t x = 0; x < w; x++)
            tmp[y * w + x] = gs_px_read(g_spsm, g_sbp, g_sbw, g_ssax + x, g_ssay + y);
    for (uint32_t y = 0; y < h; y++)
        for (uint32_t x = 0; x < w; x++)
            gs_px_write(g_dpsm, g_dbp, g_dbw, g_dsax + x, g_dsay + y, tmp[y * w + x]);
    free(tmp);
    g_vram_gen++;
    { static int s_n = 0; if (s_n < 8) { s_n++; printf("[GS] local->local sbp=0x%X sbw=%u spsm=0x%X (%u,%u) -> dbp=0x%X dbw=%u dpsm=0x%X (%u,%u) %ux%u\n",
        g_sbp, g_sbw, g_spsm, g_ssax, g_ssay, g_dbp, g_dbw, g_dpsm, g_dsax, g_dsay, w, h); } }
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
            g_fog = (uint32_t)((val >> 56) & 0xFFu);
            gs_kick_vertex((int32_t)(val & 0xFFFFu), (int32_t)((val >> 16) & 0xFFFFu), (uint32_t)((val >> 32) & 0xFFFFFFu), 1);
            break;
        case 0x05: /* XYZ2 */
            gs_kick_vertex((int32_t)(val & 0xFFFFu), (int32_t)((val >> 16) & 0xFFFFu), (uint32_t)(val >> 32), 1);
            break;
        case 0x06: /* TEX0_1 */
        case 0x07: /* TEX0_2 */
            gs_write_tex0(&g_ctxs[reg - 0x06], val, 0);
            break;
        case 0x08: /* CLAMP_1 */
        case 0x09: { /* CLAMP_2 */
            GsCtx *c = &g_ctxs[reg - 0x08];
            c->wms  = (uint32_t)(val & 3u);
            c->wmt  = (uint32_t)((val >> 2) & 3u);
            c->minu = (uint32_t)((val >> 4) & 0x3FFu);
            c->maxu = (uint32_t)((val >> 14) & 0x3FFu);
            c->minv = (uint32_t)((val >> 24) & 0x3FFu);
            c->maxv = (uint32_t)((val >> 34) & 0x3FFu);
            break;
        }
        case 0x0A: /* FOG */
            g_fog = (uint32_t)((val >> 56) & 0xFFu);
            break;
        case 0x0C: /* XYZF3 (no kick) */
            g_fog = (uint32_t)((val >> 56) & 0xFFu);
            gs_kick_vertex((int32_t)(val & 0xFFFFu), (int32_t)((val >> 16) & 0xFFFFu), (uint32_t)((val >> 32) & 0xFFFFFFu), 0);
            break;
        case 0x0D: /* XYZ3 (no kick) */
            gs_kick_vertex((int32_t)(val & 0xFFFFu), (int32_t)((val >> 16) & 0xFFFFu), (uint32_t)(val >> 32), 0);
            break;
        case 0x14: /* TEX1_1 */
        case 0x15: /* TEX1_2 */
            g_ctxs[reg - 0x14].tex1 = val;
            break;
        case 0x16: /* TEX2_1 */
        case 0x17: /* TEX2_2 */
            gs_write_tex0(&g_ctxs[reg - 0x16], val, 1);
            break;
        case 0x18: /* XYOFFSET_1 */
        case 0x19: /* XYOFFSET_2 */
            g_ctxs[reg - 0x18].xyoff_x = (int32_t)(val & 0xFFFFu);
            g_ctxs[reg - 0x18].xyoff_y = (int32_t)((val >> 32) & 0xFFFFu);
            break;
        case 0x1A: /* PRMODECONT */
            g_prmodecont = (uint32_t)(val & 1u);
            break;
        case 0x1B: /* PRMODE */
            g_prmode = (uint32_t)(val & 0x7FFu);
            break;
        case 0x1C: /* TEXCLUT */
            g_clut_cbw = (uint32_t)(val & 0x3Fu);
            g_clut_cou = (uint32_t)((val >> 6) & 0x3Fu);
            g_clut_cov = (uint32_t)((val >> 12) & 0x3FFu);
            break;
        case 0x44: /* DIMX: 16 signed 3-bit entries, row-major, 4 bits apart */
            for (int i = 0; i < 16; i++) {
                int v = (int)((val >> (i * 4)) & 7u);
                g_dimx[i >> 2][i & 3] = (int8_t)(v >= 4 ? v - 8 : v);
            }
            break;
        case 0x45: /* DTHE */
            g_dthe = (uint32_t)(val & 1u);
            break;
        case 0x22: /* SCANMSK */
            g_scanmsk = (uint32_t)(val & 3u);
            break;
        case 0x3B: /* TEXA */
            g_ta0 = (uint32_t)(val & 0xFFu);
            g_aem = (uint32_t)((val >> 15) & 1u);
            g_ta1 = (uint32_t)((val >> 32) & 0xFFu);
            break;
        case 0x3D: /* FOGCOL */
            g_fogcol = (uint32_t)(val & 0xFFFFFFu);
            break;
        case 0x40: /* SCISSOR_1 */
        case 0x41: { /* SCISSOR_2 */
            GsCtx *c = &g_ctxs[reg - 0x40];
            c->sc_x0 = (int32_t)(val & 0x7FFu);
            c->sc_x1 = (int32_t)((val >> 16) & 0x7FFu);
            c->sc_y0 = (int32_t)((val >> 32) & 0x7FFu);
            c->sc_y1 = (int32_t)((val >> 48) & 0x7FFu);
            break;
        }
        case 0x42: /* ALPHA_1 */
        case 0x43: /* ALPHA_2 */
            g_ctxs[reg - 0x42].alpha = val;
            break;
        case 0x46: /* COLCLAMP */
            g_colclamp = (uint32_t)(val & 1u);
            break;
        case 0x47: /* TEST_1 */
        case 0x48: /* TEST_2 */
            g_ctxs[reg - 0x47].test = val;
            break;
        case 0x49: /* PABE */
            g_pabe = (uint32_t)(val & 1u);
            break;
        case 0x4A: /* FBA_1 */
        case 0x4B: /* FBA_2 */
            g_ctxs[reg - 0x4A].fba = (uint32_t)(val & 1u);
            break;
        case 0x4C: /* FRAME_1 */
        case 0x4D: { /* FRAME_2 */
            GsCtx *c = &g_ctxs[reg - 0x4C];
            c->fbp   = (uint32_t)(val & 0x1FFu);
            c->fbw   = (uint32_t)((val >> 16) & 0x3Fu);
            c->fpsm  = (uint32_t)((val >> 24) & 0x3Fu);
            c->fbmsk = (uint32_t)(val >> 32);
            break;
        }
        case 0x4E: /* ZBUF_1 */
        case 0x4F: { /* ZBUF_2 */
            GsCtx *c = &g_ctxs[reg - 0x4E];
            c->zmsk = (uint32_t)((val >> 32) & 1u);
            c->zbp  = (uint32_t)(val & 0x1FFu);
            c->zpsm = (uint32_t)((val >> 24) & 0xFu) | 0x30u;
            break;
        }
        case 0x50: /* BITBLTBUF */
            g_sbp  = (uint32_t)(val & 0x3FFFu);
            g_sbw  = (uint32_t)((val >> 16) & 0x3Fu);
            g_spsm = (uint32_t)((val >> 24) & 0x3Fu);
            g_dbp  = (uint32_t)((val >> 32) & 0x3FFFu);
            g_dbw  = (uint32_t)((val >> 48) & 0x3Fu);
            g_dpsm = (uint32_t)((val >> 56) & 0x3Fu);
            break;
        case 0x51: /* TRXPOS */
            g_ssax = (uint32_t)(val & 0x7FFu);
            g_ssay = (uint32_t)((val >> 16) & 0x7FFu);
            g_dsax = (uint32_t)((val >> 32) & 0x7FFu);
            g_dsay = (uint32_t)((val >> 48) & 0x7FFu);
            break;
        case 0x52: /* TRXREG */
            g_rrw = (uint32_t)(val & 0xFFFu);
            g_rrh = (uint32_t)((val >> 32) & 0xFFFu);
            break;
        case 0x53: /* TRXDIR */
            if ((val & 3u) == 0) {
                if (gs_watch_page() != 0xFFFFFFFFu) {
                    uint32_t wp = gs_watch_page();
                    uint32_t ph = (g_dpsm == 0x14u) ? 128u : (g_dpsm == 0x13u || g_dpsm == 2u || g_dpsm == 10u) ? 64u : 32u;
                    uint32_t pw = (g_dpsm == 0x14u || g_dpsm == 0x13u) ? 128u : 64u;
                    uint32_t bwp = (pw == 128u) ? ((g_dbw + 1u) >> 1) : g_dbw; if (!bwp) bwp = 1u;
                    uint32_t p0 = g_dbp / 32u + (g_dsay / ph) * bwp;
                    uint32_t p1 = g_dbp / 32u + ((g_dsay + g_rrh + ph - 1u) / ph) * bwp + (g_dsax + g_rrw + pw - 1u) / pw;
                    if (wp >= p0 && wp < p1)
                        printf("[GS-WATCH] flip=%u upload dbp=0x%X dbw=%u dpsm=0x%X pos=%u,%u size=%ux%u\n",
                               g_flip_count, g_dbp, g_dbw, g_dpsm, g_dsax, g_dsay, g_rrw, g_rrh);
                }
                g_trx_x = 0; g_trx_y = 0;
                g_trx24_len = 0;
                g_trx_active = 1;
                g_vram_gen++;
            } else if ((val & 3u) == 2u) {
                gs_local_copy();
                g_trx_active = 0;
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
static uint32_t gs_gif_feed_timed(const uint8_t *data, uint32_t qwc, int stop_at_eop) {
    if (g_stats_on > 0) {
        LARGE_INTEGER a, b;
        ULONG64 ca = 0, cb = 0;
        QueryPerformanceCounter(&a);
        QueryThreadCycleTime(GetCurrentThread(), &ca);
        uint32_t n = gs_gif_feed_inner(data, qwc, stop_at_eop);
        QueryThreadCycleTime(GetCurrentThread(), &cb);
        QueryPerformanceCounter(&b);
        g_stat_raster_ticks += (uint64_t)(b.QuadPart - a.QuadPart);
        g_stat_raster_cyc += (uint64_t)(cb - ca);
        return n;
    }
    return gs_gif_feed_inner(data, qwc, stop_at_eop);
}

/* PATH2/PATH3 stream: may hold several packets back to back. */
/* gs_gif_feed / gs_gif_feed_packet / gs_priv_wr64 (gs/gs_async.c) queue to the GS worker thread
 * or call these directly (MOH_GS_ASYNC=0). */
void gs_gif_feed_sync(const uint8_t *data, uint32_t qwc) { gs_gif_feed_timed(data, qwc, 0); }

/* PATH1 (VU1 XGKICK): exactly one packet, ending at the first tag with EOP=1. Whatever follows
 * in VU memory is unrelated data and must not be parsed. Returns qwords consumed. */
uint32_t gs_gif_feed_packet_sync(const uint8_t *data, uint32_t max_qwc) { return gs_gif_feed_timed(data, max_qwc, 1); }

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
                    } else if (reg == 0x04) { /* XYZF2 packed: Z bits 68..91, F bits 100..107 */
                        int32_t x = (int32_t)(qlo & 0xFFFFu);
                        int32_t y = (int32_t)((qlo >> 32) & 0xFFFFu);
                        uint32_t z = (uint32_t)((qhi >> 4) & 0xFFFFFFu);
                        int adc = (int)((qhi >> 47) & 1u);
                        g_fog = (uint32_t)((qhi >> 36) & 0xFFu);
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
                        g_fog = (uint32_t)((qhi >> 36) & 0xFFu);
                        gs_kick_vertex(x, y, z, 0);
                    } else if (reg == 0x0D) { /* XYZ3 packed (no kick): Z is bits 64..95 */
                        int32_t x = (int32_t)(qlo & 0xFFFFu);
                        int32_t y = (int32_t)((qlo >> 32) & 0xFFFFu);
                        uint32_t z = (uint32_t)(qhi & 0xFFFFFFFFu);
                        gs_kick_vertex(x, y, z, 0);
                    } else if (reg == 0x0A) { /* FOG packed: bits 100..107 */
                        g_fog = (uint32_t)((qhi >> 36) & 0xFFu);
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

/* GIF DMA (PATH3). Chain mode follows the tag list; with CHCR.TIE set the transfer stops after a
 * tag whose IRQ bit is set (the game restarts the channel later from TADR, which is how EAGL
 * interleaves PATH3 texture uploads with the VIF1/PATH2 draw stream). Returns the new CHCR:
 * STR=0, upper 16 bits = last tag (bit 31 = its IRQ flag). *tadr_io is advanced past the last tag. */
static int g_gif_chain_stopped = 0; /* previous chain transfer stopped at an IRQ tag */
uint32_t gs_gif_dma_kick(EEContext *ctx, uint32_t chcr, uint32_t madr, uint32_t qwc, uint32_t *tadr_io) {
    /* The kick counter paces the --script "frames" command: count a chain resumed after an
     * IRQ-tag stop as part of the same transfer, not as a new kick. */
    if (!g_gif_chain_stopped) g_gif_kicks++;
    g_gif_chain_stopped = 0;
    uint32_t mode = (chcr >> 2) & 3u;
    int tie = (int)((chcr >> 7) & 1u);
    if (mode == 0) { /* Normal mode */
        uint8_t *p = ee_ptr(ctx, madr);
        if (p && qwc > 0) gs_gif_feed(p, qwc);
        return (chcr & 0x0000FEFFu) | 0x70000000u;
    }
    /* Chain mode: flatten CNT/NEXT/REF/REFS/REFE/CALL/RET/END into one contiguous GIF stream */
    uint32_t total_qwc = 0;
    uint32_t cur_tadr = tadr_io ? *tadr_io : 0;
    uint32_t last_tag_hi = 0x70000000u;
    uint32_t call_stack[2] = { 0, 0 };
    int call_sp = 0;
    int guard = 0;
    while (guard++ < 65536) {
        uint8_t *tp = ee_ptr(ctx, cur_tadr);
        if (!tp) break;
        uint64_t tag;
        memcpy(&tag, tp, 8);
        uint32_t t_qwc  = (uint32_t)(tag & 0xFFFFu);
        uint32_t t_id   = (uint32_t)((tag >> 28) & 7u);
        uint32_t t_irq  = (uint32_t)((tag >> 31) & 1u);
        uint32_t t_addr = (uint32_t)((tag >> 32) & 0x7FFFFFF0u);
        last_tag_hi = (uint32_t)(tag & 0xFFFF0000u);
        int ended = 0;
        if (t_id == 0) { /* REFE */
            uint8_t *dp = ee_ptr(ctx, t_addr);
            if (dp && t_qwc) gif_stream_push(&total_qwc, dp, t_qwc);
            cur_tadr += 16u;
            ended = 1;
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
        } else if (t_id == 5) { /* CALL */
            if (t_qwc) gif_stream_push(&total_qwc, tp + 16, t_qwc);
            if (call_sp < 2) call_stack[call_sp++] = cur_tadr + 16u + t_qwc * 16u;
            cur_tadr = t_addr;
        } else if (t_id == 6) { /* RET */
            if (t_qwc) gif_stream_push(&total_qwc, tp + 16, t_qwc);
            if (call_sp > 0) cur_tadr = call_stack[--call_sp];
            else { cur_tadr += 16u + t_qwc * 16u; ended = 1; }
        } else { /* END */
            if (t_qwc) gif_stream_push(&total_qwc, tp + 16, t_qwc);
            cur_tadr += 16u + t_qwc * 16u;
            ended = 1;
        }
        if (ended) break;
        if (tie && t_irq) { g_gif_chain_stopped = 1; break; }
    }
    if (tadr_io) *tadr_io = cur_tadr;
    if (total_qwc > 0) {
        gs_gif_feed(g_gif_stream, total_qwc);
    }
    return (chcr & 0x0000FEFFu) | last_tag_hi;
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
    uint32_t fbp = g_dispfb2 ? (uint32_t)(g_dispfb2 & 0x1FFu) : g_ctxs[0].fbp;
    uint32_t fbw = g_dispfb2 ? (uint32_t)((g_dispfb2 >> 9) & 0x3Fu) : g_ctxs[0].fbw;
    uint32_t psm = g_dispfb2 ? (uint32_t)((g_dispfb2 >> 15) & 0x1Fu) : 0u;
    if (fbw == 0) fbw = 10;
    for (int y = 0; y < h; y++) {
        for (int x = 0; x < w; x++) {
            out_rgba[y * w + x] = gs_read_display_px(fbp, fbw, psm, x, y);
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
