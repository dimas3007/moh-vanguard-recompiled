#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <xmmintrin.h>
#include "gs.h"
#include "moh_clock.h"
#include "ee_mem.h"

/* PS2 Graphics Synthesizer (GS) HLE:
 * - 4 MB VRAM; colour and Z buffers both live in VRAM (FRAME/ZBUF PSM + swizzle)
 * - GIF DMA Normal & Chain + PACKED / REGLIST / IMAGE parser
 * - Two drawing contexts (PRIM.CTXT): FRAME, ZBUF, TEST, ALPHA, TEX0/1, CLAMP, XYOFFSET, SCISSOR, FBA
 * - Textures: PSMCT32/24/16/16S, PSMT8/4/8H/4HL/4HH (CLUT buffer with CLD/CSM/CSA), PSMZ*; TEXA
 * - Rasterizer: POINT, LINE, LINESTRIP, TRI, TRISTRIP, TRIFAN, SPRITE; fog, alpha/depth/dest-alpha test
 * Feeds the native Rust wgpu (DX12 / Vulkan) GPU presenter.
 */
static uint8_t  g_vram[GS_VRAM_SIZE + 64] __attribute__((aligned(64))); /* padding: 4-byte reads of the last bytes */
static uint32_t g_present_fb[640 * 448];
static SRWLOCK  g_present_lock = SRWLOCK_INIT;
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
static int      g_trx_out = 0;         /* local->host transfer in progress */
static uint64_t g_out_acc = 0;         /* pixel bits read from VRAM but not transferred yet */
static uint32_t g_out_n = 0;
static uint8_t  g_trx24_buf[3];
static int      g_trx24_len = 0;

/* The derived draw state (g_d, see gs_setup_draw) still describes the current registers: cleared by
 * every register write that is not per-vertex data, so the primitives of a strip share one setup. */
static int      g_d_valid = 0;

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
static void gs_barrier(void);
static void gs_flip_sync(void);
static void gs_upload_begin(void);
static void gs_display_readout(uint32_t fbp, uint32_t fbw, uint32_t psm);
static int  gs_clut_hazard(uint32_t cbp, uint32_t csm);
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


/* MOH_GS_RECORD=<file>: log every GIF stream fed to the GS and every privileged register write,
 * for tools/gsreplay.c (deterministic replay; bit-exactness test and benchmark of rasterizer
 * changes). Records: 'I' (gs_init), 'F' u32 qwc + data (gs_gif_feed), 'K' u32 qwc + data
 * (gs_gif_feed_packet, the qwords it consumed), 'P' u32 phys + u64 value (gs_priv_wr64).
 * MOH_GS_RECORD_MB caps the file size (default 4096). */
static FILE    *g_rec_f = NULL;
static int      g_rec_init = 0;
static uint64_t g_rec_bytes = 0, g_rec_cap = 0;
static FILE *gs_rec(void) {
    if (!g_rec_init) {
        g_rec_init = 1;
        const char *e = getenv("MOH_GS_RECORD");
        if (e && *e) {
            g_rec_f = fopen(e, "wb");
            if (g_rec_f) setvbuf(g_rec_f, NULL, _IOFBF, 1 << 22);
            const char *m = getenv("MOH_GS_RECORD_MB");
            g_rec_cap = (uint64_t)(m && *m ? strtoull(m, NULL, 10) : 4096ull) << 20;
        }
    }
    if (g_rec_f && g_rec_bytes > g_rec_cap) { fclose(g_rec_f); g_rec_f = NULL; }
    return g_rec_f;
}
static void gs_rec_feed(char type, const uint8_t *data, uint32_t qwc) {
    FILE *f = gs_rec();
    if (!f) return;
    fputc(type, f); fwrite(&qwc, 4, 1, f); fwrite(data, 16, qwc, f);
    g_rec_bytes += 5u + (uint64_t)qwc * 16u;
}
static void gs_rec_priv(uint32_t phys, uint64_t val) {
    FILE *f = gs_rec();
    if (!f) return;
    fputc('P', f); fwrite(&phys, 4, 1, f); fwrite(&val, 8, 1, f);
    g_rec_bytes += 13u;
    if (phys == 0x12000090u) fflush(f);
}

/* Recording from the middle of a run (script command "gsrecord <file> <flips>"): the log starts with
 * an 'S' record, the drawing state and VRAM as they are right after a displayed-frame flip. Both
 * functions below walk the same list of variables, so a log only fits gs.c versions with this list. */
#define GS_HAS_STATE_RECORD 1
static int gs_state_io(FILE *f, int load) {
    static uint32_t ctx;
    ctx = (uint32_t)(g_cx - g_ctxs);
#define GS_ST(v) { &(v), (uint32_t)sizeof(v) }
    const struct { void *p; uint32_t n; } st[] = {
        { g_vram, GS_VRAM_SIZE }, GS_ST(g_ctxs), GS_ST(ctx), GS_ST(g_colclamp), GS_ST(g_pabe), GS_ST(g_ta0), GS_ST(g_ta1),
        GS_ST(g_aem), GS_ST(g_fogcol), GS_ST(g_fog), GS_ST(g_clut_cbw), GS_ST(g_clut_cou), GS_ST(g_clut_cov),
        GS_ST(g_scanmsk), GS_ST(g_dthe), GS_ST(g_dimx), GS_ST(g_clut), GS_ST(g_clut_cbp0), GS_ST(g_clut_cbp1),
        GS_ST(g_dbp), GS_ST(g_dbw), GS_ST(g_dpsm), GS_ST(g_dsax), GS_ST(g_dsay), GS_ST(g_sbp), GS_ST(g_sbw),
        GS_ST(g_spsm), GS_ST(g_ssax), GS_ST(g_ssay), GS_ST(g_rrw), GS_ST(g_rrh), GS_ST(g_trx_x), GS_ST(g_trx_y),
        GS_ST(g_prim), GS_ST(g_prmode), GS_ST(g_prmodecont), GS_ST(g_rgba), GS_ST(g_st_s), GS_ST(g_st_t),
        GS_ST(g_st_q), GS_ST(g_uv_u), GS_ST(g_uv_v), GS_ST(g_dispfb1), GS_ST(g_dispfb2), GS_ST(g_display1),
        GS_ST(g_display2), GS_ST(g_pmode),
    };
#undef GS_ST
    uint32_t total = 0, want = 0;
    for (size_t i = 0; i < sizeof st / sizeof st[0]; i++) total += st[i].n;
    if (load) {
        gs_barrier();
        if (fread(&want, 4, 1, f) != 1 || want != total) return 0;
    } else {
        fputc('S', f);
        fwrite(&total, 4, 1, f);
    }
    for (size_t i = 0; i < sizeof st / sizeof st[0]; i++)
        if ((load ? fread(st[i].p, 1, st[i].n, f) : fwrite(st[i].p, 1, st[i].n, f)) != st[i].n) return 0;
    if (load) {
        g_cx = &g_ctxs[ctx & 1u];
        g_d_valid = 0;
        g_clut_gen++;
        g_vq_len = 0;
        g_trx_active = 0;
    }
    return 1;
}
static char          g_rec_req_path[512];
static volatile LONG g_rec_req = 0;      /* flips to record; taken by the GS thread at the next flip */
static LONG          g_rec_left = 0;
void gs_record_request(const char *path, int flips) {
    snprintf(g_rec_req_path, sizeof g_rec_req_path, "%s", path);
    InterlockedExchange(&g_rec_req, flips);
}
static void gs_rec_flip(void) {          /* after every flip */
    if (g_rec_left > 0 && --g_rec_left == 0 && g_rec_f) {
        fclose(g_rec_f); g_rec_f = NULL;
        printf("[GS] recording finished (%llu bytes)\n", (unsigned long long)g_rec_bytes);
    }
    LONG n = g_rec_req ? InterlockedExchange(&g_rec_req, 0) : 0;
    if (n <= 0 || g_rec_f) return;
    g_rec_init = 1;
    g_rec_f = fopen(g_rec_req_path, "wb");
    if (!g_rec_f) { printf("[GS] cannot record to %s\n", g_rec_req_path); return; }
    setvbuf(g_rec_f, NULL, _IOFBF, 1 << 22);
    g_rec_cap = 4096ull << 20; g_rec_bytes = 0; g_rec_left = n;
    gs_state_io(g_rec_f, 0);
}

void gs_init(void) {
    gs_barrier();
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
    g_d_valid = 0;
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
    if (gs_rec()) { fputc('I', g_rec_f); g_rec_bytes++; }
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
    gs_rec_priv(phys, val);
    switch (phys) {
        case 0x12000000u: g_pmode = val; break;
        case 0x12000070u: g_dispfb1 = val; break;
        case 0x12000080u: g_display1 = val; break;
        case 0x12000090u: { /* DISPFB2: front-buffer swap -> snapshot tear-free frame! */
            g_dispfb2 = val;
            g_flip_count++;
            gs_flip_sync();
            gs_stat_flush(val);
            if (!g_gpu_mode) {
                uint32_t fbp = (uint32_t)(val & 0x1FFu);
                uint32_t fbw = (uint32_t)((val >> 9) & 0x3Fu);
                uint32_t psm = (uint32_t)((val >> 15) & 0x1Fu);
                if (fbw == 0) fbw = 10;
                AcquireSRWLockExclusive(&g_present_lock);
                gs_display_readout(fbp, fbw, psm);
                ReleaseSRWLockExclusive(&g_present_lock);
                g_present_valid = 1;
            } else if (g_gpu_cmd_back_cnt > 0) {
                gs_gpu_publish_frame();
            }
            gs_rec_flip();
            break;
        }
        case 0x120000A0u: g_display2 = val; break;
        case 0x12001000u: /* GS_CSR */
            if (val & 0x200u) gs_reset();
            break;
        default: break;
    }
}

/* GS-side event state: SIGNAL (bit 0) and FINISH (bit 1) as they appear in CSR, and SIGLBLID.
 * Set here in GIF stream order, read and cleared by the EE (gs_priv_rd64 / gs_priv_wr64 in
 * gs/gs_async.c). */
volatile LONG   g_gs_events = 0;
volatile LONG64 g_gs_siglblid = 0;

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

/* Local->host transfer (TRXDIR = 1): the EE reads VRAM back through the VIF1 FIFO (BUSDIR = 1,
 * channel 1 DMA with DIR = 0). Fills qwc qwords; past the end of the rectangle they are zero.
 * Runs on the EE thread after the GS has drained (gs_local_to_host in gs/gs_async.c). */
void gs_local_to_host_sync(uint8_t *dst, uint32_t qwc) {
    static const struct { uint8_t psm, bits; } fmt[] = {
        {0x00,32},{0x30,32},{0x01,24},{0x31,24},{0x02,16},{0x0A,16},{0x32,16},{0x3A,16},
        {0x13,8},{0x1B,8},{0x14,4},{0x24,4},{0x2C,4} };
    uint32_t bits = 0, len = qwc * 16u, pos = 0;
    uint64_t acc = g_out_acc; /* bits left over from the previous DMA of this transfer */
    uint32_t acc_n = g_out_n;
    gs_barrier();
    memset(dst, 0, len);
    for (uint32_t i = 0; i < sizeof fmt / sizeof fmt[0]; i++) if (fmt[i].psm == g_spsm) bits = fmt[i].bits;
    if ((!g_trx_out && !acc_n) || !bits) return;
    while (pos < len) {
        while (acc_n < 8u && g_trx_out) {
            acc |= (uint64_t)gs_px_read(g_spsm, g_sbp, g_sbw, g_ssax + g_trx_x, g_ssay + g_trx_y) << acc_n;
            acc_n += bits;
            if (++g_trx_x >= g_rrw) { g_trx_x = 0; if (++g_trx_y >= g_rrh) g_trx_out = 0; }
        }
        if (!acc_n) break;
        while (acc_n && pos < len) {
            dst[pos++] = (uint8_t)acc;
            acc >>= 8;
            acc_n = acc_n > 8u ? acc_n - 8u : 0u;
            if (acc_n < 8u && g_trx_out) break;
        }
    }
    g_out_acc = acc;
    g_out_n = acc_n;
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
    if (gs_clut_hazard(cbp, csm)) gs_barrier();
    int is8 = (psm == 0x13u || psm == 0x1Bu);
    uint32_t n = is8 ? 256u : 16u;
    g_stat_clut++;
    int ct16 = (cpsm == 2u || cpsm == 10u);
    uint32_t bw = csm ? (g_clut_cbw ? g_clut_cbw : 1u) : 1u;
    /* CSM1: byte offsets of the entries from CBP, [CT32, CT16, CT16S][8-bit index] */
    static uint16_t s_off[3][2][256];
    static int s_off_ready = 0;
    if (!s_off_ready) {
        for (uint32_t i = 0; i < 256u; i++) {
            uint32_t ci = (i & 0xE7u) | ((i & 0x08u) << 1) | ((i & 0x10u) >> 1);
            for (int k = 0; k < 2; k++) {
                uint32_t x = k ? ci & 15u : i & 7u, y = k ? ci >> 4 : (i >> 3) & 1u;
                s_off[0][k][i] = (uint16_t)gs_addr_psmct32(0, 1, x, y);
                s_off[1][k][i] = (uint16_t)gs_addr_psmct16(0, 1, x, y, 0);
                s_off[2][k][i] = (uint16_t)gs_addr_psmct16(0, 1, x, y, 1);
            }
        }
        s_off_ready = 1;
    }
    if (!csm) {
        const uint16_t *off = s_off[ct16 ? (cpsm == 10u ? 2 : 1) : 0][is8];
        const uint32_t base = cbp * 256u, vm = GS_VRAM_SIZE - 1u;
        if (ct16) {
            for (uint32_t i = 0; i < n; i++) g_clut[(csa * 16u + i) & 511u] = vram_get16((base + off[i]) & vm);
        } else {
            for (uint32_t i = 0; i < n; i++) {
                uint32_t p = vram_get32((base + off[i]) & vm), e = ((csa & 15u) * 16u + i) & 255u;
                g_clut[e] = (uint16_t)p;
                g_clut[e + 256u] = (uint16_t)(p >> 16);
            }
        }
        g_clut_gen++;
        return;
    }
    for (uint32_t i = 0; i < n; i++) {
        uint32_t x = g_clut_cou * 16u + i, y = g_clut_cov;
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

/* ---- Swizzle lookup tables -------------------------------------------------------------------
 * Every GS layout address is (base + page * page_size + in_page(x, y)) mod VRAM, and in_page()
 * splits into an x part and a y part (the bit fields are disjoint; PSMT8/PSMT4 also flip one x
 * bit when ((y >> 1) ^ (y >> 2)) & 1, so they keep two x tables). gs_lay_init() builds the tables
 * from the reference functions above and checks every in-page coordinate against them. */
enum { LAY_32, LAY_32Z, LAY_16, LAY_16Z, LAY_16S, LAY_16SZ, LAY_8, LAY_4, LAY_N };
typedef struct {
    uint32_t xt[2][128];  /* in-page x part, [sel] */
    uint32_t yt[128];     /* in-page y part */
    uint32_t pws, phs, pwm, phm;
    uint32_t pagesz;      /* address units per page (bytes; nibbles for PSMT4) */
    uint32_t mask;        /* VRAM size - 1 in address units */
    uint32_t sel;         /* 1: x part depends on ((y >> 1) ^ (y >> 2)) & 1 */
    int      half_bw;     /* buffer width counted in 128-pixel pages */
    uint32_t flip;        /* the x bit flipped by sel (0: none) ... */
    uint32_t ytn[128];    /* ... and yt without it: address = ytn[y] + (xt[0][x] ^ (sel ? flip : 0)) */
} GsLayout;
static GsLayout g_lay[LAY_N];
static uint32_t g_fxt[LAY_16SZ + 1][2048]; /* frame / Z layouts: page column + in-page x part */
static uint32_t g_txt[LAY_N][2][1024];     /* texture layouts: same for wrapped u (< 1024), [sel] */
static int      g_lay_ready = 0;

static uint32_t gs_lay_ref(int l, uint32_t x, uint32_t y) {
    switch (l) {
        case LAY_32:   return gs_addr_psmct32x(0, 1, x, y, 0u);
        case LAY_32Z:  return gs_addr_psmct32x(0, 1, x, y, GS_ZBLK_XOR);
        case LAY_16:   return gs_addr_psmct16x(0, 1, x, y, 0, 0u);
        case LAY_16Z:  return gs_addr_psmct16x(0, 1, x, y, 0, GS_ZBLK_XOR);
        case LAY_16S:  return gs_addr_psmct16x(0, 1, x, y, 1, 0u);
        case LAY_16SZ: return gs_addr_psmct16x(0, 1, x, y, 1, GS_ZBLK_XOR);
        case LAY_8:    return gs_addr_psmt8(0, 1, x, y);
        default:       return gs_nibble_psmt4(0, 1, x, y);
    }
}

static void gs_lay_init(void) {
    if (g_lay_ready) return;
    for (int l = 0; l < LAY_N; l++) {
        GsLayout *L = &g_lay[l];
        uint32_t pw = (l >= LAY_8) ? 128u : 64u;
        uint32_t ph = (l == LAY_4) ? 128u : (l == LAY_8 || (l >= LAY_16 && l <= LAY_16SZ)) ? 64u : 32u;
        L->pws = (pw == 128u) ? 7u : 6u;
        L->phs = (ph == 128u) ? 7u : (ph == 64u) ? 6u : 5u;
        L->pwm = pw - 1u; L->phm = ph - 1u;
        L->pagesz = (l == LAY_4) ? 16384u : 8192u;
        L->mask = (l == LAY_4) ? (2u * GS_VRAM_SIZE - 1u) : (GS_VRAM_SIZE - 1u);
        L->sel = (l >= LAY_8) ? 1u : 0u;
        L->half_bw = (l >= LAY_8);
        L->flip = (l == LAY_4) ? 0x40u : (l == LAY_8) ? 0x20u : 0u;
        for (uint32_t y = 0; y < ph; y++) { L->yt[y] = gs_lay_ref(l, 0, y); L->ytn[y] = L->yt[y] & ~L->flip; }
        static const uint32_t ys[2] = { 0u, 2u }; /* sel(0) = 0, sel(2) = 1 */
        for (int s = 0; s < 2; s++)
            for (uint32_t x = 0; x < pw; x++)
                L->xt[s][x] = gs_lay_ref(l, x, ys[L->sel ? s : 0]) - gs_lay_ref(l, 0, ys[L->sel ? s : 0]);
        for (uint32_t y = 0; y < ph; y++) {
            uint32_t s = ((y >> 1) ^ (y >> 2)) & L->sel;
            for (uint32_t x = 0; x < pw; x++) {
                if (gs_lay_ref(l, x, y) != L->yt[y] + L->xt[s][x] ||
                    gs_lay_ref(l, x, y) != L->ytn[y] + (L->xt[0][x] ^ (s ? L->flip : 0u))) {
                    fprintf(stderr, "[GS] swizzle table check failed: layout %d (%u,%u)\n", l, x, y);
                    abort();
                }
            }
        }
    }
    for (int l = 0; l <= LAY_16SZ; l++) {
        const GsLayout *L = &g_lay[l];
        for (uint32_t x = 0; x < 2048u; x++) g_fxt[l][x] = (x >> L->pws) * L->pagesz + L->xt[0][x & L->pwm];
    }
    for (int l = 0; l < LAY_N; l++) {
        const GsLayout *L = &g_lay[l];
        for (int sl = 0; sl < 2; sl++)
            for (uint32_t u = 0; u < 1024u; u++) g_txt[l][sl][u] = (u >> L->pws) * L->pagesz + L->xt[sl][u & L->pwm];
    }
    g_lay_ready = 1;
}

static inline uint32_t gs_lay_addr(const GsLayout *L, uint32_t base, uint32_t bwe, uint32_t x, uint32_t y) {
    uint32_t s = ((y >> 1) ^ (y >> 2)) & L->sel;
    return (base + ((y >> L->phs) * bwe + (x >> L->pws)) * L->pagesz + L->yt[y & L->phm] + L->xt[s][x & L->pwm]) & L->mask;
}
/* Frame / Z row base: add g_fxt[layout][x] and mask with GS_VRAM_SIZE - 1. */
static inline uint32_t gs_lay_row(const GsLayout *L, uint32_t base, uint32_t bwe, uint32_t y) {
    return base + (y >> L->phs) * bwe * L->pagesz + L->yt[y & L->phm];
}

/* ---- Per-primitive derived state ------------------------------------------------------------
 * Everything the rasterizer reads is in GsDraw (a snapshot taken when the primitive is set up),
 * so primitives can be rasterized later on worker threads. */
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
    /* snapshot of context / global registers used while rasterizing */
    int32_t  sc_x0, sc_x1, sc_y0, sc_y1;
    uint32_t fogcol, ta0, ta1, aem;
    int8_t   dimx[4][4];
    /* addressing */
    int      flay, zlay, tlay_id;       /* tlay_id < 0: unsupported texture PSM */
    uint32_t fbase, zbase, fbwe;        /* frame/Z base (bytes), buffer width (0 -> 1) */
    uint32_t tbase, tbwe;
    const uint32_t *pal;                /* decoded CLUT (indexed textures) */
    GsStatRow *stat;
    uint32_t csr;                       /* MXCSR of the submitting thread (see gs_worker_main) */
    int      simd;                      /* state handled by gs/gs_raster_avx2.h */
} GsDraw;
static GsDraw g_d;
static uint32_t g_d_ep;               /* effective PRIM g_d was made for */
static uint32_t g_d_ver = 0;          /* counts rebuilds of g_d */

/* Per-thread counters (bilinear stats), merged at the displayed-frame flush. */
#define GS_MAX_WORKERS 16
typedef struct { uint64_t bil[2]; char pad[48]; } GsWStat;
static GsWStat g_wstat[GS_MAX_WORKERS + 1];

/* MOH_GS_TEXDUMP=<tbp hex>: write the decoded texture (RGB | alpha*2) of draws using that TBP,
 * at most once per 100 displayed frames, up to 6 files: gs_texdump_<tbp>_<n>.ppm */
static void gs_barrier(void);
static void gs_texdump_check(const GsCtx *c) {
    static int s_init = 0, s_n = 0; static uint32_t s_tbp = 0xFFFFFFFFu, s_last = 0;
    if (!s_init) { const char *e = getenv("MOH_GS_TEXDUMP"); if (e && *e) s_tbp = (uint32_t)strtoul(e, NULL, 16); s_init = 1; }
    if (c->tbp != s_tbp || s_n >= 6 || (s_n > 0 && g_flip_count - s_last < 100)) return;
    gs_barrier();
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

static int gs_tex_layout(uint32_t psm) {
    switch (psm) {
        case 0x00: case 0x01: case 0x1B: case 0x24: case 0x2C: return LAY_32;
        case 0x30: case 0x31: return LAY_32Z;
        case 0x02: return LAY_16;
        case 0x0A: return LAY_16S;
        case 0x32: return LAY_16Z;
        case 0x3A: return LAY_16SZ;
        case 0x13: return LAY_8;
        case 0x14: return LAY_4;
        default: return -1;
    }
}

/* Decoded CLUT for the current CLUT buffer, CSA, CPSM and TEXA (gs_clut_read for every index). */
static uint32_t g_pal_cur[256];
static uint32_t g_pal_key[7] = { 0xFFFFFFFFu };
static int      g_pal_fresh = 0;   /* g_pal_cur changed since it was last copied for the workers */
static const uint32_t *gs_palette(int is8) {
    uint32_t key[7] = { g_clut_gen, g_cx->cpsm, g_cx->csa, g_ta0, g_ta1, g_aem, (uint32_t)is8 };
    if (memcmp(key, g_pal_key, sizeof key) != 0) {
        uint32_t n = is8 ? 256u : 16u;
        if (is8 && g_cx->cpsm != 2u && g_cx->cpsm != 10u && (g_cx->csa & 15u) == 0u)
            for (uint32_t i = 0; i < 256u; i++) g_pal_cur[i] = (uint32_t)g_clut[i] | ((uint32_t)g_clut[i + 256u] << 16);
        else
            for (uint32_t i = 0; i < n; i++) g_pal_cur[i] = gs_clut_read(i, is8);
        memcpy(g_pal_key, key, sizeof key);
        g_pal_fresh = 1;
    }
    return g_pal_cur;
}

static int gs_have_avx2(void);
static void gs_setup_draw(uint32_t ep) {
    static int s_debug = -1; /* per-draw debug output wanted: never skip */
    if (g_d_valid && ep == g_d_ep && g_d.csr == (_mm_getcsr() & 0xFFC0u) && g_stats_on <= 0 && !s_debug) return;
    gs_lay_init();
    if (s_debug < 0) s_debug = gs_watch_page() != 0xFFFFFFFFu || getenv("MOH_GS_TEXDUMP") != NULL;
    const GsCtx *c = g_cx;
    GsDraw *d = &g_d;
    g_d_valid = 1; g_d_ep = ep; g_d_ver++;
    memset(d, 0, sizeof *d); /* GsDraw snapshots are compared with memcmp */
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

    d->sc_x0 = c->sc_x0; d->sc_x1 = c->sc_x1; d->sc_y0 = c->sc_y0; d->sc_y1 = c->sc_y1;
    d->fogcol = g_fogcol; d->ta0 = g_ta0; d->ta1 = g_ta1; d->aem = g_aem;
    if (d->dither) memcpy(d->dimx, g_dimx, sizeof d->dimx);
    d->flay = (d->fb_fmt == FB_16) ? (d->fb_16s ? (d->fb_xor ? LAY_16SZ : LAY_16S) : (d->fb_xor ? LAY_16Z : LAY_16))
                                   : (d->fb_xor ? LAY_32Z : LAY_32);
    d->zlay = (d->z_fmt == FB_16) ? (d->z_16s ? LAY_16SZ : LAY_16Z) : LAY_32Z;
    d->fbase = d->fb_bp * 256u;
    d->zbase = d->z_bp * 256u;
    d->fbwe = d->fbw ? d->fbw : 1u;
    d->tlay_id = -1;
    if (d->textured) {
        d->tlay_id = gs_tex_layout(d->tpsm);
        if (d->tlay_id >= 0) {
            const GsLayout *L = &g_lay[d->tlay_id];
            d->tbase = d->tbp * ((d->tlay_id == LAY_4) ? 512u : 256u);
            d->tbwe = L->half_bw ? ((d->tbw + 1u) >> 1) : d->tbw;
            if (d->tbwe == 0) d->tbwe = 1u;
            if (gs_psm_is_indexed(d->tpsm)) d->pal = gs_palette(d->tpsm == 0x13u || d->tpsm == 0x1Bu);
        } else {
            static uint64_t s_unk_psm_mask = 0;
            uint32_t psm = d->tpsm;
            if (psm < 64 && !(s_unk_psm_mask & (1ull << psm))) {
                s_unk_psm_mask |= (1ull << psm);
                printf("[GS-WARN] Unsupported texture PSM=0x%X tbp=0x%X cbp=0x%X\n", psm, d->tbp, 0u);
            }
        }
    }
    d->simd = gs_have_avx2() && ((d->fb_off && !d->date) || (d->fb_fmt != FB_16 && !d->dither)) &&
              (!d->zte || d->z_fmt != FB_16) && (!d->textured || d->tlay_id >= 0);
    d->stat = g_stat_cur;
    d->csr = _mm_getcsr() & 0xFFC0u;
}

/* ---- Pixel pipeline ----------------------------------------------------------------------- */
#define GS_FI static inline __attribute__((always_inline))

/* Destination colour as RGBA8: CT24 reads alpha as 0x80 (1.0), CT16 alpha bit -> 0x80 */
GS_FI uint32_t gs_fb_read(const GsDraw *d, uint32_t off) {
    if (d->fb_fmt == FB_16) return gs_c16_to_32(vram_get16(off));
    uint32_t px = vram_get32(off);
    if (d->fb_fmt == FB_24) px = (px & 0x00FFFFFFu) | 0x80000000u;
    return px;
}
GS_FI void gs_fb_write(const GsDraw *d, uint32_t off, uint32_t c, int rgb_only) {
    if (d->fb_fmt == FB_16) {
        uint32_t msk = d->fbmsk | (rgb_only ? 0x8000u : 0u);
        uint32_t v = gs_c32_to_16(c);
        if (msk) v = (vram_get16(off) & msk) | (v & ~msk);
        uint16_t v16 = (uint16_t)v;
        memcpy(g_vram + off, &v16, 2);
    } else {
        uint32_t msk = d->fbmsk | (rgb_only ? 0xFF000000u : 0u);
        if (msk) c = (vram_get32(off) & msk) | (c & ~msk);
        memcpy(g_vram + off, &c, 4);
    }
}
GS_FI uint32_t gs_z_read(const GsDraw *d, uint32_t off) {
    if (d->z_fmt == FB_16) return vram_get16(off);
    uint32_t z = vram_get32(off);
    return (d->z_fmt == FB_24) ? (z & 0xFFFFFFu) : z;
}
GS_FI void gs_z_write(const GsDraw *d, uint32_t off, uint32_t z) {
    if (d->z_fmt == FB_16) { uint16_t v = (uint16_t)z; memcpy(g_vram + off, &v, 2); }
    else if (d->z_fmt == FB_24) { g_vram[off] = (uint8_t)z; g_vram[off + 1] = (uint8_t)(z >> 8); g_vram[off + 2] = (uint8_t)(z >> 16); }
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

/* 16-bit texel -> RGBA8 with the TEXA snapshot of the draw */
GS_FI uint32_t gs_dtex16_to_32(const GsDraw *d, uint32_t p16) {
    uint32_t rgb = (((p16 >> 0) & 31u) << 3) | ((((p16 >> 5) & 31u) << 3) << 8) | ((((p16 >> 10) & 31u) << 3) << 16);
    uint32_t a = (p16 & 0x8000u) ? d->ta1 : ((d->aem && (p16 & 0x7FFFu) == 0u) ? 0u : d->ta0);
    return rgb | (a << 24);
}

/* Texel fetch at wrapped coordinates; same results as gs_sample_tex_params. */
GS_FI uint32_t gs_tex_fetch(const GsDraw *d, uint32_t u, uint32_t v) {
    if (d->tlay_id < 0) return 0x80808080u;
    const GsLayout *L = &g_lay[d->tlay_id];
    uint32_t a = gs_lay_addr(L, d->tbase, d->tbwe, u, v);
    switch (d->tpsm) {
        case 0x00: case 0x30: return vram_get32(a);
        case 0x01: case 0x31: {
            uint32_t px = vram_get32(a) & 0x00FFFFFFu;
            uint32_t al = (d->aem && px == 0u) ? 0u : d->ta0;
            return px | (al << 24);
        }
        case 0x02: case 0x0A: case 0x32: case 0x3A: return gs_dtex16_to_32(d, vram_get16(a));
        case 0x13: return d->pal[g_vram[a]];
        case 0x14: { uint8_t b = g_vram[a >> 1]; return d->pal[(a & 1u) ? (b >> 4) : (b & 0x0Fu)]; }
        case 0x1B: return d->pal[g_vram[a + 3u]];
        case 0x24: return d->pal[g_vram[a + 3u] & 0x0Fu];
        default:   return d->pal[g_vram[a + 3u] >> 4]; /* 0x2C */
    }
}

GS_FI uint32_t gs_tex_texel(const GsDraw *d, int32_t u, int32_t v) {
    u = gs_wrap(u, d->wms, d->tw, d->minu, d->maxu);
    v = gs_wrap(v, d->wmt, d->th, d->minv, d->maxv);
    return gs_tex_fetch(d, (uint32_t)u, (uint32_t)v);
}

/* Texture lookup at texel-space coordinates (u, v) (texel centres at +0.5 for bilinear) */
GS_FI uint32_t gs_tex_sample(const GsDraw *d, GsWStat *ws, float u, float v) {
    if (!d->bilinear) return gs_tex_texel(d, gs_floor_i(u), gs_floor_i(v));
    float fu = u - 0.5f, fv = v - 0.5f;
    int32_t iu = gs_floor_i(fu), iv = gs_floor_i(fv);
    uint32_t wu = (uint32_t)((fu - (float)iu) * 16.0f), wv = (uint32_t)((fv - (float)iv) * 16.0f);
    if (wu > 16u) wu = 16u;
    if (wv > 16u) wv = 16u;
    uint32_t c00 = gs_tex_texel(d, iu, iv);
    ws->bil[(wu | wv) != 0u]++;
    if ((wu | wv) == 0u) return c00; /* sampling exactly at a texel centre */
    uint32_t c10 = wu ? gs_tex_texel(d, iu + 1, iv) : c00;
    uint32_t c01 = wv ? gs_tex_texel(d, iu, iv + 1) : c00;
    uint32_t c11 = (wu && wv) ? gs_tex_texel(d, iu + 1, iv + 1) : (wu ? c10 : c01);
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

/* Full GS pixel pipeline for one fragment. The caller has done scissor, band ownership and SCANMSK
 * and passes the frame and Z addresses of (x, y) (fb_off is only used when x < frame width).
 * Order: DATE, depth test, texture, fog, alpha test, Z write, blend, COLCLAMP, FBA, FBMSK write. */
/* Split in two so specialised loops can sample the texture their own way in between:
 * gs_px_pre (DATE, depth test; 0 = fragment rejected) and gs_px_post (the rest). */
typedef struct { uint32_t z, dst; int have_dst, fb_in; } GsPx;
GS_FI int gs_px_pre(const GsDraw *d, GsPx *p, int32_t x, uint32_t fb_off, uint32_t z_off, uint32_t z) {
    p->fb_in = (uint32_t)x < d->fb_wpx;
    p->dst = 0;
    p->have_dst = 0;
    if (d->date && p->fb_in) {
        p->dst = gs_fb_read(d, fb_off);
        p->have_dst = 1;
        if ((p->dst >> 31) != d->datm) return 0;
    }

    if (d->zte) {
        if (z > d->zmax) z = d->zmax;
        if (d->ztst != 1u) {
            if (d->ztst == 0u) return 0;
            uint32_t oldz = gs_z_read(d, z_off);
            if (d->ztst == 2u ? (z < oldz) : (z <= oldz)) return 0;
        }
    }
    p->z = z;
    return 1;
}

/* tc: sampled texel (used when the draw is textured) */
GS_FI void gs_px_post(const GsDraw *d, const GsPx *p, int32_t x, int32_t y, uint32_t fb_off, uint32_t z_off,
                      uint32_t vcol, uint32_t tc, uint32_t fog) {
    uint32_t z = p->z, dst = p->dst;
    int have_dst = p->have_dst, fb_in = p->fb_in;
    uint32_t sr = vcol & 0xFFu;
    uint32_t sg = (vcol >> 8) & 0xFFu;
    uint32_t sb = (vcol >> 16) & 0xFFu;
    uint32_t sa = (vcol >> 24) & 0xFFu;

    if (d->textured) {
        uint32_t tr = tc & 0xFFu;
        uint32_t tg = (tc >> 8) & 0xFFu;
        uint32_t tb = (tc >> 16) & 0xFFu;
        uint32_t ta = (tc >> 24) & 0xFFu;
        switch (d->tfx) {
            case 0: /* MODULATE */
                sr = (tr * sr) >> 7; if (sr > 255) sr = 255;
                sg = (tg * sg) >> 7; if (sg > 255) sg = 255;
                sb = (tb * sb) >> 7; if (sb > 255) sb = 255;
                if (d->tcc) { sa = (ta * sa) >> 7; if (sa > 255) sa = 255; }
                break;
            case 1: /* DECAL */
                sr = tr; sg = tg; sb = tb;
                if (d->tcc) sa = ta;
                break;
            default: { /* HIGHLIGHT / HIGHLIGHT2 */
                uint32_t af = sa;
                sr = ((tr * sr) >> 7) + af; if (sr > 255) sr = 255;
                sg = ((tg * sg) >> 7) + af; if (sg > 255) sg = 255;
                sb = ((tb * sb) >> 7) + af; if (sb > 255) sb = 255;
                if (d->tcc) { sa = (d->tfx == 2u) ? ta + af : ta; if (sa > 255) sa = 255; }
                break;
            }
        }
    }

    if (d->fge) { /* C = (F * C + (255 - F) * FOGCOL) >> 8 */
        uint32_t f = fog & 0xFFu, nf = 255u - f;
        sr = (f * sr + nf * (d->fogcol & 0xFFu)) >> 8;
        sg = (f * sg + nf * ((d->fogcol >> 8) & 0xFFu)) >> 8;
        sb = (f * sb + nf * ((d->fogcol >> 16) & 0xFFu)) >> 8;
    }

    int write_fb = 1, write_z = 1, rgb_only = 0;
    if (d->ate) {
        uint32_t aref = d->aref;
        int apass = 1;
        switch (d->atst) {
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
            switch (d->afail) {
                case 0: return;                          /* KEEP */
                case 1: write_z = 0; break;              /* FB_ONLY */
                case 2: write_fb = 0; break;             /* ZB_ONLY */
                default: write_z = 0; rgb_only = 1; break; /* RGB_ONLY */
            }
        }
    }

    if (write_z && d->zwrite) gs_z_write(d, z_off, z);
    if (!write_fb || d->fb_off || !fb_in) return;

    /* Alpha blending (PRIM/PRMODE ABE); PABE limits it to pixels with As MSB set */
    if (d->abe && !(d->pabe && sa < 0x80u)) {
        if (!have_dst) dst = gs_fb_read(d, fb_off);
        uint32_t dr = dst & 0xFFu, dg = (dst >> 8) & 0xFFu, db = (dst >> 16) & 0xFFu;
        uint32_t a_sel = d->asel, b_sel = d->bsel, c_sel = d->csel, d_sel = d->dsel;
        int32_t ar = (a_sel == 0) ? (int32_t)sr : (a_sel == 1) ? (int32_t)dr : 0;
        int32_t ag = (a_sel == 0) ? (int32_t)sg : (a_sel == 1) ? (int32_t)dg : 0;
        int32_t ab = (a_sel == 0) ? (int32_t)sb : (a_sel == 1) ? (int32_t)db : 0;
        int32_t br = (b_sel == 0) ? (int32_t)sr : (b_sel == 1) ? (int32_t)dr : 0;
        int32_t bg = (b_sel == 0) ? (int32_t)sg : (b_sel == 1) ? (int32_t)dg : 0;
        int32_t bb = (b_sel == 0) ? (int32_t)sb : (b_sel == 1) ? (int32_t)db : 0;
        int32_t cf = (c_sel == 0) ? (int32_t)sa : (c_sel == 1) ? (int32_t)((dst >> 24) & 0xFFu) : (int32_t)d->fix;
        int32_t dr2 = (d_sel == 0) ? (int32_t)sr : (d_sel == 1) ? (int32_t)dr : 0;
        int32_t dg2 = (d_sel == 0) ? (int32_t)sg : (d_sel == 1) ? (int32_t)dg : 0;
        int32_t db2 = (d_sel == 0) ? (int32_t)sb : (d_sel == 1) ? (int32_t)db : 0;
        int32_t rr = ((ar - br) * cf >> 7) + dr2;
        int32_t rg = ((ag - bg) * cf >> 7) + dg2;
        int32_t rb = ((ab - bb) * cf >> 7) + db2;
        if (d->colclamp) {
            sr = (rr < 0) ? 0u : (rr > 255) ? 255u : (uint32_t)rr;
            sg = (rg < 0) ? 0u : (rg > 255) ? 255u : (uint32_t)rg;
            sb = (rb < 0) ? 0u : (rb > 255) ? 255u : (uint32_t)rb;
        } else {
            sr = (uint32_t)rr & 0xFFu; sg = (uint32_t)rg & 0xFFu; sb = (uint32_t)rb & 0xFFu;
        }
    }

    if (d->dither) { /* DTHE: add DIMX[y&3][x&3] before the colour is truncated to 5 bits */
        int32_t dm = d->dimx[y & 3][x & 3];
        int32_t r = (int32_t)sr + dm, g = (int32_t)sg + dm, b = (int32_t)sb + dm;
        if (d->colclamp) {
            sr = r < 0 ? 0u : r > 255 ? 255u : (uint32_t)r;
            sg = g < 0 ? 0u : g > 255 ? 255u : (uint32_t)g;
            sb = b < 0 ? 0u : b > 255 ? 255u : (uint32_t)b;
        } else {
            sr = (uint32_t)r & 0xFFu; sg = (uint32_t)g & 0xFFu; sb = (uint32_t)b & 0xFFu;
        }
    }
    /* The frame buffer keeps the raw 8-bit GS alpha (0x80 = 1.0); it is not rescaled. */
    uint32_t out = sr | (sg << 8) | (sb << 16) | ((sa & 0xFFu) << 24);
    if (d->fba) out |= 0x80000000u;
    gs_fb_write(d, fb_off, out, rgb_only);
}

GS_FI void gs_pixel(const GsDraw *d, GsWStat *ws, int32_t x, int32_t y, uint32_t fb_off, uint32_t z_off,
                    uint32_t z, uint32_t vcol, float tu, float tv, uint32_t fog) {
    GsPx p;
    if (!gs_px_pre(d, &p, x, fb_off, z_off, z)) return;
    uint32_t tc = d->textured ? gs_tex_sample(d, ws, tu, tv) : 0u;
    gs_px_post(d, &p, x, y, fb_off, z_off, vcol, tc, fog);
}

/* One fragment at an arbitrary (x, y) (points and lines): bounds, SCANMSK, addresses. */
static void gs_pixel_xy(const GsDraw *d, GsWStat *ws, int32_t x, int32_t y, uint32_t z, uint32_t vcol,
                        float tu, float tv, uint32_t fog) {
    if (x < 0 || y < 0 || y >= 2048 || x >= 2048) return;
    if (d->scanmsk >= 2u && (uint32_t)(y & 1) == (d->scanmsk & 1u)) return;
    const GsLayout *FL = &g_lay[d->flay], *ZL = &g_lay[d->zlay];
    uint32_t fo = (gs_lay_row(FL, d->fbase, d->fbwe, (uint32_t)y) + g_fxt[d->flay][x]) & (GS_VRAM_SIZE - 1u);
    uint32_t zo = (gs_lay_row(ZL, d->zbase, d->fbwe, (uint32_t)y) + g_fxt[d->zlay][x]) & (GS_VRAM_SIZE - 1u);
    gs_pixel(d, ws, x, y, fo, zo, z, vcol, tu, tv, fog);
}

/* Rows are dealt to the workers in 8-row bands: worker k owns rows with (y >> 3) % n == k. */
GS_FI int gs_band_row(int32_t y, int bk, int bn) {
    return bn <= 1 || (int)(((uint32_t)y >> 3) % (uint32_t)bn) == bk;
}

/* Texel-space coordinates of a vertex (UV: already texels; STQ: s/q * tw) */
static inline void gs_vtx_tex(const GsDraw *d, const GsVtx *v, float q, float *u, float *t) {
    if (d->use_uv) { *u = v->u; *t = v->v; return; }
    float iq = (q != 0.0f) ? 1.0f / q : 1.0f;
    *u = v->s * iq * (float)d->tw;
    *t = v->t * iq * (float)d->th;
}

/* ---- Primitive rasterizers (run on the GS thread or a worker; only rows of band bk of bn) ---- */
typedef struct {
    int32_t x0, x1, y0, y1;   /* covered pixels [x0, x1) x [y0, y1) after scissor */
    float tu0, tv0, du, dv, ox, oy;
} GsSpriteSetup;

static void gs_sprite_setup(const GsDraw *d, const GsVtx *v0, const GsVtx *v1, GsSpriteSetup *s) {
    /* Pixel (x, y) is sampled at (x*16, y*16) in 12.4 space: covered when X0 <= x*16 < X1. */
    int32_t X0 = v0->x < v1->x ? v0->x : v1->x;
    int32_t X1 = v0->x > v1->x ? v0->x : v1->x;
    int32_t Y0 = v0->y < v1->y ? v0->y : v1->y;
    int32_t Y1 = v0->y > v1->y ? v0->y : v1->y;
    int32_t x0 = (X0 + 15) >> 4, x1 = (X1 + 15) >> 4;
    int32_t y0 = (Y0 + 15) >> 4, y1 = (Y1 + 15) >> 4;
    s->x0 = x0 < d->sc_x0 ? d->sc_x0 : x0;
    s->x1 = x1 > d->sc_x1 + 1 ? d->sc_x1 + 1 : x1;
    s->y0 = y0 < d->sc_y0 ? d->sc_y0 : y0;
    s->y1 = y1 > d->sc_y1 + 1 ? d->sc_y1 + 1 : y1;
    /* Sprites interpolate texture coordinates linearly; STQ sprites divide by the Q of the 2nd vertex. */
    float tu0 = 0, tv0 = 0, tu1 = 0, tv1 = 0;
    if (d->textured) {
        gs_vtx_tex(d, v0, v1->q, &tu0, &tv0);
        gs_vtx_tex(d, v1, v1->q, &tu1, &tv1);
    }
    s->tu0 = tu0; s->tv0 = tv0;
    s->du = (tu1 - tu0) / (float)(v1->x - v0->x) * 16.0f;
    s->dv = (tv1 - tv0) / (float)(v1->y - v0->y) * 16.0f;
    s->ox = (float)v0->x * 0.0625f; s->oy = (float)v0->y * 0.0625f;
}

/* Untextured sprite whose fragments all get the same treatment (no DATE, blending, dithering or
 * depth read): the alpha test, fog and output colour are decided once. Returns 0 if not applicable. */
static void gs8_fill_row(uint32_t row, const uint32_t *xt, int32_t x0, int32_t x1, uint32_t val, uint32_t keep);
static int gs_sprite_fill(const GsDraw *dp, const GsSpriteSetup *s, const GsVtx *v1, int bk, int bn, uint64_t *pcnt) {
    const GsDraw *d = dp;
    if (d->textured || d->date || d->abe || d->dither || (d->zte && d->ztst >= 2u)) return 0;
    uint32_t z = v1->z, vcol = v1->rgba;
    int nop = 0;
    if (d->zte) {
        if (z > d->zmax) z = d->zmax;
        if (d->ztst == 0u) nop = 1;
    }
    uint32_t sr = vcol & 0xFFu, sg = (vcol >> 8) & 0xFFu, sb = (vcol >> 16) & 0xFFu, sa = (vcol >> 24) & 0xFFu;
    if (d->fge) {
        uint32_t f = v1->f & 0xFFu, nf = 255u - f;
        sr = (f * sr + nf * (d->fogcol & 0xFFu)) >> 8;
        sg = (f * sg + nf * ((d->fogcol >> 8) & 0xFFu)) >> 8;
        sb = (f * sb + nf * ((d->fogcol >> 16) & 0xFFu)) >> 8;
    }
    int write_fb = 1, write_z = 1, rgb_only = 0;
    if (d->ate) {
        uint32_t aref = d->aref;
        int apass = 1;
        switch (d->atst) {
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
            switch (d->afail) {
                case 0: nop = 1; break;
                case 1: write_z = 0; break;
                case 2: write_fb = 0; break;
                default: write_z = 0; rgb_only = 1; break;
            }
        }
    }
    uint32_t out = sr | (sg << 8) | (sb << 16) | ((sa & 0xFFu) << 24);
    if (d->fba) out |= 0x80000000u;
    int do_z = write_z && d->zwrite, do_fb = write_fb && !d->fb_off;
    const GsDraw dl = *dp;
    d = &dl;
    const GsLayout *FL = &g_lay[d->flay], *ZL = &g_lay[d->zlay];
    const uint32_t *fxt = g_fxt[d->flay], *zxt = g_fxt[d->zlay];
    const uint32_t vm = GS_VRAM_SIZE - 1u;
    int32_t xf = s->x1 < (int32_t)d->fb_wpx ? s->x1 : (int32_t)d->fb_wpx; /* frame written for x < xf */
    uint32_t fmsk32 = d->fbmsk | (rgb_only ? 0xFF000000u : 0u);
    for (int32_t y = s->y0; y < s->y1; y++) {
        if (!gs_band_row(y, bk, bn)) continue;
        if (s->x1 > s->x0) *pcnt += (uint64_t)(s->x1 - s->x0);
        if (nop || (d->scanmsk >= 2u && (uint32_t)(y & 1) == (d->scanmsk & 1u))) continue;
        uint32_t frow = gs_lay_row(FL, d->fbase, d->fbwe, (uint32_t)y);
        uint32_t zrow = gs_lay_row(ZL, d->zbase, d->fbwe, (uint32_t)y);
        if (d->simd) {
            if (do_z && s->x1 > s->x0) gs8_fill_row(zrow, zxt, s->x0, s->x1, z, d->z_fmt == FB_24 ? 0xFF000000u : 0u);
            if (do_fb && xf > s->x0) gs8_fill_row(frow, fxt, s->x0, xf, out, fmsk32);
        } else if (do_z && !do_fb && d->z_fmt == FB_24) {
            for (int32_t x = s->x0; x < s->x1; x++) {
                uint32_t o = (zrow + zxt[x]) & vm;
                g_vram[o] = (uint8_t)z; g_vram[o + 1] = (uint8_t)(z >> 8); g_vram[o + 2] = (uint8_t)(z >> 16);
            }
        } else if (!do_z && do_fb && d->fb_fmt != FB_16) {
            for (int32_t x = s->x0; x < xf; x++) {
                uint32_t o = (frow + fxt[x]) & vm;
                uint32_t c = out;
                if (fmsk32) c = (vram_get32(o) & fmsk32) | (out & ~fmsk32);
                memcpy(g_vram + o, &c, 4);
            }
        } else {
            for (int32_t x = s->x0; x < s->x1; x++) {
                if (do_z) gs_z_write(d, (zrow + zxt[x]) & vm, z);
                if (do_fb && x < xf) gs_fb_write(d, (frow + fxt[x]) & vm, out, rgb_only);
            }
        }
    }
    return 1;
}

/* Exact 4-texel bilinear blend (same values as gs_tex_sample), two channels per 32-bit lane pair. */
GS_FI uint32_t gs_bilerp(uint32_t c00, uint32_t c10, uint32_t c01, uint32_t c11, uint32_t wu, uint32_t wv) {
    uint32_t iu = 16u - wu, iv = 16u - wv;
    uint32_t rb = ((((c00 & 0xFF00FFu) * iu + (c10 & 0xFF00FFu) * wu) * iv +
                    ((c01 & 0xFF00FFu) * iu + (c11 & 0xFF00FFu) * wu) * wv) >> 8) & 0xFF00FFu;
    uint32_t ag = (((((c00 >> 8) & 0xFF00FFu) * iu + ((c10 >> 8) & 0xFF00FFu) * wu) * iv +
                    (((c01 >> 8) & 0xFF00FFu) * iu + ((c11 >> 8) & 0xFF00FFu) * wu) * wv) >> 8) & 0xFF00FFu;
    return rb | (ag << 8);
}

enum { TK_CT32, TK_T8, TK_T4, TK_GEN };
GS_FI uint32_t gs_tk_fetch(const GsDraw *d, const int TK, uint32_t a) {
    if (TK == TK_CT32) return vram_get32(a);
    if (TK == TK_T8) return d->pal[g_vram[a]];
    uint8_t b = g_vram[a >> 1];
    return d->pal[(a & 1u) ? (b >> 4) : (b & 0x0Fu)];
}

/* Sprite rows with the texture format (TK) and filter (BIL) known at compile time. A sprite row
 * samples one texture row (two when bilinear), so the v part of the texel address is per row. */
GS_FI void gs_sprite_rows(const GsDraw *dp, const GsSpriteSetup *s, const GsVtx *v1, int bk, int bn, GsWStat *wsp,
                          uint64_t *pcnt, const int TK, const int BIL) {
    /* Local copies: VRAM byte stores may alias anything, so fields read through pointers would be
     * reloaded after every pixel. */
    const GsDraw dl = *dp, *d = &dl;
    GsWStat wl = { { 0, 0 } }, *ws = &wl;
    const GsLayout *FL = &g_lay[d->flay], *ZL = &g_lay[d->zlay];
    const uint32_t *fxt = g_fxt[d->flay], *zxt = g_fxt[d->zlay];
    const GsLayout *TL = (TK != TK_GEN) ? &g_lay[d->tlay_id] : NULL;
    const uint32_t vm = GS_VRAM_SIZE - 1u;
    uint32_t z = v1->z, rgba = v1->rgba, fog = v1->f;
    for (int32_t y = s->y0; y < s->y1; y++) {
        if (!gs_band_row(y, bk, bn)) continue;
        if (s->x1 > s->x0) *pcnt += (uint64_t)(s->x1 - s->x0);
        if (d->scanmsk >= 2u && (uint32_t)(y & 1) == (d->scanmsk & 1u)) continue;
        float tv = s->tv0 + s->dv * ((float)y - s->oy);
        uint32_t frow = gs_lay_row(FL, d->fbase, d->fbwe, (uint32_t)y);
        uint32_t zrow = gs_lay_row(ZL, d->zbase, d->fbwe, (uint32_t)y);
        if (TK == TK_GEN) {
            for (int32_t x = s->x0; x < s->x1; x++) {
                float tu = s->tu0 + s->du * ((float)x - s->ox);
                gs_pixel(d, ws, x, y, (frow + fxt[x]) & vm, (zrow + zxt[x]) & vm, z, rgba, tu, tv, fog);
            }
        } else if (!BIL) {
            uint32_t vi = (uint32_t)gs_wrap(gs_floor_i(tv), d->wmt, d->th, d->minv, d->maxv);
            uint32_t rb = d->tbase + (vi >> TL->phs) * d->tbwe * TL->pagesz + TL->yt[vi & TL->phm];
            const uint32_t *ut = g_txt[d->tlay_id][((vi >> 1) ^ (vi >> 2)) & TL->sel];
            for (int32_t x = s->x0; x < s->x1; x++) {
                uint32_t fo = (frow + fxt[x]) & vm, zo = (zrow + zxt[x]) & vm;
                GsPx p;
                if (!gs_px_pre(d, &p, x, fo, zo, z)) continue;
                float tu = s->tu0 + s->du * ((float)x - s->ox);
                uint32_t ui = (uint32_t)gs_wrap(gs_floor_i(tu), d->wms, d->tw, d->minu, d->maxu);
                uint32_t tc = gs_tk_fetch(d, TK, (rb + ut[ui]) & TL->mask);
                gs_px_post(d, &p, x, y, fo, zo, rgba, tc, fog);
            }
        } else {
            float fv = tv - 0.5f;
            int32_t iv = gs_floor_i(fv);
            uint32_t wv = (uint32_t)((fv - (float)iv) * 16.0f);
            if (wv > 16u) wv = 16u;
            uint32_t va = (uint32_t)gs_wrap(iv, d->wmt, d->th, d->minv, d->maxv);
            uint32_t vb = (uint32_t)gs_wrap(iv + 1, d->wmt, d->th, d->minv, d->maxv);
            uint32_t rba = d->tbase + (va >> TL->phs) * d->tbwe * TL->pagesz + TL->yt[va & TL->phm];
            uint32_t rbb = d->tbase + (vb >> TL->phs) * d->tbwe * TL->pagesz + TL->yt[vb & TL->phm];
            const uint32_t *uta = g_txt[d->tlay_id][((va >> 1) ^ (va >> 2)) & TL->sel];
            const uint32_t *utb = g_txt[d->tlay_id][((vb >> 1) ^ (vb >> 2)) & TL->sel];
            for (int32_t x = s->x0; x < s->x1; x++) {
                uint32_t fo = (frow + fxt[x]) & vm, zo = (zrow + zxt[x]) & vm;
                GsPx p;
                if (!gs_px_pre(d, &p, x, fo, zo, z)) continue;
                float tu = s->tu0 + s->du * ((float)x - s->ox);
                float fu = tu - 0.5f;
                int32_t iu = gs_floor_i(fu);
                uint32_t wu = (uint32_t)((fu - (float)iu) * 16.0f);
                if (wu > 16u) wu = 16u;
                ws->bil[(wu | wv) != 0u]++;
                uint32_t ua = (uint32_t)gs_wrap(iu, d->wms, d->tw, d->minu, d->maxu);
                uint32_t ub = (uint32_t)gs_wrap(iu + 1, d->wms, d->tw, d->minu, d->maxu);
                uint32_t c00 = gs_tk_fetch(d, TK, (rba + uta[ua]) & TL->mask);
                uint32_t c10 = gs_tk_fetch(d, TK, (rba + uta[ub]) & TL->mask);
                uint32_t c01 = gs_tk_fetch(d, TK, (rbb + utb[ua]) & TL->mask);
                uint32_t c11 = gs_tk_fetch(d, TK, (rbb + utb[ub]) & TL->mask);
                gs_px_post(d, &p, x, y, fo, zo, rgba, gs_bilerp(c00, c10, c01, c11, wu, wv), fog);
            }
        }
    }
    wsp->bil[0] += wl.bil[0]; wsp->bil[1] += wl.bil[1];
}

static int gs_draw_tk(const GsDraw *d) {
    if (d->textured && d->tlay_id >= 0) {
        if (d->tpsm == 0x00u || d->tpsm == 0x30u) return TK_CT32;
        if (d->tpsm == 0x13u) return TK_T8;
        if (d->tpsm == 0x14u) return TK_T4;
    }
    return TK_GEN;
}

static inline int64_t edge_fn(int32_t ax, int32_t ay, int32_t bx, int32_t by, int32_t px, int32_t py) {
    return (int64_t)(px - ax) * (int64_t)(by - ay) - (int64_t)(py - ay) * (int64_t)(bx - ax);
}

/* Triangle bounds in pixels (inclusive) after scissor; returns the doubled signed area. */
static int64_t gs_tri_bounds(const GsDraw *d, const GsVtx *v0, const GsVtx *v1, const GsVtx *v2,
                             int32_t *minx, int32_t *maxx, int32_t *miny, int32_t *maxy) {
    int32_t mnx = v0->x < v1->x ? (v0->x < v2->x ? v0->x : v2->x) : (v1->x < v2->x ? v1->x : v2->x);
    int32_t mxx = v0->x > v1->x ? (v0->x > v2->x ? v0->x : v2->x) : (v1->x > v2->x ? v1->x : v2->x);
    int32_t mny = v0->y < v1->y ? (v0->y < v2->y ? v0->y : v2->y) : (v1->y < v2->y ? v1->y : v2->y);
    int32_t mxy = v0->y > v1->y ? (v0->y > v2->y ? v0->y : v2->y) : (v1->y > v2->y ? v1->y : v2->y);
    *minx = (mnx + 15) >> 4; *maxx = mxx >> 4;
    *miny = (mny + 15) >> 4; *maxy = mxy >> 4;
    if (*minx < d->sc_x0) *minx = d->sc_x0;
    if (*maxx > d->sc_x1) *maxx = d->sc_x1;
    if (*miny < d->sc_y0) *miny = d->sc_y0;
    if (*maxy > d->sc_y1) *maxy = d->sc_y1;
    return 0;
}

#include "gs_raster_avx2.h"

static void gs_rs_sprite(const GsDraw *d, const GsVtx *v0, const GsVtx *v1, int bk, int bn, GsWStat *ws) {
    GsSpriteSetup s;
    gs_sprite_setup(d, v0, v1, &s);
    uint64_t cnt = 0;
    if (gs_sprite_fill(d, &s, v1, bk, bn, &cnt)) {
        /* done */
    } else if (d->simd) {
        g_gs8_spr[gs_draw_tk(d) * 2 + (d->bilinear ? 1 : 0)](d, &s, v1, bk, bn, ws, &cnt);
    } else {
        switch (gs_draw_tk(d) * 2 + (d->bilinear ? 1 : 0)) {
            case TK_CT32 * 2:     gs_sprite_rows(d, &s, v1, bk, bn, ws, &cnt, TK_CT32, 0); break;
            case TK_CT32 * 2 + 1: gs_sprite_rows(d, &s, v1, bk, bn, ws, &cnt, TK_CT32, 1); break;
            case TK_T8 * 2:       gs_sprite_rows(d, &s, v1, bk, bn, ws, &cnt, TK_T8, 0); break;
            case TK_T8 * 2 + 1:   gs_sprite_rows(d, &s, v1, bk, bn, ws, &cnt, TK_T8, 1); break;
            case TK_T4 * 2:       gs_sprite_rows(d, &s, v1, bk, bn, ws, &cnt, TK_T4, 0); break;
            case TK_T4 * 2 + 1:   gs_sprite_rows(d, &s, v1, bk, bn, ws, &cnt, TK_T4, 1); break;
            default:              gs_sprite_rows(d, &s, v1, bk, bn, ws, &cnt, TK_GEN, 0); break;
        }
    }
    if (d->stat && cnt) InterlockedAdd64((volatile LONG64 *)&d->stat->px, (LONG64)cnt);
}

/* Perspective/affine texel lookup with the format (TK) and filter (BIL) known at compile time;
 * same values as gs_tex_sample. */
GS_FI uint32_t gs_tk_sample(const GsDraw *d, const GsLayout *TL, GsWStat *ws, const int TK, const int BIL, float u, float v) {
    if (TK == TK_GEN) return gs_tex_sample(d, ws, u, v);
    const uint32_t *ux = g_txt[d->tlay_id][0], *ux1 = g_txt[d->tlay_id][1];
    if (!BIL) {
        uint32_t ui = (uint32_t)gs_wrap(gs_floor_i(u), d->wms, d->tw, d->minu, d->maxu);
        uint32_t vi = (uint32_t)gs_wrap(gs_floor_i(v), d->wmt, d->th, d->minv, d->maxv);
        uint32_t rb = d->tbase + (vi >> TL->phs) * d->tbwe * TL->pagesz + TL->yt[vi & TL->phm];
        const uint32_t *ut = (TK != TK_CT32 && (((vi >> 1) ^ (vi >> 2)) & 1u)) ? ux1 : ux;
        return gs_tk_fetch(d, TK, (rb + ut[ui]) & TL->mask);
    }
    float fu = u - 0.5f, fv = v - 0.5f;
    int32_t iu = gs_floor_i(fu), iv = gs_floor_i(fv);
    uint32_t wu = (uint32_t)((fu - (float)iu) * 16.0f), wv = (uint32_t)((fv - (float)iv) * 16.0f);
    if (wu > 16u) wu = 16u;
    if (wv > 16u) wv = 16u;
    ws->bil[(wu | wv) != 0u]++;
    uint32_t ua = (uint32_t)gs_wrap(iu, d->wms, d->tw, d->minu, d->maxu);
    uint32_t ub = (uint32_t)gs_wrap(iu + 1, d->wms, d->tw, d->minu, d->maxu);
    uint32_t va = (uint32_t)gs_wrap(iv, d->wmt, d->th, d->minv, d->maxv);
    uint32_t vb = (uint32_t)gs_wrap(iv + 1, d->wmt, d->th, d->minv, d->maxv);
    uint32_t rba = d->tbase + (va >> TL->phs) * d->tbwe * TL->pagesz + TL->yt[va & TL->phm];
    uint32_t rbb = d->tbase + (vb >> TL->phs) * d->tbwe * TL->pagesz + TL->yt[vb & TL->phm];
    const uint32_t *uta = (TK != TK_CT32 && (((va >> 1) ^ (va >> 2)) & 1u)) ? ux1 : ux;
    const uint32_t *utb = (TK != TK_CT32 && (((vb >> 1) ^ (vb >> 2)) & 1u)) ? ux1 : ux;
    uint32_t c00 = gs_tk_fetch(d, TK, (rba + uta[ua]) & TL->mask);
    uint32_t c10 = gs_tk_fetch(d, TK, (rba + uta[ub]) & TL->mask);
    uint32_t c01 = gs_tk_fetch(d, TK, (rbb + utb[ua]) & TL->mask);
    uint32_t c11 = gs_tk_fetch(d, TK, (rbb + utb[ub]) & TL->mask);
    return gs_bilerp(c00, c10, c01, c11, wu, wv);
}

/* Triangle in 12.4 space; pixel (x, y) sampled at (x*16, y*16); top-left fill rule.
 * v0, v1, v2 are already wound counter-clockwise (positive area); vlast gives the flat colour. */
GS_FI void gs_tri_rows(const GsDraw *dp, const GsVtx *pv0, const GsVtx *pv1, const GsVtx *pv2, uint32_t flat_rgba,
                       int bk, int bn, GsWStat *wsp, const int TK, const int BIL) {
    const GsDraw dl = *dp, *d = &dl;
    GsWStat wl = { { 0, 0 } }, *ws = &wl;
    GsVtx v0 = *pv0, v1 = *pv1, v2 = *pv2;
    int64_t area = edge_fn(v0.x, v0.y, v1.x, v1.y, v2.x, v2.y);
    int32_t minx, maxx, miny, maxy;
    gs_tri_bounds(d, &v0, &v1, &v2, &minx, &maxx, &miny, &maxy);
    if (minx > maxx || miny > maxy) return;
    int textured = d->textured, use_uv = d->use_uv, gouraud = d->gouraud;
    float inv_area = 1.0f / (float)area;
    double inv_area_d = 1.0 / (double)area;
    int zflat = (v0.z == v1.z && v1.z == v2.z);
    int fge = d->fge;
    const GsLayout *FL = &g_lay[d->flay], *ZL = &g_lay[d->zlay];
    const uint32_t *fxt = g_fxt[d->flay], *zxt = g_fxt[d->zlay];
    const uint32_t vm = GS_VRAM_SIZE - 1u;
    const GsLayout *TL = (TK != TK_GEN) ? &g_lay[d->tlay_id] : NULL;
    uint64_t cnt = 0;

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
        if (!gs_band_row(y, bk, bn)) continue;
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
                int64_t n = C, dd = -A, b;
                b = (n >= 0) ? n / dd : -((-n + dd - 1) / dd);
                if (b < xr) xr = b;
            } else if (C < 0) {
                xr = xl - 1;
            }
        }
        if (xl > xr) continue;
        int scan_skip = d->scanmsk >= 2u && (uint32_t)(y & 1) == (d->scanmsk & 1u);
        uint32_t frow = gs_lay_row(FL, d->fbase, d->fbwe, (uint32_t)y);
        uint32_t zrow = gs_lay_row(ZL, d->zbase, d->fbwe, (uint32_t)y);
        int64_t w0 = edge_fn(v1.x, v1.y, v2.x, v2.y, (int32_t)xl * 16, y * 16);
        int64_t w1 = edge_fn(v2.x, v2.y, v0.x, v0.y, (int32_t)xl * 16, y * 16);
        int64_t w2 = edge_fn(v0.x, v0.y, v1.x, v1.y, (int32_t)xl * 16, y * 16);
        for (int32_t x = (int32_t)xl; x <= (int32_t)xr; x++, w0 += Ax[0], w1 += Ax[1], w2 += Ax[2]) {
            if (w0 + bias[0] < 0 || w1 + bias[1] < 0 || w2 + bias[2] < 0) continue;
            cnt++;
            if (scan_skip) continue;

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

            uint32_t fo = (frow + fxt[x]) & vm, zo = (zrow + zxt[x]) & vm;
            GsPx p;
            if (!gs_px_pre(d, &p, x, fo, zo, z)) continue;

            uint32_t col = flat_rgba;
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
                    tu = (b0 * v0.s + b1 * v1.s + b2 * v2.s) * inv_q * (float)d->tw;
                    tv = (b0 * v0.t + b1 * v1.t + b2 * v2.t) * inv_q * (float)d->th;
                }
            }
            uint32_t tc = textured ? gs_tk_sample(d, TL, ws, TK, BIL, tu, tv) : 0u;
            gs_px_post(d, &p, x, y, fo, zo, col, tc, fog);
        }
    }
    wsp->bil[0] += wl.bil[0]; wsp->bil[1] += wl.bil[1];
    if (d->stat && cnt) InterlockedAdd64((volatile LONG64 *)&d->stat->px, (LONG64)cnt);
}

static void gs_rs_tri(const GsDraw *d, const GsVtx *v0, const GsVtx *v1, const GsVtx *v2, uint32_t flat,
                      int bk, int bn, GsWStat *ws) {
    if (d->simd) { g_gs8_tri[gs_draw_tk(d) * 2 + (d->bilinear ? 1 : 0)](d, v0, v1, v2, flat, bk, bn, ws); return; }
    switch (gs_draw_tk(d) * 2 + (d->bilinear ? 1 : 0)) {
        case TK_CT32 * 2:     gs_tri_rows(d, v0, v1, v2, flat, bk, bn, ws, TK_CT32, 0); break;
        case TK_CT32 * 2 + 1: gs_tri_rows(d, v0, v1, v2, flat, bk, bn, ws, TK_CT32, 1); break;
        case TK_T8 * 2:       gs_tri_rows(d, v0, v1, v2, flat, bk, bn, ws, TK_T8, 0); break;
        case TK_T8 * 2 + 1:   gs_tri_rows(d, v0, v1, v2, flat, bk, bn, ws, TK_T8, 1); break;
        case TK_T4 * 2:       gs_tri_rows(d, v0, v1, v2, flat, bk, bn, ws, TK_T4, 0); break;
        case TK_T4 * 2 + 1:   gs_tri_rows(d, v0, v1, v2, flat, bk, bn, ws, TK_T4, 1); break;
        default:              gs_tri_rows(d, v0, v1, v2, flat, bk, bn, ws, TK_GEN, 0); break;
    }
}

static void gs_rs_point(const GsDraw *d, const GsVtx *v, int bk, int bn, GsWStat *ws) {
    int32_t px = (v->x + 8) >> 4, py = (v->y + 8) >> 4;
    if (!gs_band_row(py, bk, bn)) return;
    float tu = 0, tv = 0;
    if (d->textured) gs_vtx_tex(d, v, v->q, &tu, &tv);
    if (d->stat) InterlockedIncrement64((volatile LONG64 *)&d->stat->px);
    gs_pixel_xy(d, ws, px, py, v->z, v->rgba, tu, tv, v->f);
}

static inline int gs_d_in_scissor(const GsDraw *d, int32_t x, int32_t y) {
    return x >= d->sc_x0 && x <= d->sc_x1 && y >= d->sc_y0 && y <= d->sc_y1;
}

/* DDA line, last pixel excluded; attributes interpolated linearly (perspective-correct STQ). */
static void gs_rs_line(const GsDraw *d, const GsVtx *pv0, const GsVtx *pv1, int bk, int bn, GsWStat *ws) {
    GsVtx v0 = *pv0, v1 = *pv1;
    int32_t lx0 = (v0.x + 8) >> 4, ly0 = (v0.y + 8) >> 4;
    int32_t dx = ((v1.x + 8) >> 4) - lx0, dy = ((v1.y + 8) >> 4) - ly0;
    int32_t adx = dx < 0 ? -dx : dx, ady = dy < 0 ? -dy : dy;
    int32_t n = adx > ady ? adx : ady;
    if (n == 0) return;
    float inv_n = 1.0f / (float)n;
    uint64_t cnt = 0;
    for (int32_t i = 0; i < n; i++) {
        float t = (float)i * inv_n, t0 = 1.0f - t;
        int32_t x = lx0 + (int32_t)lrintf((float)dx * t);
        int32_t y = ly0 + (int32_t)lrintf((float)dy * t);
        if (!gs_d_in_scissor(d, x, y)) continue;
        if (!gs_band_row(y, bk, bn)) continue;
        uint32_t z = (uint32_t)((double)v0.z + ((double)v1.z - (double)v0.z) * (double)t);
        uint32_t col = v1.rgba;
        if (d->gouraud) {
            col = 0;
            for (int sh = 0; sh < 32; sh += 8) {
                uint32_t ch = (uint32_t)(t0 * (float)((v0.rgba >> sh) & 0xFFu) + t * (float)((v1.rgba >> sh) & 0xFFu));
                col |= (ch & 0xFFu) << sh;
            }
        }
        uint32_t fog = (uint32_t)(t0 * (float)v0.f + t * (float)v1.f) & 0xFFu;
        float tu = 0, tv = 0;
        if (d->textured) {
            if (d->use_uv) {
                tu = t0 * v0.u + t * v1.u;
                tv = t0 * v0.v + t * v1.v;
            } else {
                float q = t0 * v0.q + t * v1.q;
                float iq = (q != 0.0f) ? 1.0f / q : 1.0f;
                tu = (t0 * v0.s + t * v1.s) * iq * (float)d->tw;
                tv = (t0 * v0.t + t * v1.t) * iq * (float)d->th;
            }
        }
        cnt++;
        gs_pixel_xy(d, ws, x, y, z, col, tu, tv, fog);
    }
    if (d->stat && cnt) InterlockedAdd64((volatile LONG64 *)&d->stat->px, (LONG64)cnt);
}

/* ---- Rasterizer threads ---------------------------------------------------------------------
 * MOH_GS_THREADS=<n> (default: see gs_threads_init; 0 or 1 = rasterize on the GS thread). Primitives
 * are queued with a snapshot of their state; every worker walks the whole queue in order and
 * draws only the rows it owns, so per pixel the primitive order is the same as drawing serially.
 * The queue is drained (gs_barrier) before anything that reads or writes VRAM outside the
 * rasterizer (uploads, local copies, CLUT loads, display read-out), and when a primitive reads
 * (texture) or writes (frame/Z through a different address mapping) a VRAM page that a queued
 * primitive writes, or writes a page a queued primitive reads. A primitive that reads its own
 * output, or whose frame and Z share a page, is drawn alone on the GS thread.
 * Rounding: the EE thread runs with round-toward-zero and VU1 (PATH1) with round-to-nearest, and
 * texture coordinates depend on it, so each draw carries its submitter's MXCSR to the workers. */
enum { CMD_POINT, CMD_LINE, CMD_TRI, CMD_SPRITE };
typedef struct {
    const GsDraw *d;
    uint32_t kind, flat;
    GsVtx v[3];
} GsCmd;

#ifndef GS_QCAP /* tools/test/gsfuzz.py also tests tiny limits */
#define GS_QCAP      16384u
#define GS_ARENA_CAP (2u << 20)
#endif
static GsCmd   *g_q;
static uint16_t *g_q_mask;             /* bit k: the command has rows of worker k */
static uint32_t g_qn;                  /* commands in the current batch ... */
static uint32_t g_qn_pub;              /* ... and how many of them the workers have been told about */
#define GS_PUBLISH_CMDS 32u            /* publish in groups: waking and signalling per primitive is slow */
static uint32_t g_q_last_ver;          /* g_d_ver of g_q_last_d */
static int      g_q_last_full;         /* its whole texture is marked in g_pg_rd */
static uint8_t *g_arena;
static uint32_t g_arena_used;
static const GsDraw *g_q_last_d;       /* newest snapshot in the arena ... */
static GsDraw   g_q_last_src;          /* ... and the g_d it was taken from */
static int      g_nworkers = -1;
static volatile LONG g_q_pub, g_q_epoch, g_q_sig, g_q_sleepers, g_q_prod_wait, g_q_quit;
static HANDLE   g_worker_h[GS_MAX_WORKERS];
#ifdef GS_TEST_HOOKS
/* Race test (tools/gsreplay.c -sim): no threads; the batch is drawn at the barrier, one worker
 * after the other (1 = ascending, 2 = descending). Any missing barrier or any dependence between
 * rows of different workers then changes the output deterministically. */
static int      g_q_sim = 0;
#endif
typedef struct { volatile LONG64 done; char pad[56]; } GsWDone;
static GsWDone  g_wdone[GS_MAX_WORKERS];
static SRWLOCK  g_q_lock = SRWLOCK_INIT;
static CONDITION_VARIABLE g_q_cv = CONDITION_VARIABLE_INIT, g_q_done_cv = CONDITION_VARIABLE_INIT;
/* VRAM page hazard tracking for the queued batch */
static uint32_t g_pg_wsig[512];        /* gs_map_sig of the queued primitives that write it (0 = none) */
static uint8_t  g_pg_rd[512];          /* read as texture by a queued primitive */
static uint8_t  g_pg_upl[512];         /* destination of the active HWREG upload */
static int      g_upl_all = 0;         /* upload rectangle too large to track: every page */
static uint64_t g_q_stat_barrier = 0, g_q_stat_serial = 0;

static void gs_raster_cmd(const GsCmd *c, int bk, int bn, GsWStat *ws) {
    switch (c->kind) {
        case CMD_SPRITE: gs_rs_sprite(c->d, &c->v[0], &c->v[1], bk, bn, ws); break;
        case CMD_TRI:    gs_rs_tri(c->d, &c->v[0], &c->v[1], &c->v[2], c->flat, bk, bn, ws); break;
        case CMD_LINE:   gs_rs_line(c->d, &c->v[0], &c->v[1], bk, bn, ws); break;
        default:         gs_rs_point(c->d, &c->v[0], bk, bn, ws); break;
    }
}

#ifdef GS_TEST_HOOKS
/* gsreplay -cmp: draw every primitive with the AVX2 and the scalar code and stop at the first
 * difference in VRAM (GS thread only, MOH_GS_THREADS=0; slow). */
static int g_q_cmp = 0;
static void gs_raster_cmp(const GsCmd *c, GsWStat *ws) {
    static uint8_t *before, *simd;
    static uint64_t n;
    if (!before) { before = malloc(GS_VRAM_SIZE); simd = malloc(GS_VRAM_SIZE); }
    n++;
    GsDraw ds = *c->d;
    GsCmd cs = *c;
    ds.simd = 0; cs.d = &ds;
    memcpy(before, g_vram, GS_VRAM_SIZE);
    gs_raster_cmd(c, 0, 1, ws);
    memcpy(simd, g_vram, GS_VRAM_SIZE);
    memcpy(g_vram, before, GS_VRAM_SIZE);
    gs_raster_cmd(&cs, 0, 1, ws);
    if (!memcmp(simd, g_vram, GS_VRAM_SIZE)) return;
    uint32_t bad = 0, first = 0;
    for (uint32_t i = 0; i < GS_VRAM_SIZE; i += 4) if (memcmp(simd + i, g_vram + i, 4)) { if (!bad++) first = i; }
    const GsDraw *d = c->d;
    printf("CMP: primitive %llu kind %u: %u words differ, first at 0x%X: before %08X simd %08X scalar %08X\n", (unsigned long long)n,
           c->kind, bad, first, *(uint32_t *)(before + first), *(uint32_t *)(simd + first), *(uint32_t *)(g_vram + first));
    printf("  fb %u bp=%X msk=%08X z fmt=%u bp=%X zte=%d tst=%u wr=%d tex=%d psm=%X %dx%d wrap=%u,%u bil=%d tfx=%u tcc=%u uv=%d ate=%d,%u,%u,%u date=%d,%u abe=%d %u%u%u%u fix=%u pabe=%d clamp=%d fba=%d fge=%d g=%d csr=%X\n",
           d->fb_fmt, d->fb_bp, d->fbmsk, d->z_fmt, d->z_bp, d->zte, d->ztst, d->zwrite, d->textured, d->tpsm, d->tw, d->th, d->wms, d->wmt,
           d->bilinear, d->tfx, d->tcc, d->use_uv, d->ate, d->atst, d->aref, d->afail, d->date, d->datm, d->abe, d->asel, d->bsel, d->csel, d->dsel,
           d->fix, d->pabe, d->colclamp, d->fba, d->fge, d->gouraud, d->csr);
    for (int i = 0; i < 3; i++) printf("  v%d %d,%d z=%u rgba=%08X uv=%g,%g stq=%g,%g,%g f=%u\n", i, c->v[i].x, c->v[i].y, c->v[i].z, c->v[i].rgba,
                                       c->v[i].u, c->v[i].v, c->v[i].s, c->v[i].t, c->v[i].q, c->v[i].f);
    exit(4);
}
#endif

#define GS_ACQ(v) __atomic_load_n(&(v), __ATOMIC_ACQUIRE)

static DWORD WINAPI gs_worker_main(LPVOID param) {
    int k = (int)(intptr_t)param;
    const char *sp = getenv("MOH_GS_SPIN"); /* idle spins before a worker sleeps */
    const int s_spin = sp && *sp ? atoi(sp) : 1000;
    uint32_t csr = _mm_getcsr() & 0xFFC0u;
    LONG e = -1;
    LONG i = 0;
    for (;;) {
        LONG s = GS_ACQ(g_q_sig);
        LONG ce = GS_ACQ(g_q_epoch);
        LONG n = GS_ACQ(g_q_pub);
        if (GS_ACQ(g_q_epoch) != ce) continue; /* batch reset while reading: retry */
        if (ce != e) { e = ce; i = 0; }
        if (i < n) {
            for (; i < n; i++) {
                if (!(g_q_mask[i] >> k & 1u)) continue;
                const GsCmd *c = &g_q[i];
                if (c->d->csr != csr) { csr = c->d->csr; _mm_setcsr(csr); }
                gs_raster_cmd(c, k, g_nworkers, &g_wstat[k]);
            }
            continue;
        }
        InterlockedExchange64(&g_wdone[k].done, ((LONG64)e << 32) | (LONG64)(uint32_t)i);
        if (g_q_prod_wait) {
            AcquireSRWLockExclusive(&g_q_lock);
            ReleaseSRWLockExclusive(&g_q_lock);
            WakeAllConditionVariable(&g_q_done_cv);
        }
        if (GS_ACQ(g_q_quit)) return 0;
        for (int spin = 0; spin < s_spin && g_q_sig == s; spin++) YieldProcessor();
        if (g_q_sig != s) continue;
        InterlockedIncrement(&g_q_sleepers);
        AcquireSRWLockExclusive(&g_q_lock);
        while (g_q_sig == s) SleepConditionVariableSRW(&g_q_cv, &g_q_lock, INFINITE, 0);
        ReleaseSRWLockExclusive(&g_q_lock);
        InterlockedDecrement(&g_q_sleepers);
    }
}

static void gs_wake_workers(void) {
    InterlockedIncrement(&g_q_sig);
    if (g_q_sleepers) {
        AcquireSRWLockExclusive(&g_q_lock);
        ReleaseSRWLockExclusive(&g_q_lock);
        WakeAllConditionVariable(&g_q_cv);
    }
}

static void gs_threads_init(void) {
    if (g_nworkers >= 0) return;
    const char *e = getenv("MOH_GS_THREADS");
    int n;
    if (e && *e) n = atoi(e);
    else { SYSTEM_INFO si; GetSystemInfo(&si); n = (int)si.dwNumberOfProcessors / 2; if (n > 4) n = 4; }
    if (n > GS_MAX_WORKERS) n = GS_MAX_WORKERS;
    if (n <= 1) { g_nworkers = 0; return; }
    g_q = (GsCmd *)malloc(sizeof(GsCmd) * GS_QCAP);
    g_arena = (uint8_t *)malloc(GS_ARENA_CAP);
    g_q_mask = (uint16_t *)malloc(sizeof(uint16_t) * GS_QCAP);
    if (!g_q || !g_arena || !g_q_mask) { g_nworkers = 0; return; }
#ifdef GS_TEST_HOOKS
    if (g_q_sim) { g_nworkers = n; return; }
#endif
    /* Workers read g_nworkers only after a command is published, so it is set to the number that
     * really started (the band ownership depends on it). */
    int started = 0;
    for (int k = 0; k < n; k++) {
        g_wdone[k].done = -1;
        HANDLE h = CreateThread(NULL, 0, gs_worker_main, (LPVOID)(intptr_t)k, 0, NULL);
        if (!h) break;
        g_worker_h[started++] = h;
    }
    n = started;
    g_nworkers = n;
    printf("[GS] %d rasterizer threads\n", n);
}

/* Finish the queue and join the workers. GS thread only; the next draw starts them again. */
void gs_shutdown(void) {
    gs_barrier();
    if (g_nworkers > 0 && g_worker_h[0]) {
        InterlockedExchange(&g_q_quit, 1);
        gs_wake_workers();
        for (int k = 0; k < g_nworkers; k++) {
            WaitForSingleObject(g_worker_h[k], INFINITE);
            CloseHandle(g_worker_h[k]);
            g_worker_h[k] = NULL;
        }
        InterlockedExchange(&g_q_quit, 0);
    }
    free(g_q); free(g_arena); free(g_q_mask);
    g_q_mask = NULL;
    g_q = NULL; g_arena = NULL;
    g_nworkers = -1;
}

static void gs_publish(void) {
    if (g_qn_pub == g_qn) return;
    g_qn_pub = g_qn;
    InterlockedExchange(&g_q_pub, (LONG)g_qn);
    gs_wake_workers();
}

/* Wait until the workers have drawn every queued primitive, then start a new batch. */
static void gs_barrier(void) {
    if (g_nworkers <= 0 || g_qn == 0) return;
#ifdef GS_TEST_HOOKS
    if (g_q_sim) {
        unsigned saved = _mm_getcsr();
        for (int i = 0; i < g_nworkers; i++) {
            int k = (g_q_sim == 2) ? g_nworkers - 1 - i : i;
            for (uint32_t j = 0; j < g_qn; j++) {
                if (!(g_q_mask[j] >> k & 1u)) continue;
                _mm_setcsr(g_q[j].d->csr);
                gs_raster_cmd(&g_q[j], k, g_nworkers, &g_wstat[k]);
            }
        }
        _mm_setcsr(saved);
        goto drained;
    }
#endif
    gs_publish();
    LONG64 want = ((LONG64)g_q_epoch << 32) | (LONG64)g_qn;
    InterlockedExchange(&g_q_prod_wait, 1);
    for (int spin = 0;; spin++) {
        int all = 1;
        for (int k = 0; k < g_nworkers; k++) if (GS_ACQ(g_wdone[k].done) != want) { all = 0; break; }
        if (all) break;
        if (spin < 2000) { YieldProcessor(); continue; }
        AcquireSRWLockExclusive(&g_q_lock);
        all = 1;
        for (int k = 0; k < g_nworkers; k++) if (GS_ACQ(g_wdone[k].done) != want) { all = 0; break; }
        if (!all) SleepConditionVariableSRW(&g_q_done_cv, &g_q_lock, 1, 0);
        ReleaseSRWLockExclusive(&g_q_lock);
    }
    InterlockedExchange(&g_q_prod_wait, 0);
#ifdef GS_TEST_HOOKS
drained:
#endif
    InterlockedExchange(&g_q_pub, 0);
    InterlockedIncrement(&g_q_epoch);
    g_qn = g_qn_pub = 0;
    g_arena_used = 0;
    g_q_last_d = NULL;
    g_pal_fresh = 1;
    memset(g_pg_wsig, 0, sizeof g_pg_wsig);
    memset(g_pg_rd, 0, sizeof g_pg_rd);
    g_q_stat_barrier++;
}

/* Address mapping of a frame/Z page: two primitives (or a frame and a Z buffer) that write the same
 * page with the same signature put the same (x, y) at the same address, so rows owned by different
 * workers cannot collide. The page row r is part of it: a buffer that wraps around VRAM, or a Z
 * write at x >= the buffer width, puts two different y in one page. */
static uint32_t gs_map_sig(uint32_t bp_blk, uint32_t bwe, int l) {
    return 1u + ((bp_blk & 0x3FFFu) | ((bwe & 0x3Fu) << 14) | ((uint32_t)l << 20));
}
#define GS_SIG_ROW(r) ((uint32_t)(r) << 24)

/* Page list of a rectangle [x0, x1] x [y0, y1] of a buffer (base in blocks, layout l, width bwe);
 * with sig != NULL also the gs_map_sig of each page. */
#define GS_PG_MAX 1100
static int gs_pages_rect(uint32_t bp_blk, int l, uint32_t bwe, int32_t x0, int32_t y0, int32_t x1, int32_t y1,
                         uint16_t *out, uint32_t *sig) {
    const GsLayout *L = &g_lay[l];
    uint32_t pg0 = bp_blk >> 5, sbase = sig ? gs_map_sig(bp_blk, bwe, l) : 0u;
    int n = 0;
    int extra = (bp_blk & 31u) != 0u;
    uint32_t r0 = (uint32_t)y0 >> L->phs, r1 = (uint32_t)y1 >> L->phs;
    uint32_t c0 = (uint32_t)x0 >> L->pws, c1 = (uint32_t)x1 >> L->pws;
    if ((uint64_t)(r1 - r0 + 1) * (c1 - c0 + 1) * (extra ? 2u : 1u) > GS_PG_MAX) return -1;
    for (uint32_t r = r0; r <= r1; r++)
        for (uint32_t c = c0; c <= c1; c++) {
            uint32_t p = pg0 + r * bwe + c;
            if (sig) sig[n] = sbase + GS_SIG_ROW(r);
            out[n++] = (uint16_t)(p & 511u);
            if (extra) {
                if (sig) sig[n] = sbase + GS_SIG_ROW(r);
                out[n++] = (uint16_t)((p + 1u) & 511u);
            }
        }
    return n;
}

/* Texel range a sprite can sample along one axis: [lo, hi] (inclusive), wrap mode applied. */
static int32_t gs_tex_full_hi(uint32_t mode, int32_t size, int32_t mn, int32_t mx) {
    int32_t full_hi = size - 1;
    if (mode >= 2u) { int32_t m = mn | mx; if (m > full_hi) full_hi = m; }
    return full_hi;
}
static void gs_tex_range(float a, float b, int bil, uint32_t mode, int32_t size, int32_t mn, int32_t mx,
                         int32_t *lo, int32_t *hi) {
    *lo = 0; *hi = gs_tex_full_hi(mode, size, mn, mx);
    float fl = a < b ? a : b, fh = a < b ? b : a;
    if (!(fl > -1.0e6f && fh < 1.0e6f)) return; /* NaN / huge */
    int32_t il, ih;
    if (bil) { il = gs_floor_i(fl - 0.5f); ih = gs_floor_i(fh - 0.5f) + 1; }
    else     { il = gs_floor_i(fl); ih = gs_floor_i(fh); }
    if (mode == 0u) { if (il >= 0 && ih < size) { *lo = il; *hi = ih; } }
    else if (mode == 1u) {
        *lo = il < 0 ? 0 : (il >= size ? size - 1 : il);
        *hi = ih < 0 ? 0 : (ih >= size ? size - 1 : ih);
    } else if (mode == 2u && mn <= mx) {
        *lo = il < mn ? mn : (il > mx ? mx : il);
        *hi = ih < mn ? mn : (ih > mx ? mx : ih);
    }
}

/* ---- MOH_GS_TEXCHECK=1: texture completeness check -------------------------------------------
 * Remembers which transfer (or draw) last wrote every 256-byte VRAM block. Each textured draw is
 * checked against it: "never" = blocks nothing has written since boot, "foreign" = blocks whose
 * last upload had another pixel format class (stale data of an evicted texture). Every distinct
 * texture is reported once per problem kind ([TEXCHK] lines), with running totals
 * every 100000 textured draws. */
static int g_txc_on = -1;
static uint8_t  g_txc_kind[16384];   /* 0 never, 1 drawn, 2 + layout uploaded */
static uint32_t g_txc_dbp[16384];
static uint64_t g_txc_draws, g_txc_never, g_txc_foreign;
static int gs_txc_enabled(void) {
    if (g_txc_on < 0) { const char *e = getenv("MOH_GS_TEXCHECK"); g_txc_on = (e && *e && *e != '0'); }
    return g_txc_on;
}
static void gs_txc_upload(int l, uint32_t bwe) {
    uint32_t base = g_dbp * (l == LAY_4 ? 512u : 256u);
    for (uint32_t y = g_dsay & ~7u; y < g_dsay + g_rrh; y += 8)
        for (uint32_t x = g_dsax & ~7u; x < g_dsax + g_rrw; x += 8) {
            uint32_t b = (gs_lay_addr(&g_lay[l], base, bwe, x, y) >> (l == LAY_4 ? 9 : 8)) & 16383u;
            g_txc_kind[b] = (uint8_t)(2 + l);
            g_txc_dbp[b] = g_dbp;
        }
}
static void gs_txc_draw(const GsDraw *d, int32_t u0, int32_t v0, int32_t u1, int32_t v1, const uint16_t *fp, int nf) {
    if (d->textured && d->tlay_id >= 0) {
        int l = d->tlay_id;
        uint32_t never = 0, foreign = 0, n = 0, fdbp = 0; int fk = 0;
        for (int32_t v = v0 & ~7; v <= v1; v += 8)
            for (int32_t u = u0 & ~7; u <= u1; u += 8) {
                uint32_t b = (gs_lay_addr(&g_lay[l], d->tbase, d->tbwe, (uint32_t)u, (uint32_t)v) >> (l == LAY_4 ? 9 : 8)) & 16383u;
                int k = g_txc_kind[b];
                n++;
                if (k == 0) never++;
                else if (k >= 2 && k != 2 + l && l != LAY_32) { foreign++; fk = k - 2; fdbp = g_txc_dbp[b]; }
            }
        g_txc_draws++;
        if (never) g_txc_never++;
        if (foreign) g_txc_foreign++;
        if (g_txc_draws % 100000u == 0)
            printf("[TEXCHK] totals: %llu textured draws, %llu with never-written blocks, %llu with foreign-format blocks\n",
                   (unsigned long long)g_txc_draws, (unsigned long long)g_txc_never, (unsigned long long)g_txc_foreign);
        if (never || foreign) {
            static struct { uint32_t tbp, key; } seen[4096]; static int ns;
            uint32_t key = d->tpsm | (uint32_t)d->tw << 8 | (uint32_t)d->th << 20 | (never ? 0x40u : 0u);
            int i;
            for (i = 0; i < ns; i++) if (seen[i].tbp == d->tbp && seen[i].key == key) break;
            if (i == ns && ns < 4096) {
                seen[ns].tbp = d->tbp; seen[ns++].key = key;
                printf("[TEXCHK] kick=%llu tbp=0x%X tbw=%u psm=0x%X %dx%d uv=%d,%d..%d,%d fbp=0x%X blocks=%u never=%u foreign=%u (last upload layout %d dbp=0x%X)\n",
                       (unsigned long long)g_gif_kicks, d->tbp, d->tbw, d->tpsm, d->tw, d->th, u0, v0, u1, v1,
                       d->fb_bp / 32u, n, never, foreign, fk, fdbp);
            }
        }
    }
    for (int i = 0; i < nf; i++) memset(&g_txc_kind[(uint32_t)fp[i] * 32u], 1, 32);
}

/* Queue (or draw) one primitive with the state in g_d. bx0..by1: inclusive pixel bounds after
 * scissor (used for hazard pages). */
/* Script command "raster 0": drop draws (uploads and register state still run) to fast-forward
 * headless runs through menus and loading screens. */
static volatile int g_gs_raster = 1;
void gs_set_raster(int on) { g_gs_raster = on; }

static void gs_enqueue(const GsCmd *cmd, int32_t bx0, int32_t by0, int32_t bx1, int32_t by1) {
    uint32_t b0 = (uint32_t)by0 >> 3, nb = ((uint32_t)by1 >> 3) - b0 + 1u, n = (uint32_t)g_nworkers, m = 0;
    if (nb >= n) m = 0xFFFFu;
    else for (uint32_t i = 0; i < nb; i++) m |= 1u << ((b0 + i) % n); /* gs_band_row */
    g_q_mask[g_qn] = (uint16_t)m;
    g_q[g_qn++] = *cmd;
    if (g_qn - g_qn_pub >= GS_PUBLISH_CMDS || (int64_t)(bx1 - bx0) * (by1 - by0) > 2048) gs_publish();
}

static void gs_submit(int kind, const GsVtx *a, const GsVtx *b, const GsVtx *c, uint32_t flat,
                      int32_t bx0, int32_t by0, int32_t bx1, int32_t by1) {
    if (!g_gs_raster) return;
    gs_threads_init();
    GsCmd cmd;
    cmd.kind = (uint32_t)kind; cmd.flat = flat;
    cmd.v[0] = *a; if (b) cmd.v[1] = *b; if (c) cmd.v[2] = *c;
    if (g_nworkers <= 0 && !g_d.simd && !gs_txc_enabled()) {
        cmd.d = &g_d;
#ifdef GS_TEST_HOOKS
        if (g_q_cmp && g_d.simd) { gs_raster_cmp(&cmd, &g_wstat[GS_MAX_WORKERS]); return; }
#endif
        gs_raster_cmd(&cmd, 0, 1, &g_wstat[GS_MAX_WORKERS]);
        return;
    }
    const GsDraw *d = &g_d;
    static uint16_t fp[GS_PG_MAX], zp[GS_PG_MAX], tp[GS_PG_MAX];
    static uint32_t fsig[GS_PG_MAX], zsig[GS_PG_MAX];
    int nf = 0, nz = 0, nt = 0, serial = 0;
    /* Same state as the previous queued primitive (strips): its texture pages are marked already and
     * no queued primitive writes them, so only the frame and Z pages need checking. */
    int same = g_nworkers > 0 && g_q_last_d && g_q_last_full && g_q_last_ver == g_d_ver && !g_pal_fresh &&
               !g_trx_active && g_qn < GS_QCAP && !gs_txc_enabled();
    if ((!d->fb_off || d->date) && d->fbw != 0) {
        int32_t fx1 = bx1 < (int32_t)d->fb_wpx - 1 ? bx1 : (int32_t)d->fb_wpx - 1;
        if (fx1 >= bx0) nf = gs_pages_rect(d->fb_bp, d->flay, d->fbwe, bx0, by0, fx1, by1, fp, fsig);
    }
    if (d->zte && (d->ztst >= 2u || d->zwrite))
        nz = gs_pages_rect(d->z_bp, d->zlay, d->fbwe, bx0, by0, bx1, by1, zp, zsig);
    if (same && nf >= 0 && nz >= 0 && nf * nz <= 64) {
        int ok = 1;
        for (int i = 0; i < nf; i++) if ((g_pg_wsig[fp[i]] && g_pg_wsig[fp[i]] != fsig[i]) || g_pg_rd[fp[i]]) ok = 0;
        for (int i = 0; i < nz; i++) if ((g_pg_wsig[zp[i]] && g_pg_wsig[zp[i]] != zsig[i]) || g_pg_rd[zp[i]]) ok = 0;
        for (int i = 0; i < nf && ok; i++) {
            for (int j = 0; j < nz; j++) if (fp[i] == zp[j] && fsig[i] != zsig[j]) ok = 0;
            for (int j = 0; j < i; j++)  if (fp[i] == fp[j] && fsig[i] != fsig[j]) ok = 0;
        }
        for (int i = 1; i < nz && ok; i++) for (int j = 0; j < i; j++) if (zp[i] == zp[j] && zsig[i] != zsig[j]) ok = 0;
        if (ok) {
            for (int i = 0; i < nf; i++) g_pg_wsig[fp[i]] = fsig[i];
            for (int i = 0; i < nz; i++) g_pg_wsig[zp[i]] = zsig[i];
            cmd.d = g_q_last_d;
            gs_enqueue(&cmd, bx0, by0, bx1, by1);
            return;
        }
    }
    if (d->textured && d->tlay_id >= 0) {
        int32_t u0 = 0, u1 = gs_tex_full_hi(d->wms, d->tw, d->minu, d->maxu);
        int32_t v0 = 0, v1 = gs_tex_full_hi(d->wmt, d->th, d->minv, d->maxv);
        if (kind == CMD_SPRITE) {
            GsSpriteSetup s;
            gs_sprite_setup(d, a, b, &s);
            float ua = s.tu0 + s.du * ((float)s.x0 - s.ox), ub = s.tu0 + s.du * ((float)(s.x1 - 1) - s.ox);
            float va = s.tv0 + s.dv * ((float)s.y0 - s.oy), vb = s.tv0 + s.dv * ((float)(s.y1 - 1) - s.oy);
            gs_tex_range(ua, ub, d->bilinear, d->wms, d->tw, d->minu, d->maxu, &u0, &u1);
            gs_tex_range(va, vb, d->bilinear, d->wmt, d->th, d->minv, d->maxv, &v0, &v1);
        }
        nt = gs_pages_rect(d->tbp, d->tlay_id, d->tbwe, u0, v0, u1, v1, tp, NULL);
        if (gs_txc_enabled()) gs_txc_draw(d, u0, v0, u1, v1, fp, nf > 0 ? nf : 0);
    } else if (gs_txc_enabled()) gs_txc_draw(d, 0, 0, 0, 0, fp, nf > 0 ? nf : 0);
    if (nf < 0 || nz < 0 || nt < 0) serial = 1;
    int need = 0;
    if (!serial) {
        static uint32_t s_stamp[512], s_sig[512], s_id; /* pages this primitive writes */
        s_id++;
        for (int i = 0; i < nf + nz; i++) {
            uint32_t p = i < nf ? fp[i] : zp[i - nf], sg = i < nf ? fsig[i] : zsig[i - nf];
            if ((g_pg_wsig[p] && g_pg_wsig[p] != sg) || g_pg_rd[p]) need = 1;
            if (s_stamp[p] != s_id) { s_stamp[p] = s_id; s_sig[p] = sg; }
            else if (s_sig[p] != sg) serial = 1;
        }
        for (int i = 0; i < nt; i++) {
            uint32_t p = tp[i];
            if (g_pg_wsig[p]) need = 1;
            if (s_stamp[p] == s_id) serial = 1;
        }
        if (g_trx_active) {
            for (int i = 0; i < nf && !serial; i++) if (g_upl_all || g_pg_upl[fp[i]]) serial = 1;
            for (int i = 0; i < nz && !serial; i++) if (g_upl_all || g_pg_upl[zp[i]]) serial = 1;
            for (int i = 0; i < nt && !serial; i++) if (g_upl_all || g_pg_upl[tp[i]]) serial = 1;
        }
    }
    if (serial || g_nworkers <= 0) {
        gs_barrier();
        if (serial) {
            g_q_stat_serial++;
            g_d.simd = 0; /* it may read its own output: keep the pixel order */
            g_d_valid = 0;
        }
        cmd.d = &g_d;
#ifdef GS_TEST_HOOKS
        if (g_q_cmp && g_d.simd) { gs_raster_cmp(&cmd, &g_wstat[GS_MAX_WORKERS]); return; }
#endif
        gs_raster_cmd(&cmd, 0, 1, &g_wstat[GS_MAX_WORKERS]);
        return;
    }
    /* Barrier before the pages are marked: it clears the marks. */
    uint32_t snap = (uint32_t)((sizeof(GsDraw) + 15u) & ~15u), snap_all = snap + 1024u;
    if (need || g_qn >= GS_QCAP || g_arena_used + snap_all > GS_ARENA_CAP) gs_barrier();
    for (int i = 0; i < nf; i++) g_pg_wsig[fp[i]] = fsig[i];
    for (int i = 0; i < nz; i++) g_pg_wsig[zp[i]] = zsig[i];
    for (int i = 0; i < nt; i++) g_pg_rd[tp[i]] = 1;
    /* Snapshot the draw state (shared with the previous primitive when unchanged). */
    if (!g_q_last_d || g_pal_fresh || memcmp(&g_q_last_src, &g_d, sizeof g_d) != 0) {
        GsDraw *nd = (GsDraw *)(g_arena + g_arena_used);
        g_arena_used += g_d.pal ? snap_all : snap;
        memcpy(nd, &g_d, sizeof g_d);
        memcpy(&g_q_last_src, &g_d, sizeof g_d);
        if (g_d.pal) {
            uint32_t *pal = (uint32_t *)((uint8_t *)nd + snap);
            memcpy(pal, g_d.pal, 1024);
            nd->pal = pal;
        }
        g_q_last_d = nd;
        g_q_last_full = 0;
        g_pal_fresh = 0;
    }
    g_q_last_ver = g_d_ver;
    if (kind != CMD_SPRITE) g_q_last_full = 1;
    cmd.d = g_q_last_d;
    gs_enqueue(&cmd, bx0, by0, bx1, by1);
}

/* HWREG upload starting (TRXDIR=0): drain the queue if a queued primitive touches the destination. */
static void gs_upload_begin(void) {
    memset(g_pg_upl, 0, sizeof g_pg_upl);
    g_upl_all = 0;
    if (g_nworkers == 0 && !gs_txc_enabled()) return; /* < 0: threads may start while this upload is still active */
    gs_lay_init();
    uint32_t psm = g_dpsm;
    int l;
    switch (psm & 0x0Fu) {
        case 0x02: l = LAY_16; break;
        case 0x0A: l = LAY_16S; break;
        default:   l = LAY_32; break;
    }
    if (psm == 0x13u) l = LAY_8;
    if (psm == 0x14u) l = LAY_4;
    const GsLayout *L = &g_lay[l];
    uint32_t bwe = L->half_bw ? ((g_dbw + 1u) >> 1) : g_dbw;
    if (bwe == 0) bwe = 1u;
    if (gs_txc_enabled()) gs_txc_upload(l, bwe);
    if (g_nworkers == 0) return;
    static uint16_t up[GS_PG_MAX];
    int n = (g_rrw && g_rrh) ? gs_pages_rect(g_dbp, l, bwe, (int32_t)g_dsax, (int32_t)g_dsay,
                                             (int32_t)(g_dsax + g_rrw - 1u), (int32_t)(g_dsay + g_rrh - 1u), up, NULL) : 0;
    if (n < 0) { g_upl_all = 1; gs_barrier(); return; }
    int need = 0;
    for (int i = 0; i < n; i++) { g_pg_upl[up[i]] = 1; if (g_pg_wsig[up[i]] || g_pg_rd[up[i]]) need = 1; }
    if (need) gs_barrier();
}

/* ---- Primitive entry points (GS thread) ---------------------------------------------------- */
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
    if (cx1 > cx0 && cy1 > cy0) gs_submit(CMD_SPRITE, &v0, &v1, NULL, 0, cx0, cy0, cx1 - 1, cy1 - 1);
    g_draw_prims++;
}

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
    gs_submit(CMD_TRI, &v0, &v1, &v2, vlast.rgba, minx, miny, maxx, maxy);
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
    gs_submit(CMD_POINT, &v, NULL, NULL, 0, px, py, px, py);
}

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
    g_stat_line_it += (uint64_t)n;
    const GsCtx *c = g_cx;
    int32_t bx0 = dx < 0 ? lx0 + dx : lx0, bx1 = dx < 0 ? lx0 : lx0 + dx;
    int32_t by0 = dy < 0 ? ly0 + dy : ly0, by1 = dy < 0 ? ly0 : ly0 + dy;
    if (bx0 < c->sc_x0) bx0 = c->sc_x0;
    if (bx1 > c->sc_x1) bx1 = c->sc_x1;
    if (by0 < c->sc_y0) by0 = c->sc_y0;
    if (by1 > c->sc_y1) by1 = c->sc_y1;
    if (bx0 > bx1 || by0 > by1) return;
    gs_submit(CMD_LINE, &v0, &v1, NULL, 0, bx0, by0, bx1, by1);
}

/* Displayed-frame flip: drain the rasterizer queue and merge the per-thread counters. */
static void gs_flip_sync(void) {
    gs_barrier();
    for (int k = 0; k <= GS_MAX_WORKERS; k++) {
        g_stat_bil[0] += g_wstat[k].bil[0]; g_stat_bil[1] += g_wstat[k].bil[1];
        g_wstat[k].bil[0] = g_wstat[k].bil[1] = 0;
    }
}

/* CLUT load from VRAM: does a queued primitive write the CLUT's pages? */
static int gs_clut_hazard(uint32_t cbp, uint32_t csm) {
    if (g_nworkers <= 0 || g_qn == 0) return 0;
    if (csm) return 1;
    uint32_t p = (cbp >> 5) & 511u;
    return g_pg_wsig[p] != 0 || g_pg_wsig[(p + 1u) & 511u] != 0;
}

/* Present copy of the displayed buffer (same values as gs_read_display_px). */
static void gs_display_readout(uint32_t fbp, uint32_t fbw, uint32_t psm) {
    gs_lay_init();
    int l = (psm == 2u) ? LAY_16 : (psm == 10u) ? LAY_16S : LAY_32;
    const GsLayout *L = &g_lay[l];
    const uint32_t *xt = g_fxt[l];
    uint32_t bwe = fbw ? fbw : 1u;
    for (uint32_t y = 0; y < 448u; y++) {
        uint32_t row = gs_lay_row(L, fbp * 32u * 256u, bwe, y);
        uint32_t *out = &g_present_fb[y * 640u];
        if (l == LAY_32) {
            for (uint32_t x = 0; x < 640u; x++) out[x] = vram_get32((row + xt[x]) & (GS_VRAM_SIZE - 1u));
        } else {
            for (uint32_t x = 0; x < 640u; x++) out[x] = gs_c16_to_32(vram_get16((row + xt[x]) & (GS_VRAM_SIZE - 1u)));
        }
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
    gs_barrier();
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
    if (reg >= 0x06 && reg != 0x0A && reg != 0x0C && reg != 0x0D && reg < 0x50) g_d_valid = 0;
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
            if (g_trx_active) { gs_barrier(); g_upl_all = 1; }
            g_sbp  = (uint32_t)(val & 0x3FFFu);
            g_sbw  = (uint32_t)((val >> 16) & 0x3Fu);
            g_spsm = (uint32_t)((val >> 24) & 0x3Fu);
            g_dbp  = (uint32_t)((val >> 32) & 0x3FFFu);
            g_dbw  = (uint32_t)((val >> 48) & 0x3Fu);
            g_dpsm = (uint32_t)((val >> 56) & 0x3Fu);
            break;
        case 0x51: /* TRXPOS */
            if (g_trx_active) { gs_barrier(); g_upl_all = 1; }
            g_ssax = (uint32_t)(val & 0x7FFu);
            g_ssay = (uint32_t)((val >> 16) & 0x7FFu);
            g_dsax = (uint32_t)((val >> 32) & 0x7FFu);
            g_dsay = (uint32_t)((val >> 48) & 0x7FFu);
            break;
        case 0x52: /* TRXREG */
            if (g_trx_active) { gs_barrier(); g_upl_all = 1; }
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
                gs_upload_begin();
                g_trx_active = 1;
                g_trx_out = 0;
                g_vram_gen++;
            } else if ((val & 3u) == 2u) {
                gs_local_copy();
                g_trx_active = 0;
            } else {
                g_trx_active = 0;
                if ((val & 3u) == 1u) { /* local->host: read out by gs_local_to_host_sync */
                    g_trx_x = 0; g_trx_y = 0; g_out_acc = 0; g_out_n = 0;
                    g_trx_out = g_rrw && g_rrh;
                }
            }
            break;
        case 0x60: { /* SIGNAL: SIGLBLID.SIGID (masked), CSR.SIGNAL */
            uint32_t m = (uint32_t)(val >> 32), o = (uint32_t)g_gs_siglblid;
            InterlockedExchange64(&g_gs_siglblid, (LONG64)(((uint64_t)g_gs_siglblid & 0xFFFFFFFF00000000ull) | ((o & ~m) | ((uint32_t)val & m))));
            InterlockedOr(&g_gs_events, 1);
            moh_wake_game_thread();
            break;
        }
        case 0x61: /* FINISH: all drawing issued before it is complete */
            gs_barrier();
            InterlockedOr(&g_gs_events, 2);
            moh_wake_game_thread();
            break;
        case 0x62: { /* LABEL: SIGLBLID.LBLID (masked) */
            uint32_t m = (uint32_t)(val >> 32), o = (uint32_t)((uint64_t)g_gs_siglblid >> 32);
            InterlockedExchange64(&g_gs_siglblid, (LONG64)(((uint64_t)((o & ~m) | ((uint32_t)val & m)) << 32) | ((uint64_t)g_gs_siglblid & 0xFFFFFFFFull)));
            break;
        }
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
/* gs_gif_feed / gs_gif_feed_packet / gs_priv_wr64 (gs/gs_async.c) queue to the GS thread or call
 * these directly (MOH_GS_ASYNC=0). GS_HAS_SYNC_NAMES tells tools/gsreplay.c about the names. */
#define GS_HAS_SYNC_NAMES 1
void gs_gif_feed_sync(const uint8_t *data, uint32_t qwc) {
    if (g_rec_f || !g_rec_init) gs_rec_feed('F', data, qwc);
    gs_gif_feed_timed(data, qwc, 0);
}

/* PATH1 (VU1 XGKICK): exactly one packet, ending at the first tag with EOP=1. Whatever follows
 * in VU memory is unrelated data and must not be parsed. Returns qwords consumed. */
uint32_t gs_gif_feed_packet_sync(const uint8_t *data, uint32_t max_qwc) {
    uint32_t n = gs_gif_feed_timed(data, max_qwc, 1);
    if (g_rec_f || !g_rec_init) gs_rec_feed('K', data, n < max_qwc ? n : max_qwc);
    return n;
}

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
            uint32_t n = nloop < qwc - pos ? nloop : qwc - pos;
            if (!g_trx_active || g_rrw == 0 || g_rrh == 0) { pos += n; n = 0; } /* ignored data */
            for (uint32_t l = 0; l < n; ) {
                if (g_trx_active && gs_have_avx2()) {
                    uint32_t used = gs8_upload(data + pos * 16u, n - l);
                    if (used) { pos += used; l += used; continue; }
                }
                uint64_t qlo, qhi;
                memcpy(&qlo, data + pos * 16u, 8);
                memcpy(&qhi, data + pos * 16u + 8, 8);
                pos++; l++;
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
        AcquireSRWLockShared(&g_present_lock); /* the GS thread may be taking the next snapshot */
        memcpy(out_rgba, g_present_fb, (size_t)w * (size_t)h * 4u);
        ReleaseSRWLockShared(&g_present_lock);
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
uint32_t gs_get_flip_count(void) { return g_flip_count; }
double gs_worker_cpu_ms(void) {
    double ms = 0;
    for (int k = 0; k < GS_MAX_WORKERS; k++) {
        FILETIME c, e, kt, ut;
        if (g_worker_h[k] && GetThreadTimes(g_worker_h[k], &c, &e, &kt, &ut))
            ms += (double)((((uint64_t)kt.dwHighDateTime << 32) | kt.dwLowDateTime) + (((uint64_t)ut.dwHighDateTime << 32) | ut.dwLowDateTime)) / 10000.0;
    }
    return ms;
}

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
