/* Hardware renderer front end, part of gs/gs.c: turns primitives into batches for render/src/gs_hw.rs.
 *
 * GS memory (g_vram) stays the truth for everything the EE uploads. The renderer keeps a map of the
 * 256-byte blocks whose newest contents are in a GPU surface. Small targets (at most 128 pixels
 * wide) that only read GS memory are drawn by the software rasterizer straight into g_vram: the game
 * builds its compressed textures and its 64x64 shadow maps that way, hundreds of times per frame, and
 * the results are used as (often indexed) textures. */

static int g_hw_on = 0;            /* the renderer draws (GS thread) */
static volatile LONG g_hw_want = 0;

#ifdef GS_HAVE_HW

#define HW_MAX_V 65536u
static GsHwVtx  g_hw_v[HW_MAX_V];
static uint32_t g_hw_i[HW_MAX_V * 3u];
static GsHwSpr  g_hw_s[16384];
static GsHwDraw g_hw_b;            /* the open batch */
static int      g_hw_open = 0;     /* 0 none, 1 GPU batch, 2 software batch */
static int      g_hw_hashed = 0;   /* software batch: the hashes of the blocks it wrote are known */
static uint32_t g_hw_ver = 0;      /* g_d_ver of the open batch */
static uint32_t g_hw_serial = 1;   /* identifies the open batch for vertex reuse */
static float    g_hw_zscale = 1.0f / 16777216.0f;
#define HW_STATE_BYTES offsetof(GsHwDraw, bb)

/* Palettes keep a stable address while batches refer to them. */
#define HW_PALS 2048u
typedef struct { uint64_t hash; uint32_t n, ver, used, pad; uint32_t e[256]; } HwPal;
static HwPal   *g_hw_pal;
static uint32_t g_hw_pal_ver = 0;
static void hw_open(int kind);
static void hw_close(void);

/* Content hashes of the 256-byte blocks of GS memory. The game sends the same compressed textures to
 * changing addresses every frame; one hash per written block identifies them, the pixels unpacked from
 * them and the palettes. A hash is made when it is first needed and dropped when the block is written. */
static uint64_t g_bh[16384];
static uint8_t  g_bh_ok[16384];

static uint64_t hw_block_hash(uint32_t b) {
    if (g_bh_ok[b]) return g_bh[b];
    static const uint32_t K[4][4] = { { 0x9E3779B1u, 0x85EBCA77u, 0xC2B2AE3Du, 0x27D4EB2Fu }, { 0x165667B1u, 0xD6E8FEB8u, 0x7F4A7C15u, 0xB5297A4Du },
                                      { 0x68E31DA4u, 0x1B56C4E9u, 0xA0761D64u, 0x78BD642Fu }, { 0xE7037ED1u, 0xA0B428DBu, 0x8EBC6AF1u, 0x589965CDu } };
    const __m128i *p = (const __m128i *)(const void *)(g_vram + (size_t)b * 256u);
    const __m128i step = _mm_set1_epi32((int)0x61C88647u);
    __m128i a[4], k[4];
    for (int i = 0; i < 4; i++) a[i] = k[i] = _mm_loadu_si128((const __m128i *)(const void *)K[i]);
    for (int r = 0; r < 4; r++, p += 4)
        for (int i = 0; i < 4; i++) {
            __m128i v = _mm_load_si128(p + i), m = _mm_xor_si128(v, k[i]);
            m = _mm_mul_epu32(m, _mm_shuffle_epi32(m, _MM_SHUFFLE(2, 3, 0, 1)));
            a[i] = _mm_add_epi64(_mm_add_epi64(a[i], m), _mm_shuffle_epi32(v, _MM_SHUFFLE(1, 0, 3, 2)));
            a[i] = _mm_xor_si128(a[i], _mm_srli_epi64(a[i], 29));
            k[i] = _mm_add_epi32(k[i], step);
        }
    uint64_t q[8], h = 0x9E3779B97F4A7C15ull;
    for (int i = 0; i < 4; i++) _mm_storeu_si128((__m128i *)(void *)&q[i * 2], a[i]);
    for (int i = 0; i < 8; i++) { h = (h ^ q[i]) * 0xC2B2AE3D27D4EB4Full; h ^= h >> 32; }
    g_bh[b] = h;
    g_bh_ok[b] = !g_trx_active; /* the rest of an upload may still come */
    return h;
}

uint64_t gs_hw_hash_blocks(const uint16_t *blk, uint32_t n, uint64_t seed) {
    uint64_t h = seed ^ n;
    for (uint32_t i = 0; i < n; i++) {
        h = ((h << 23 | h >> 41) ^ hw_block_hash(blk[i])) * 0x9E3779B97F4A7C15ull;
        h ^= h >> 32;
    }
    return h;
}

/* The CPU wrote a rectangle of GS memory. */
static void hw_wrote(uint32_t bp, uint32_t bw, uint32_t psm, int32_t x, int32_t y, int32_t w, int32_t h, int drop_hash) {
    static uint16_t blk[16384];
    if (drop_hash) {
        uint32_t n = gs_hw_blocks(bp, bw, psm, x, y, w, h, blk, 16384);
        for (uint32_t i = 0; i < n; i++) g_bh_ok[blk[i]] = 0;
    }
    moh_hw_cpu_wrote(bp, bw, psm, x, y, w, h);
}

/* Slot of a hash in a table of pairs: the entry itself, or the older one of its pair. */
static HwPal *hw_pal_slot(uint64_t h, uint32_t n) {
    HwPal *p = &g_hw_pal[((h >> 40) % HW_PALS) & ~1u];
    static uint32_t now;
    if (!(p[0].hash == h && p[0].n == n) && ((p[1].hash == h && p[1].n == n) || p[1].used < p[0].used)) p++;
    p->used = ++now;
    return p;
}

/* A CLUT load of 256 CT32 entries. Returns 1 if the palette is known: g_clut_pal then stands for the CLUT
 * buffer, which is only filled when something reads it (hw_clut_fill). Returns 0 if it has to be loaded. */
static int hw_clut_ref(uint32_t cbp) {
    const uint16_t blk[4] = { (uint16_t)(cbp & 16383u), (uint16_t)((cbp + 1u) & 16383u), (uint16_t)((cbp + 2u) & 16383u), (uint16_t)((cbp + 3u) & 16383u) };
    uint64_t h = gs_hw_hash_blocks(blk, 4, 0x50414C38ull) | 1u;
    if (h == g_clut_tag) return 1;
    g_clut_tag = h;
    g_clut_gen++;
    HwPal *p = hw_pal_slot(h, 256u);
    if (p->hash != h || p->n != 256u) { g_clut_pal = NULL; return 0; }
    g_clut_pal = p->e;
    return 1;
}

static void hw_clut_fill(void) {
    for (uint32_t i = 0; i < 256u; i++) { g_clut[i] = (uint16_t)g_clut_pal[i]; g_clut[i + 256u] = (uint16_t)(g_clut_pal[i] >> 16); }
    g_clut_pal = NULL;
}

static uint64_t hw_hash(const void *p, size_t n) {
    const uint8_t *b = (const uint8_t *)p;
    uint64_t h = 0x9E3779B97F4A7C15ull ^ n;
    for (; n >= 8; n -= 8, b += 8) {
        uint64_t v;
        memcpy(&v, b, 8);
        h = (h ^ v) * 0xC2B2AE3D27D4EB4Full;
        h ^= h >> 32;
    }
    return h ? h : 1;
}

static const HwPal *hw_palette(const uint32_t *pal, uint32_t n) {
    uint64_t h = n == 256u && g_clut_tag && (g_cx->csa & 15u) == 0u && (g_cx->cpsm & 0xEu) == 0u ? g_clut_tag : hw_hash(pal, n * 4u);
    HwPal *p = hw_pal_slot(h, n);
    if (p->hash != h || p->n != n) {
        if (g_clut_pal == p->e) hw_clut_fill();
        p->hash = h; p->n = n; p->ver = ++g_hw_pal_ver;
        memcpy(p->e, pal, n * 4u);
    }
    return p;
}

/* The first half of what may be a screen-aligned rectangle (text, HUD): see hw_quad. */
static struct { int on; GsHwVtx v[3]; int32_t bb[4]; } g_hw_pend;
static void hw_pend_emit(void);

static void hw_flush(void) {
    if (g_hw_pend.on) hw_pend_emit();
    hw_close();
}

static void hw_close(void) {
    if (!g_hw_open) return;
    GsHwDraw *b = &g_hw_b;
    if (g_hw_open == 1) {
        if (b->ni | b->nspr) {
            b->v = g_hw_v; b->idx = g_hw_i; b->spr = g_hw_s;
            if (b->nspr) b->flags |= GSHW_SPRITE;
            moh_hw_draw(b);
        }
    } else if (b->bb[0] < b->bb[2]) { /* software raster */
        hw_wrote(b->fbp * 32u, b->fbw, b->fpsm, b->bb[0], b->bb[1], b->bb[2] - b->bb[0], b->bb[3] - b->bb[1], !g_hw_hashed);
    }
    g_hw_open = 0;
    g_hw_serial++;
}

/* Who draws a primitive on a small target? The software rasterizer (2) if everything it reads is in
 * GS memory: the used texels (u0..v1, inclusive; u0 > u1: untextured) and, when it blends or writes
 * only some bits, the target. */
static int32_t g_hw_st[4]; /* texels u0, v0, u1, v1 (exclusive) found by hw_small */
static int hw_small(uint32_t ep, int32_t x0, int32_t y0, int32_t x1, int32_t y1, float ua, float va, float ub, float vb) {
    if (g_hw_open == 2) hw_flush(); /* its pixels must count as GS memory below */
    gs_setup_draw(ep);
    const GsDraw *d = &g_d;
    const GsCtx *c = g_cx;
    if (d->zte && (d->ztst != 1u || d->zwrite)) return 1;
    if (d->textured) {
        float m = d->bilinear ? 0.5f : 0.0f;
        int32_t u0 = gs_floor_i((ua < ub ? ua : ub) - m), u1 = -gs_floor_i(-((ua < ub ? ub : ua) + m));
        int32_t v0 = gs_floor_i((va < vb ? va : vb) - m), v1 = -gs_floor_i(-((va < vb ? vb : va) + m));
        if (u0 < 0 || d->wms == 3u) u0 = 0;
        if (v0 < 0 || d->wmt == 3u) v0 = 0;
        if (u1 > d->tw || d->wms == 3u) u1 = d->tw;
        if (v1 > d->th || d->wmt == 3u) v1 = d->th;
        if (u0 >= u1) { u0 = 0; u1 = d->tw; }
        if (v0 >= v1) { v0 = 0; v1 = d->th; }
        g_hw_st[0] = u0; g_hw_st[1] = v0; g_hw_st[2] = u1; g_hw_st[3] = v1;
        if (moh_hw_gpu_owned(d->tbp, d->tbw, d->tpsm, u0, v0, u1 - u0, v1 - v0)) {
            /* Uploaded textures can be shorter than the sprite reads (3/4 of the height): old bloom
             * pixels lie behind them and end up in rows nobody samples. Not worth a readback, so the
             * first texel decides whose texture it is. */
            if (moh_hw_gpu_owned(d->tbp, d->tbw, d->tpsm, u0, v0, 1, 1)) return 1;
        }
    }
    if ((d->abe || d->ate || d->date || c->fbmsk) &&
        moh_hw_gpu_owned(c->fbp * 32u, c->fbw, c->fpsm, x0, y0, x1 - x0, y1 - y0)) return 1;
    return 2;
}

/* Continue the open batch, or start one, for a primitive with the current registers.
 * want: 1 GPU, 2 software rasterizer (see hw_small). Returns want. */
static int hw_begin(uint32_t ep, int sprite, int want) {
    gs_setup_draw(ep);
    if (g_hw_open == want && g_hw_ver == g_d_ver &&
        (want == 2 || (sprite ? !g_hw_b.ni : !g_hw_b.nspr))) return g_hw_open;
    const GsDraw *d = &g_d;
    const GsCtx *c = g_cx;
    GsHwDraw s;
    memset(&s, 0, sizeof s);
    s.flags = (d->textured ? GSHW_TEX : 0) | (d->abe ? GSHW_ABE : 0) | (d->fge ? GSHW_FGE : 0) | (d->fba ? GSHW_FBA : 0) |
              (d->pabe && d->abe ? GSHW_PABE : 0) | (d->colclamp ? GSHW_COLCLAMP : 0) | (d->bilinear ? GSHW_BILINEAR : 0) |
              (d->dither ? GSHW_DITHER : 0) | (d->zwrite ? GSHW_ZWRITE : 0);
    s.fbp = c->fbp; s.fbw = c->fbw; s.fpsm = c->fpsm; s.fbmsk = c->fbmsk;
    s.zbp = c->zbp; s.zpsm = c->zpsm; s.ztst = d->zte ? d->ztst : 1u;
    s.test = (uint32_t)c->test & 0x7FFFFu;
    if (!(s.test & 1u)) s.test &= ~0x3FFFu;
    if (d->abe) { s.alpha = (uint32_t)c->alpha & 0xFFu; s.fix = d->fix; }
    if (d->fge) s.fogcol = d->fogcol;
    s.sc[0] = d->sc_x0; s.sc[1] = d->sc_y0; s.sc[2] = d->sc_x1 + 1; s.sc[3] = d->sc_y1 + 1;
    if (d->textured) {
        s.tbp = d->tbp; s.tbw = d->tbw; s.tpsm = d->tpsm; s.tcc = d->tcc; s.tfx = d->tfx;
        s.tw = d->tw; s.th = d->th; s.wms = d->wms; s.wmt = d->wmt;
        if (d->wms >= 2u) { s.minu = d->minu; s.maxu = d->maxu; }
        if (d->wmt >= 2u) { s.minv = d->minv; s.maxv = d->maxv; }
        if (d->pal) {
            const HwPal *p = hw_palette(d->pal, (d->tpsm == 0x13u || d->tpsm == 0x1Bu) ? 256u : 16u);
            s.pal = p->e; s.pal_n = p->n; s.pal_hash = p->hash; s.palver = p->ver;
        }
        if ((d->tpsm & 0xFu) != 0u && !d->pal) s.texa = d->ta0 | (d->ta1 << 8) | (d->aem << 16);
    }
    if (want == 1 && g_hw_open == 1 && memcmp(&s, &g_hw_b, HW_STATE_BYTES) == 0 && (sprite ? !g_hw_b.ni : !g_hw_b.nspr)) {
        g_hw_ver = g_d_ver;
        return 1;
    }
    if (want == 2 && g_hw_open == 2 && s.fbp == g_hw_b.fbp && s.fbw == g_hw_b.fbw && s.fpsm == g_hw_b.fpsm && !d->textured) {
        g_hw_ver = g_d_ver; /* untextured continuation of a software target (shadow maps) */
        return 2;
    }
    hw_flush();
    g_hw_b = s;
    hw_open(want);
    g_hw_zscale = d->z_fmt == FB_32 ? 1.0f / 4294967296.0f : d->z_fmt == FB_24 ? 1.0f / 16777216.0f : 1.0f / 65536.0f;
    g_hw_ver = g_d_ver;
    return g_hw_open;
}

static inline void hw_bb(int32_t x0, int32_t y0, int32_t x1, int32_t y1) {
    int32_t *b = g_hw_b.bb;
    if (x0 < b[0]) b[0] = x0;
    if (y0 < b[1]) b[1] = y0;
    if (x1 > b[2]) b[2] = x1;
    if (y1 > b[3]) b[3] = y1;
}

static void hw_open(int kind) {
    GsHwDraw *b = &g_hw_b;
    b->bb[0] = b->bb[1] = 0x7FFFFFFF; b->bb[2] = b->bb[3] = -0x7FFFFFFF;
    b->uvb[0] = b->uvb[1] = 1e30f; b->uvb[2] = b->uvb[3] = -1e30f;
    b->amin = 255u;
    g_hw_open = kind;
    g_hw_hashed = 0;
}

static inline void hw_uvb(float u, float v) {
    float *b = g_hw_b.uvb;
    if (u < b[0]) b[0] = u;
    if (v < b[1]) b[1] = v;
    if (u > b[2]) b[2] = u;
    if (v > b[3]) b[3] = v;
}

/* Append a converted vertex and widen the batch bounds. */
static inline uint32_t hw_append(const GsHwVtx *o) {
    GsHwDraw *b = &g_hw_b;
    uint32_t i = b->nv++;
    g_hw_v[i] = *o;
    if (b->flags & GSHW_TEX) {
        float iq = 1.0f / (o->q != 0.0f ? o->q : 1.0f);
        if (o->q != g_hw_v[0].q) b->flags |= GSHW_PERSP;
        hw_uvb(o->s * iq, o->t * iq);
    }
    uint32_t a = o->rgba >> 24;
    if (a < b->amin) b->amin = a;
    if (a > b->amax) b->amax = a;
    return i;
}

static inline void hw_convert(const GsVtx *v, uint32_t rgba, GsHwVtx *o) {
    o->x = (float)v->x * 0.0625f; o->y = (float)v->y * 0.0625f;
    uint32_t z = v->z > g_d.zmax ? g_d.zmax : v->z;
    o->z = (float)z * g_hw_zscale;
    if (o->z > 1.0f) o->z = 1.0f;
    o->rgba = rgba;
    o->fog = v->f;
    if (!g_d.textured) { o->s = o->t = 0.0f; o->q = 1.0f; }
    else if (g_d.use_uv) { o->s = v->u; o->t = v->v; o->q = 1.0f; }
    else { o->s = v->s * (float)g_d.tw; o->t = v->t * (float)g_d.th; o->q = v->q; }
}

static inline uint32_t hw_vertex(GsVtx *v, uint32_t rgba, int reuse) {
    if (reuse && v->hwser == g_hw_serial) return v->hwidx;
    GsHwVtx o;
    hw_convert(v, rgba, &o);
    uint32_t i = hw_append(&o);
    if (reuse) { v->hwser = g_hw_serial; v->hwidx = i; }
    return i;
}

/* The pending triangle has no partner: draw it as it is, with the state of the open batch. */
static void hw_pend_emit(void) {
    g_hw_pend.on = 0;
    if (g_hw_b.nspr || g_hw_b.nv + 3u > HW_MAX_V) {
        GsHwDraw s = g_hw_b;
        hw_close();
        memset((uint8_t *)&s + HW_STATE_BYTES, 0, sizeof s - HW_STATE_BYTES);
        s.flags &= ~(uint32_t)(GSHW_SPRITE | GSHW_PERSP);
        g_hw_b = s;
        hw_open(1);
    }
    hw_bb(g_hw_pend.bb[0], g_hw_pend.bb[1], g_hw_pend.bb[2], g_hw_pend.bb[3]);
    for (int k = 0; k < 3; k++) g_hw_i[g_hw_b.ni++] = hw_append(&g_hw_pend.v[k]);
}

/* Two triangles that form a screen-aligned rectangle with a plain texture mapping are drawn as a
 * sprite: above 1x only sprites sample exactly the texels they cover on the GS, triangles would mix
 * in the neighbours at the edges of letters and icons. Returns 1 if it took the triangle. */
static inline int hw_quad_shape(const GsVtx *v0, const GsVtx *v1, const GsVtx *v2, int32_t x0, int32_t y0, int32_t x1, int32_t y1) {
    if ((v0->x != x0 && v0->x != x1) || (v0->y != y0 && v0->y != y1) || (v1->x != x0 && v1->x != x1) || (v1->y != y0 && v1->y != y1) ||
        (v2->x != x0 && v2->x != x1) || (v2->y != y0 && v2->y != y1)) return 0;
    return v0->z == v2->z && v1->z == v2->z && v0->q == v2->q && v1->q == v2->q && v0->f == v2->f && v1->f == v2->f;
}
static void hw_push_sprite(const GsHwSpr *s);
static int hw_begin(uint32_t ep, int sprite, int want);
static int hw_quad(uint32_t ep, const GsVtx *v0, const GsVtx *v1, const GsVtx *v2, const int32_t bb[4]) {
    if (!g_d.textured || (g_d.gouraud && (v0->rgba != v2->rgba || v1->rgba != v2->rgba))) return 0;
    GsHwVtx n[3];
    hw_begin(ep, g_hw_open == 1 && g_hw_b.nspr, 1); /* flushes a pending triangle of another state */
    hw_convert(v0, v2->rgba, &n[0]);
    hw_convert(v1, v2->rgba, &n[1]);
    hw_convert(v2, v2->rgba, &n[2]);
    if (g_hw_pend.on) {
        const GsHwVtx *a = g_hw_pend.v, *c[4] = { 0, 0, 0, 0 };
        float x0 = 1e30f, x1 = -1e30f, y0 = 1e30f, y1 = -1e30f;
        for (int k = 0; k < 3; k++) {
            if (n[k].x < x0) x0 = n[k].x;
            if (n[k].x > x1) x1 = n[k].x;
            if (n[k].y < y0) y0 = n[k].y;
            if (n[k].y > y1) y1 = n[k].y;
        }
        int ok = a[0].z == n[0].z && a[0].rgba == n[0].rgba && a[0].fog == n[0].fog && a[0].q == n[0].q, ma = 0, mb = 0;
        for (int k = 0; k < 3 && ok; k++) {
            if ((a[k].x != x0 && a[k].x != x1) || (a[k].y != y0 && a[k].y != y1)) ok = 0;
            int i = (a[k].x == x1) | (a[k].y == y1) << 1, j = (n[k].x == x1) | (n[k].y == y1) << 1;
            ma |= 1 << i; mb |= 1 << j;
            c[i] = &a[k];
        }
        for (int k = 0; k < 3 && ok; k++) {
            int j = (n[k].x == x1) | (n[k].y == y1) << 1;
            if (c[j] && (c[j]->s != n[k].s || c[j]->t != n[k].t)) ok = 0;
            c[j] = &n[k];
        }
        /* each has three corners and the missing ones are diagonally opposite */
        if (ok && (ma | mb) == 15 && ((ma & mb) == 6 || (ma & mb) == 9) &&
            c[0]->s == c[2]->s && c[1]->s == c[3]->s && c[0]->t == c[1]->t && c[2]->t == c[3]->t) {
            float iq = 1.0f / (n[0].q != 0.0f ? n[0].q : 1.0f);
            GsHwSpr s;
            memset(&s, 0, sizeof s);
            s.x0 = x0; s.y0 = y0; s.x1 = x1; s.y1 = y1;
            s.u0 = c[0]->s * iq; s.v0 = c[0]->t * iq; s.u1 = c[3]->s * iq; s.v1 = c[3]->t * iq;
            s.z = n[0].z; s.rgba = n[0].rgba; s.fog = n[0].fog;
            g_hw_pend.on = 0;
            hw_begin(ep, 1, 1);
            if (g_hw_b.nspr >= sizeof g_hw_s / sizeof g_hw_s[0]) { hw_flush(); g_hw_ver = 0; hw_begin(ep, 1, 1); }
            hw_bb(bb[0], bb[1], bb[2], bb[3]);
            hw_push_sprite(&s);
            return 1;
        }
        hw_pend_emit();
    }
    g_hw_pend.on = 1;
    memcpy(g_hw_pend.v, n, sizeof n);
    memcpy(g_hw_pend.bb, bb, sizeof g_hw_pend.bb);
    return 1;
}

/* 1: drawn (or nothing to draw); 0: the caller draws it in software */
static int hw_tri(GsVtx *v0, GsVtx *v1, GsVtx *v2) {
    uint32_t ep = gs_eff_prim();
    int64_t area = edge_fn(v0->x, v0->y, v1->x, v1->y, v2->x, v2->y);
    if (area == 0) return 1;
    int32_t mnx = v0->x < v1->x ? v0->x : v1->x, mxx = v0->x > v1->x ? v0->x : v1->x;
    int32_t mny = v0->y < v1->y ? v0->y : v1->y, mxy = v0->y > v1->y ? v0->y : v1->y;
    if (v2->x < mnx) mnx = v2->x;
    if (v2->x > mxx) mxx = v2->x;
    if (v2->y < mny) mny = v2->y;
    if (v2->y > mxy) mxy = v2->y;
    const GsCtx *c = g_cx;
    /* pixels touched at any scale: floor .. ceil */
    int32_t x0 = mnx >> 4, x1 = (mxx + 15) >> 4, y0 = mny >> 4, y1 = (mxy + 15) >> 4;
    if (x0 < c->sc_x0) x0 = c->sc_x0;
    if (x1 > c->sc_x1 + 1) x1 = c->sc_x1 + 1;
    if (y0 < c->sc_y0) y0 = c->sc_y0;
    if (y1 > c->sc_y1 + 1) y1 = c->sc_y1 + 1;
    if (x0 >= x1 || y0 >= y1) return 1;
    int k = 1;
    if (c->fbw <= 2u) {
        /* triangles of one batch stay together (shadow maps: hundreds of small ones) */
        gs_setup_draw(ep);
        if (g_hw_open && g_hw_ver == g_d_ver && !g_hw_b.nspr) k = g_hw_open;
        else k = g_d.textured ? 1 : hw_small(ep, c->sc_x0, c->sc_y0, c->sc_x1 + 1, c->sc_y1 + 1, 0, 0, 0, 0);
    }
    if (c->fbw >= 8u && hw_quad_shape(v0, v1, v2, mnx, mny, mxx, mxy)) {
        int32_t bb[4] = { x0, y0, x1, y1 };
        gs_setup_draw(ep);
        if (hw_quad(ep, v0, v1, v2, bb)) return 1;
    }
    k = hw_begin(ep, 0, k);
    if (g_hw_pend.on) hw_pend_emit();
    if (k == 1 && g_hw_b.nv + 3u > HW_MAX_V) { hw_flush(); g_hw_ver = 0; k = hw_begin(ep, 0, 1); }
    hw_bb(x0, y0, x1, y1);
    if (k == 2) { g_hw_hashed = 0; return 0; }
    uint32_t n = g_hw_b.ni;
    if (g_d.gouraud || (v0->rgba == v2->rgba && v1->rgba == v2->rgba)) {
        g_hw_i[n] = hw_vertex(v0, v0->rgba, 1);
        g_hw_i[n + 1] = hw_vertex(v1, v1->rgba, 1);
        g_hw_i[n + 2] = hw_vertex(v2, v2->rgba, 1);
    } else { /* flat: colour of the last vertex */
        uint32_t col = v2->rgba;
        g_hw_i[n] = hw_vertex(v0, col, 0);
        g_hw_i[n + 1] = hw_vertex(v1, col, 0);
        g_hw_i[n + 2] = hw_vertex(v2, col, 0);
    }
    g_hw_b.ni = n + 3u;
    return 1;
}

static void hw_push_sprite(const GsHwSpr *s) {
    GsHwDraw *b = &g_hw_b;
    if (b->flags & GSHW_TEX) { hw_uvb(s->u0, s->v0); hw_uvb(s->u1, s->v1); }
    uint32_t a = s->rgba >> 24;
    if (a < b->amin) b->amin = a;
    if (a > b->amax) b->amax = a;
    g_hw_s[b->nspr++] = *s;
}

/* The game unpacks the same textures with the same two sprites every frame, at changing addresses.
 * Keep the pixels such a sprite produced, keyed by everything it depends on: state, coordinates and the
 * contents of the texels (and of the target, when it matters). Returns 1 if it drew the sprite. */
#define HW_MEMO 4096u
#define HW_MEMO_MAX (96u << 20)
typedef struct { uint64_t key, key2; uint32_t n, cap, used; uint8_t *px; uint64_t *bh; } HwMemo; /* px: n blocks, then their hashes */
static uint32_t g_hw_memo_hit, g_hw_memo_miss;

static int hw_memo(const GsVtx *v0, const GsVtx *v1, const GsHwSpr *s) {
    static HwMemo *tab;
    static uint32_t total, hand, now;
    static int on = -1;
    static uint16_t sb[4096], db[4096];
    if (on < 0) {
        const char *e = getenv("MOH_HW_MEMO");
        on = !(e && *e == '0') && (tab = (HwMemo *)calloc(HW_MEMO, sizeof *tab)) != NULL;
    }
    const GsDraw *d = &g_d;
    const GsCtx *c = g_cx;
    if (!on || !g_gs_raster || !d->textured) return 0;
    int32_t X0 = v0->x < v1->x ? v0->x : v1->x, X1 = v0->x > v1->x ? v0->x : v1->x;
    int32_t Y0 = v0->y < v1->y ? v0->y : v1->y, Y1 = v0->y > v1->y ? v0->y : v1->y;
    int32_t x0 = (X0 + 15) >> 4, x1 = (X1 + 15) >> 4, y0 = (Y0 + 15) >> 4, y1 = (Y1 + 15) >> 4;
    if (x0 < c->sc_x0) x0 = c->sc_x0;
    if (x1 > c->sc_x1 + 1) x1 = c->sc_x1 + 1;
    if (y0 < c->sc_y0) y0 = c->sc_y0;
    if (y1 > c->sc_y1 + 1) y1 = c->sc_y1 + 1;
    if (x1 <= x0 || y1 <= y0 || (x1 - x0) * (y1 - y0) < 256) return 0;
    uint32_t ns = gs_hw_blocks(d->tbp, d->tbw, d->tpsm, g_hw_st[0], g_hw_st[1], g_hw_st[2] - g_hw_st[0], g_hw_st[3] - g_hw_st[1], sb, 4096);
    uint32_t nd = gs_hw_blocks(c->fbp * 32u, c->fbw, c->fpsm, x0, y0, x1 - x0, y1 - y0, db, 4096);
    if (ns >= 4096 || nd >= 4096) return 0;
    uint32_t slo = 16384, shi = 0, dlo = 16384, dhi = 0;
    for (uint32_t i = 0; i < ns; i++) { if (sb[i] < slo) slo = sb[i]; if (sb[i] > shi) shi = sb[i]; }
    for (uint32_t i = 0; i < nd; i++) { if (db[i] < dlo) dlo = db[i]; if (db[i] > dhi) dhi = db[i]; }
    if (slo <= dhi && dlo <= shi) return 0; /* may read its own output */

    struct { GsHwSpr s; int32_t st[4]; uint32_t csr, pad; uint8_t state[HW_STATE_BYTES]; } k;
    memset(&k, 0, sizeof k);
    k.s = *s;
    memcpy(k.st, g_hw_st, sizeof k.st);
    k.csr = _mm_getcsr() & 0x6000u;
    memcpy(k.state, &g_hw_b, HW_STATE_BYTES);
    GsHwDraw *ks = (GsHwDraw *)(void *)k.state; /* only the state part exists */
    ks->fbp = 0; ks->tbp = 0; ks->palver = 0; ks->pal = NULL;
    uint64_t key = gs_hw_hash_blocks(sb, ns, hw_hash(&k, sizeof k & ~7u));
    int whole = !((x0 | x1 | y0 | y1) & 7) && (c->fpsm & 0xFu) == 0;
    if (!whole || d->abe || d->ate || d->date || c->fbmsk) key = gs_hw_hash_blocks(db, nd, key);
    uint64_t key2 = gs_hw_hash_blocks(sb, ns < 4u ? ns : 4u, key ^ 0xC2B2AE3D27D4EB4Full);
    HwMemo *m = &tab[((key >> 40) % HW_MEMO) & ~1u]; /* a pair of slots: the entry itself or the older one */
    if (m->key != key && (m[1].key == key || m[1].used < m[0].used)) m++;
    m->used = ++now;
    if (m->key != key || m->key2 != key2 || m->n != nd) {
        gs_draw_sprite(*v0, *v1);
        g_hw_memo_miss++;
        for (uint32_t i = 0; i < nd; i++) g_bh_ok[db[i]] = 0;
        g_hw_hashed = 1; /* found below */
        while (total > HW_MEMO_MAX) {
            HwMemo *o = &tab[hand++ % HW_MEMO];
            total -= o->cap * 264u;
            free(o->px);
            memset(o, 0, sizeof *o);
        }
        if (m->cap < nd) {
            total += (nd - m->cap) * 264u;
            free(m->px);
            m->px = (uint8_t *)malloc((size_t)nd * 264u);
            m->cap = nd;
            if (!m->px) { total -= nd * 264u; memset(m, 0, sizeof *m); return 1; }
        }
        m->bh = (uint64_t *)(void *)(m->px + (size_t)nd * 256u);
        for (uint32_t i = 0; i < nd; i++) {
            memcpy(m->px + (size_t)i * 256u, g_vram + (size_t)db[i] * 256u, 256);
            m->bh[i] = hw_block_hash(db[i]);
        }
        m->key = key; m->key2 = key2; m->n = nd;
        return 1;
    }
    g_hw_memo_hit++;
    for (uint32_t i = 0; i < nd; i++) {
        if (g_bh_ok[db[i]] && g_bh[db[i]] == m->bh[i]) continue;
        memcpy(g_vram + (size_t)db[i] * 256u, m->px + (size_t)i * 256u, 256);
        g_bh[db[i]] = m->bh[i];
        g_bh_ok[db[i]] = 1;
    }
    g_hw_hashed = 1;
    return 1;
}

/* The GS draws the pixels ceil(x0) .. ceil(x1) - 1 of a sprite. Between these borders a scaled target
 * must be covered too, neither less (the copy to the display ends at line 447.5) nor more: full-screen
 * passes come as strips from -0.5, 31.5, 63.5 ... that share half a pixel, which would be blended twice.
 * So both edges move to the pixel border, with the same texture steps. Returns 0 if no pixel is left. */
static int hw_sprite_snap(float *a, float *b, float *ta, float *tb) {
    float na = ceilf(*a), nb = ceilf(*b), d = (*tb - *ta) / (*b - *a);
    if (na == nb) return 0;
    *ta += (na - *a) * d; *tb += (nb - *b) * d;
    *a = na; *b = nb;
    return 1;
}

static int hw_sprite(const GsVtx *v0, const GsVtx *v1) {
    uint32_t ep = gs_eff_prim();
    if (g_hw_pend.on) hw_pend_emit();
    int32_t X0 = v0->x < v1->x ? v0->x : v1->x, X1 = v0->x > v1->x ? v0->x : v1->x;
    int32_t Y0 = v0->y < v1->y ? v0->y : v1->y, Y1 = v0->y > v1->y ? v0->y : v1->y;
    if (X0 == X1 || Y0 == Y1) return 1;
    const GsCtx *c = g_cx;
    int32_t x0 = X0 >> 4, x1 = (X1 + 15) >> 4, y0 = Y0 >> 4, y1 = (Y1 + 15) >> 4;
    if (x0 < c->sc_x0) x0 = c->sc_x0;
    if (x1 > c->sc_x1 + 1) x1 = c->sc_x1 + 1;
    if (y0 < c->sc_y0) y0 = c->sc_y0;
    if (y1 > c->sc_y1 + 1) y1 = c->sc_y1 + 1;
    if (x0 >= x1 || y0 >= y1) return 1;
    GsHwSpr s;
    memset(&s, 0, sizeof s);
    gs_setup_draw(ep);
    if (g_d.textured) {
        gs_vtx_tex(&g_d, v0, v1->q, &s.u0, &s.v0);
        gs_vtx_tex(&g_d, v1, v1->q, &s.u1, &s.v1);
    }
    int k = hw_begin(ep, 1, c->fbw <= 2u ? hw_small(ep, x0, y0, x1, y1, s.u0, s.v0, s.u1, s.v1) : 1);
    if (k == 1 && g_hw_b.nspr >= sizeof g_hw_s / sizeof g_hw_s[0]) { hw_flush(); g_hw_ver = 0; k = hw_begin(ep, 1, 1); }
    hw_bb(x0, y0, x1, y1);
    if (k == 2) {
        s.x0 = (float)v0->x; s.y0 = (float)v0->y; s.x1 = (float)v1->x; s.y1 = (float)v1->y;
        s.rgba = v1->rgba; s.fog = v1->f;
        if (hw_memo(v0, v1, &s)) return 1;
        g_hw_hashed = 0;
        return 0;
    }
    s.x0 = (float)v0->x * 0.0625f; s.y0 = (float)v0->y * 0.0625f;
    s.x1 = (float)v1->x * 0.0625f; s.y1 = (float)v1->y * 0.0625f;
    if (c->fbw >= 8u && ((X0 | X1 | Y0 | Y1) & 15) &&
        !(hw_sprite_snap(&s.x0, &s.x1, &s.u0, &s.u1) && hw_sprite_snap(&s.y0, &s.y1, &s.v0, &s.v1))) return 1;
    uint32_t z = v1->z > g_d.zmax ? g_d.zmax : v1->z;
    s.z = (float)z * g_hw_zscale;
    if (s.z > 1.0f) s.z = 1.0f;
    s.rgba = v1->rgba; s.fog = v1->f;
    hw_push_sprite(&s);
    return 1;
}

/* A point covers one GS pixel. */
static int hw_point(const GsVtx *v) {
    int32_t px = (v->x + 8) >> 4, py = (v->y + 8) >> 4;
    uint32_t ep = gs_eff_prim();
    if (g_hw_pend.on) hw_pend_emit();
    if (!gs_in_scissor(px, py)) return 1;
    int k = hw_begin(ep, 1, 1);
    if (k == 1 && g_hw_b.nspr >= sizeof g_hw_s / sizeof g_hw_s[0]) { hw_flush(); g_hw_ver = 0; k = hw_begin(ep, 1, 1); }
    hw_bb(px, py, px + 1, py + 1);
    if (k == 2) { g_hw_hashed = 0; return 0; }
    GsHwSpr s;
    memset(&s, 0, sizeof s);
    s.x0 = (float)px; s.y0 = (float)py; s.x1 = s.x0 + 1.0f; s.y1 = s.y0 + 1.0f;
    if (g_d.textured) { gs_vtx_tex(&g_d, v, v->q, &s.u0, &s.v0); s.u1 = s.u0; s.v1 = s.v0; }
    uint32_t z = v->z > g_d.zmax ? g_d.zmax : v->z;
    s.z = (float)z * g_hw_zscale;
    s.rgba = v->rgba; s.fog = v->f;
    hw_push_sprite(&s);
    return 1;
}

/* A line is a quad one GS pixel thick across its minor axis. */
static int hw_line(const GsVtx *a, const GsVtx *b) {
    int32_t dx = b->x - a->x, dy = b->y - a->y;
    int gouraud = (int)((gs_eff_prim() >> 3) & 1u);
    int steep = (dy < 0 ? -dy : dy) > (dx < 0 ? -dx : dx);
    GsVtx q[4] = { *a, *a, *b, *b };
    for (int i = 0; i < 4; i++) {
        q[i].hwser = 0;
        if (!gouraud) q[i].rgba = b->rgba;
        int32_t o = (i == 0 || i == 3) ? -8 : 8;
        if (steep) q[i].x += o; else q[i].y += o;
    }
    if (!hw_tri(&q[0], &q[1], &q[2])) return 0;
    return hw_tri(&q[0], &q[2], &q[3]);
}

/* ---- Whole GIF tags of geometry ------------------------------------------------------------
 * Nearly all vertices come from VU1 as triangle strips of ST, RGBAQ, XYZF2 or XYZ2. The state cannot
 * change inside such a tag, so this loop does the work of gs_kick_vertex and hw_tri for all of it. */
typedef struct { GsHwVtx o; __m128i xy; float q; uint32_t ser, idx; const uint8_t *src; GsVtx v; } HwFv;
typedef struct { __m128 mul; __m128i off, zmax; __m128 zscale; uint32_t fog; int zf, tex; } HwFvState;

static inline void hw_fv_load(HwFv *f, const uint8_t *p, const HwFvState *h) {
    const __m128i pick = _mm_set_epi8(12, 8, 4, 0, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1);
    __m128i st = _mm_loadu_si128((const __m128i *)(const void *)p), col = _mm_loadu_si128((const __m128i *)(const void *)(p + 16));
    __m128i w = _mm_loadu_si128((const __m128i *)(const void *)(p + 32));
    __m128i xy = _mm_sub_epi32(_mm_and_si128(w, _mm_set_epi32(0, 0, 0xFFFF, 0xFFFF)), h->off);
    __m128i xyxy = _mm_unpacklo_epi64(xy, xy);
    f->xy = _mm_sub_epi32(_mm_xor_si128(xyxy, _mm_set_epi32(-1, -1, 0, 0)), _mm_set_epi32(-1, -1, 0, 0));
    f->src = p;
    f->ser = 0;
    __m128i z = _mm_shuffle_epi32(w, _MM_SHUFFLE(2, 2, 2, 2)), zf = _mm_shuffle_epi32(w, _MM_SHUFFLE(3, 3, 3, 3));
    if (h->zf) z = _mm_and_si128(_mm_srli_epi32(z, 4), _mm_set1_epi32(0xFFFFFF));
    z = _mm_min_epu32(z, h->zmax);
    __m128 pos = _mm_mul_ps(_mm_cvtepi32_ps(xy), _mm_set1_ps(0.0625f));
    __m128 fz = _mm_min_ss(_mm_mul_ss(_mm_cvtsi64_ss(_mm_setzero_ps(), (int64_t)(uint32_t)_mm_cvtsi128_si32(z)), h->zscale), _mm_set_ss(1.0f));
    __m128i lo = _mm_unpacklo_epi64(_mm_castps_si128(pos), _mm_castps_si128(fz)); /* x y z 0 */
    _mm_storeu_si128((__m128i *)(void *)&f->o, _mm_or_si128(lo, _mm_shuffle_epi8(col, pick)));
    __m128 stq = _mm_castsi128_ps(st);
    f->q = _mm_cvtss_f32(_mm_shuffle_ps(stq, stq, _MM_SHUFFLE(2, 2, 2, 2)));
    __m128i t = h->tex ? _mm_castps_si128(_mm_mul_ps(stq, h->mul)) : _mm_castps_si128(_mm_set_ps(0, 1.0f, 0, 0));
    __m128i fog = h->zf ? _mm_and_si128(_mm_srli_epi32(zf, 4), _mm_set1_epi32(0xFF)) : _mm_set1_epi32((int)h->fog);
    _mm_storeu_si128((__m128i *)(void *)&f->o.s, _mm_blend_epi16(t, fog, 0xC0));
}

/* The same vertex as gs_kick_vertex makes it. */
static void hw_fv_vtx(const HwFv *f, int zf, GsVtx *v) {
    if (!f->src) *v = f->v;
    else {
        uint32_t w[4];
        memcpy(&v->s, f->src, 4); memcpy(&v->t, f->src + 4, 4); memcpy(&v->q, f->src + 8, 4);
        memcpy(w, f->src + 32, 16);
        v->x = (int32_t)(w[0] & 0xFFFFu) - g_cx->xyoff_x; v->y = (int32_t)(w[1] & 0xFFFFu) - g_cx->xyoff_y;
        v->z = zf ? ((w[2] >> 4) & 0xFFFFFFu) : w[2];
        v->rgba = f->o.rgba; v->f = f->o.fog;
        v->u = g_uv_u; v->v = g_uv_v;
    }
    v->hwser = f->ser; v->hwidx = f->idx;
}

/* data: nloop vertices of 3 quadwords; zf: 1 XYZF2, 0 XYZ2. Returns 0 if gs_kick_vertex has to do it. */
static int hw_feed_strip(const uint8_t *data, uint32_t nloop, int zf) {
    const uint32_t ptype = g_prim & 7u;
    if (!g_hw_on || ptype < 3u || ptype > 5u) return 0;
    gs_select_ctx();
    const uint32_t ep = gs_eff_prim();
    const GsCtx *c = g_cx;
    if (c->fbw <= 2u || !((ep >> 3) & 1u) || ((ep >> 4) & (ep >> 8) & 1u)) return 0; /* small targets, flat shading, UV */
    gs_setup_draw(ep);
    const int deep = ((c->test >> 17) & 3u) >= 2u, quads = c->fbw >= 8u;
    g_hw_zscale = g_d.z_fmt == FB_32 ? 1.0f / 4294967296.0f : g_d.z_fmt == FB_24 ? 1.0f / 16777216.0f : 1.0f / 65536.0f;
    const HwFvState hs = { _mm_set_ps(0.0f, 1.0f, (float)g_d.th, (float)g_d.tw), _mm_set_epi32(0, 0, c->xyoff_y, c->xyoff_x), _mm_set1_epi32((int)g_d.zmax),
                           _mm_set_ss(g_hw_zscale), g_fog, zf, g_d.textured };
    /* x, y, -x, -y: one minimum gives all four borders */
    const __m128i lim = _mm_set_epi32(-(c->sc_y1 + 1), -(c->sc_x1 + 1), c->sc_y0, c->sc_x0);
    __m128i bb = _mm_set1_epi32(0x7FFFFFFF), amn = _mm_set1_epi32(-1), amx = _mm_setzero_si128();
    __m128 uvb = _mm_set1_ps(1e30f); /* u, v, -u, -v */
    HwFv ring[4], *r[3] = { &ring[0], &ring[1], &ring[2] }, *spare = &ring[3];
    int n = g_vq_len, ready = 0;
    for (int i = 0; i < n; i++) {
        HwFv *f = r[i];
        f->v = g_vq[i];
        hw_convert(&g_vq[i], g_vq[i].rgba, &f->o);
        f->xy = _mm_set_epi32(-g_vq[i].y, -g_vq[i].x, g_vq[i].y, g_vq[i].x);
        f->q = g_vq[i].q; f->src = NULL; f->ser = g_vq[i].hwser; f->idx = g_vq[i].hwidx;
    }
    /* The bounds of the open batch live in registers here. */
#define HW_FEED_BOUNDS() do { \
        int32_t e_[4]; float t_[4]; GsHwDraw *b_ = &g_hw_b; \
        _mm_storeu_si128((__m128i *)(void *)e_, bb); _mm_storeu_ps(t_, uvb); \
        if (e_[0] != 0x7FFFFFFF) hw_bb(e_[0], e_[1], -e_[2], -e_[3]); \
        if (hs.tex && t_[0] != 1e30f) { hw_uvb(t_[0], t_[1]); hw_uvb(-t_[2], -t_[3]); } \
        uint32_t lo_ = (uint32_t)_mm_extract_epi8(amn, 15), hi_ = (uint32_t)_mm_extract_epi8(amx, 15); \
        if (lo_ <= hi_) { if (lo_ < b_->amin) b_->amin = lo_; if (hi_ > b_->amax) b_->amax = hi_; } \
        bb = _mm_set1_epi32(0x7FFFFFFF); uvb = _mm_set1_ps(1e30f); amn = _mm_set1_epi32(-1); amx = _mm_setzero_si128(); \
    } while (0)
    for (uint32_t l = 0; l < nloop; l++, data += 48) {
        HwFv *f = n < 3 ? r[n] : spare;
        hw_fv_load(f, data, &hs);
        n++;
        if (n < 3) continue;
        uint32_t w3;
        memcpy(&w3, data + 44, 4);
        if (!((w3 >> 15) & 1u)) {
            HwFv *a = r[0], *b = r[1];
            if (deep && (a->q != b->q || b->q != f->q)) g_persp_tris++;
            __m128i mn = _mm_min_epi32(_mm_min_epi32(a->xy, b->xy), f->xy);
            __m128i px = _mm_max_epi32(_mm_srai_epi32(mn, 4), lim); /* floor, and -ceil of the upper borders */
            int32_t q[4];
            _mm_storeu_si128((__m128i *)(void *)q, px);
            const int32_t *va = (const int32_t *)&a->xy, *vb = (const int32_t *)&b->xy, *vc = (const int32_t *)&f->xy;
            if (q[0] < -q[2] && q[1] < -q[3] &&
                (int64_t)(vb[0] - va[0]) * (vc[1] - va[1]) != (int64_t)(vb[1] - va[1]) * (vc[0] - va[0])) {
                if (quads && (va[0] == vb[0] || va[0] == vc[0] || vb[0] == vc[0]) && (va[1] == vb[1] || va[1] == vc[1] || vb[1] == vc[1])) {
                    GsVtx t[3]; /* may be half a rectangle */
                    if (ready) HW_FEED_BOUNDS();
                    hw_fv_vtx(a, zf, &t[0]); hw_fv_vtx(b, zf, &t[1]); hw_fv_vtx(f, zf, &t[2]);
                    hw_tri(&t[0], &t[1], &t[2]);
                    a->ser = t[0].hwser; a->idx = t[0].hwidx; b->ser = t[1].hwser; b->idx = t[1].hwidx; f->ser = t[2].hwser; f->idx = t[2].hwidx;
                    ready = 0;
                } else {
                    if (!ready || g_hw_b.nv + 3u > HW_MAX_V) {
                        if (ready) HW_FEED_BOUNDS();
                        hw_begin(ep, 0, 1);
                        if (g_hw_pend.on) hw_pend_emit();
                        if (g_hw_b.nv + 3u > HW_MAX_V) { hw_flush(); g_hw_ver = 0; hw_begin(ep, 0, 1); }
                        ready = 1;
                    }
                    bb = _mm_min_epi32(bb, px);
                    uint32_t ni = g_hw_b.ni;
                    HwFv *t[3] = { a, b, f };
                    for (int k = 0; k < 3; k++) {
                        HwFv *v = t[k];
                        if (v->ser != g_hw_serial) { /* hw_append */
                            __m128i o0 = _mm_loadu_si128((const __m128i *)(const void *)&v->o), o1 = _mm_loadu_si128((const __m128i *)(const void *)&v->o.s);
                            v->ser = g_hw_serial; v->idx = g_hw_b.nv++;
                            _mm_storeu_si128((__m128i *)(void *)&g_hw_v[v->idx], o0);
                            _mm_storeu_si128((__m128i *)(void *)&g_hw_v[v->idx].s, o1);
                            amn = _mm_min_epu8(amn, o0); amx = _mm_max_epu8(amx, o0);
                            if (hs.tex) {
                                float q = v->o.q;
                                if (q != g_hw_v[0].q) g_hw_b.flags |= GSHW_PERSP;
                                __m128 uv = _mm_div_ps(_mm_castsi128_ps(_mm_unpacklo_epi64(o1, o1)), _mm_set1_ps(q != 0.0f ? q : 1.0f));
                                uvb = _mm_min_ps(uvb, _mm_xor_ps(uv, _mm_set_ps(-0.0f, -0.0f, 0.0f, 0.0f)));
                            }
                        }
                        g_hw_i[ni + (uint32_t)k] = v->idx;
                    }
                    g_hw_b.ni = ni + 3u;
                }
            }
        }
        if (ptype == 3u) n = 0;
        else if (ptype == 4u) { HwFv *o = r[0]; r[0] = r[1]; r[1] = f; if (f == spare) spare = o; else r[2] = o; n = 2; }
        else { HwFv *o = r[1]; r[1] = f; if (f == spare) spare = o; else r[2] = o; n = 2; }
    }
    if (ready) HW_FEED_BOUNDS();
#undef HW_FEED_BOUNDS
    data -= 48;
    for (int i = 0; i < n; i++) { GsVtx v; hw_fv_vtx(r[i], zf, &v); g_vq[i] = v; }
    g_vq_len = n;
    memcpy(&g_st_s, data, 4); memcpy(&g_st_t, data + 4, 4); memcpy(&g_st_q, data + 8, 4);
    g_rgba = (uint32_t)data[16] | (uint32_t)data[20] << 8 | (uint32_t)data[24] << 16 | (uint32_t)data[28] << 24;
    if (zf) { uint32_t w3; memcpy(&w3, data + 44, 4); g_fog = (w3 >> 4) & 0xFFu; }
    return 1;
}

/* REGLIST of UV, XYZ2, UV, XYZ2: the thousands of 8x2 sprites that take a buffer apart by channels. */
static int hw_feed_sprites(const uint8_t *data, uint32_t nloop) {
    if (!g_hw_on || (g_prim & 7u) != 6u || g_vq_len) return 0;
    gs_select_ctx();
    const uint32_t ep = gs_eff_prim();
    const GsCtx *c = g_cx;
    if (c->fbw <= 2u || c->fbw >= 8u || ((ep >> 4) & (ep >> 8) & 1u) == 0u) return 0;
    if (g_hw_pend.on) hw_pend_emit();
    int ready = 0;
    uint64_t v[4];
    for (uint32_t l = 0; l < nloop; l++) {
        memcpy(v, data + (size_t)l * 32u, 32);
        int32_t xa = (int32_t)(v[1] & 0xFFFFu) - c->xyoff_x, ya = (int32_t)((v[1] >> 16) & 0xFFFFu) - c->xyoff_y;
        int32_t xb = (int32_t)(v[3] & 0xFFFFu) - c->xyoff_x, yb = (int32_t)((v[3] >> 16) & 0xFFFFu) - c->xyoff_y;
        int32_t X0 = xa < xb ? xa : xb, X1 = xa < xb ? xb : xa, Y0 = ya < yb ? ya : yb, Y1 = ya < yb ? yb : ya;
        if (X0 == X1 || Y0 == Y1) continue;
        int32_t x0 = X0 >> 4, x1 = (X1 + 15) >> 4, y0 = Y0 >> 4, y1 = (Y1 + 15) >> 4;
        if (x0 < c->sc_x0) x0 = c->sc_x0;
        if (x1 > c->sc_x1 + 1) x1 = c->sc_x1 + 1;
        if (y0 < c->sc_y0) y0 = c->sc_y0;
        if (y1 > c->sc_y1 + 1) y1 = c->sc_y1 + 1;
        if (x0 >= x1 || y0 >= y1) continue;
        if (!ready || g_hw_b.nspr >= sizeof g_hw_s / sizeof g_hw_s[0]) {
            if (ready) { hw_flush(); g_hw_ver = 0; }
            hw_begin(ep, 1, 1);
            if (g_hw_b.nspr >= sizeof g_hw_s / sizeof g_hw_s[0]) { hw_flush(); g_hw_ver = 0; hw_begin(ep, 1, 1); }
            ready = 1;
        }
        hw_bb(x0, y0, x1, y1);
        GsHwSpr s;
        s.x0 = (float)xa * 0.0625f; s.y0 = (float)ya * 0.0625f; s.x1 = (float)xb * 0.0625f; s.y1 = (float)yb * 0.0625f;
        s.u0 = (float)(v[0] & 0x3FFFu) * 0.0625f; s.v0 = (float)((v[0] >> 16) & 0x3FFFu) * 0.0625f;
        s.u1 = (float)(v[2] & 0x3FFFu) * 0.0625f; s.v1 = (float)((v[2] >> 16) & 0x3FFFu) * 0.0625f;
        uint32_t z = (uint32_t)(v[3] >> 32);
        if (z > g_d.zmax) z = g_d.zmax;
        s.z = (float)z * g_hw_zscale;
        if (s.z > 1.0f) s.z = 1.0f;
        s.rgba = g_rgba; s.fog = g_fog; s.pad = 0;
        hw_push_sprite(&s);
    }
    memcpy(v, data + (size_t)(nloop - 1u) * 32u, 32);
    g_uv_u = (float)(v[2] & 0x3FFFu) * 0.0625f; g_uv_v = (float)((v[2] >> 16) & 0x3FFFu) * 0.0625f;
    return 1;
}

/* Something is about to read or write g_vram. */
static void hw_before_write(uint32_t bp, uint32_t bw, uint32_t psm, uint32_t x, uint32_t y, uint32_t w, uint32_t h) {
    hw_flush();
    hw_wrote(bp, bw, psm, (int32_t)x, (int32_t)y, (int32_t)w, (int32_t)h, 1);
}
static void hw_before_read(uint32_t bp, uint32_t bw, uint32_t psm, uint32_t x, uint32_t y, uint32_t w, uint32_t h) {
    hw_flush();
    if (moh_hw_gpu_owned(bp, bw, psm, (int32_t)x, (int32_t)y, (int32_t)w, (int32_t)h))
        moh_hw_read_back(bp, bw, psm, (int32_t)x, (int32_t)y, (int32_t)w, (int32_t)h);
}

static void hw_flip(uint32_t fbp, uint32_t fbw, uint32_t psm) {
    hw_flush();
    moh_hw_flip(fbp, fbw, psm, 640u, 448u);
}

/* CLUT load: is the CLUT newer on the GPU? (CSM1: 1 KB from CBP, CSM2: a row anywhere) */
static void hw_clut_sync(uint32_t cbp, uint32_t cpsm, uint32_t csm) {
    if (csm) hw_before_read(cbp, g_clut_cbw, cpsm, g_clut_cou * 16u, g_clut_cov, 256u, 1u);
    else if (moh_hw_gpu_owned(cbp, 1, cpsm, 0, 0, 16, 16)) hw_before_read(cbp, 1, cpsm, 0, 0, 16, 16);
}

/* Switch between the renderers; at a flip, on the GS thread. */
static void hw_switch(void) {
    int want = g_hw_want != 0 && moh_hw_ready();
    if (want == g_hw_on) return;
    if (want) {
        gs_shutdown();     /* drains and joins the rasterizer threads */
        g_nworkers = 0;    /* small targets are drawn on this thread */
        gs_lay_init();
        if (!g_hw_pal) g_hw_pal = (HwPal *)calloc(HW_PALS, sizeof(HwPal));
        if (!g_hw_pal) return;
        memset(g_bh_ok, 0, sizeof g_bh_ok);
        g_clut_tag = 0;
        moh_hw_reset(g_vram);
        g_hw_on = 1;
        printf("[GS] hardware renderer on\n");
    } else {
        hw_flush();
        moh_hw_read_back(0, 1, 0, 0, 0, 64, 512 * 32);
        if (g_clut_pal) hw_clut_fill();
        g_clut_tag = 0;
        g_hw_on = 0;
        g_nworkers = -1;
        printf("[GS] software renderer on\n");
    }
    g_d_valid = 0;
}

/* ---- GS memory access for the renderer ---- */
static const GsLayout *hw_layout(uint32_t bp, uint32_t bw, uint32_t psm, uint32_t *base, uint32_t *bwe, int *lay) {
    int l = gs_tex_layout(psm);
    if (l < 0) l = LAY_32;
    const GsLayout *L = &g_lay[l];
    *base = bp * (l == LAY_4 ? 512u : 256u);
    *bwe = L->half_bw ? (bw + 1u) >> 1 : bw;
    if (*bwe == 0) *bwe = 1u;
    *lay = l;
    return L;
}

uint32_t gs_hw_addr(uint32_t bp, uint32_t bw, uint32_t psm, uint32_t x, uint32_t y) {
    uint32_t base, bwe; int l;
    gs_lay_init();
    const GsLayout *L = hw_layout(bp, bw, psm, &base, &bwe, &l);
    return gs_lay_addr(L, base, bwe, x, y);
}

uint32_t gs_hw_blocks(uint32_t bp, uint32_t bw, uint32_t psm, int32_t x, int32_t y, int32_t w, int32_t h, uint16_t *out, uint32_t cap) {
    uint32_t base, bwe; int l;
    gs_lay_init();
    const GsLayout *L = hw_layout(0, bw, psm, &base, &bwe, &l); /* blocks from the base pointer on */
    /* block sizes: 32-bit 8x8, 16-bit 16x8, 8-bit 16x16, 4-bit 32x16 */
    uint32_t bwd = (l <= LAY_32Z) ? 8u : (l == LAY_4) ? 32u : 16u, bht = (l >= LAY_8) ? 16u : 8u, sh = (l == LAY_4) ? 9u : 8u;
    uint32_t n = 0;
    if (w <= 0 || h <= 0) return 0;
    /* the same few hundred rectangles are asked for again and again */
    enum { CACHED = 1024, MAXN = 512 };
    static struct { uint32_t k[8], n, used; uint16_t b[MAXN]; } cache[CACHED];
    static uint32_t now;
    const uint32_t k[8] = { 1u, bw, psm, (uint32_t)x, (uint32_t)y, (uint32_t)w, (uint32_t)h, 0 };
    uint32_t hh = 0;
    for (int i = 0; i < 7; i++) hh = (hh ^ k[i]) * 0x9E3779B1u, hh ^= hh >> 15;
    hh = hh % CACHED & ~1u; /* a pair of slots: the entry itself or the older one */
    if (memcmp(cache[hh].k, k, sizeof k) != 0 && (memcmp(cache[hh + 1u].k, k, sizeof k) == 0 || cache[hh + 1u].used < cache[hh].used)) hh++;
    cache[hh].used = ++now;
    if (memcmp(cache[hh].k, k, sizeof k) == 0 && cache[hh].n <= cap) {
        const uint32_t cn = cache[hh].n;
        const uint16_t *cb = cache[hh].b, add = (uint16_t)bp;
        for (uint32_t i = 0; i < cn; i++) out[i] = (uint16_t)(cb[i] + add) & 16383u;
        return cn;
    }
    for (uint32_t yy = (uint32_t)y & ~(bht - 1u); (int32_t)yy < y + h; yy += bht)
        for (uint32_t xx = (uint32_t)x & ~(bwd - 1u); (int32_t)xx < x + w; xx += bwd) {
            if (n >= cap) goto done;
            out[n++] = (uint16_t)(gs_lay_addr(L, base, bwe, xx, yy) >> sh);
        }
    if (n <= MAXN) {
        memcpy(cache[hh].k, k, sizeof k);
        memcpy(cache[hh].b, out, n * sizeof *out);
        cache[hh].n = n;
    }
done:
    for (uint32_t i = 0; i < n; i++) out[i] = (uint16_t)(out[i] + bp) & 16383u;
    return n;
}

void gs_hw_read_rect(uint32_t bp, uint32_t bw, uint32_t psm, int32_t x, int32_t y, int32_t w, int32_t h, uint32_t *raw) {
    uint32_t base, bwe; int l;
    gs_lay_init();
    const GsLayout *L = hw_layout(bp, bw, psm, &base, &bwe, &l);
    if (l > LAY_32Z) {
        for (int32_t j = 0; j < h; j++)
            for (int32_t i = 0; i < w; i++) raw[j * w + i] = gs_px_read(psm, bp, bw, (uint32_t)(x + i), (uint32_t)(y + j));
        return;
    }
    for (int32_t j = 0; j < h; j++) {
        uint32_t row = gs_lay_row(L, base, bwe, (uint32_t)(y + j));
        const uint32_t *xt = &g_fxt[l][x];
        for (int32_t i = 0; i < w; i++) raw[j * w + i] = vram_get32((row + xt[i]) & (GS_VRAM_SIZE - 1u));
    }
}

void gs_hw_write_rect(uint32_t bp, uint32_t bw, uint32_t psm, int32_t x, int32_t y, int32_t w, int32_t h, const uint32_t *raw) {
    for (int32_t j = 0; j < h; j++)
        for (int32_t i = 0; i < w; i++) gs_px_write(psm, bp, bw, (uint32_t)(x + i), (uint32_t)(y + j), raw[j * w + i]);
    static uint16_t blk[64];
    uint32_t n = gs_hw_blocks(bp, bw, psm, x, y, w, h, blk, 64); /* read-backs come block by block */
    for (uint32_t i = 0; i < n; i++) g_bh_ok[blk[i]] = 0;
}

void gs_hw_decode(uint32_t bp, uint32_t bw, uint32_t psm, int32_t x, int32_t y, int32_t w, int32_t h,
                  const uint32_t *pal, uint32_t texa, uint32_t *out) {
    uint32_t base, bwe; int l;
    gs_lay_init();
    const GsLayout *L = hw_layout(bp, bw, psm, &base, &bwe, &l);
    uint32_t ta0 = texa & 0xFFu, ta1 = (texa >> 8) & 0xFFu, aem = (texa >> 16) & 1u;
    for (int32_t j = 0; j < h; j++) {
        uint32_t yy = (uint32_t)(y + j), s = ((yy >> 1) ^ (yy >> 2)) & L->sel;
        uint32_t row = base + (yy >> L->phs) * bwe * L->pagesz + L->yt[yy & L->phm];
        const uint32_t *xt = &g_txt[l][s][x];
        uint32_t *o = out + (size_t)j * (size_t)w;
        switch (psm) {
            case 0x13: for (int32_t i = 0; i < w; i++) o[i] = pal[g_vram[(row + xt[i]) & L->mask]]; break;
            case 0x14: for (int32_t i = 0; i < w; i++) { uint32_t a = (row + xt[i]) & L->mask, b = g_vram[a >> 1]; o[i] = pal[(a & 1u) ? b >> 4 : b & 15u]; } break;
            case 0x1B: for (int32_t i = 0; i < w; i++) o[i] = pal[g_vram[((row + xt[i]) & L->mask) + 3u]]; break;
            case 0x24: for (int32_t i = 0; i < w; i++) o[i] = pal[g_vram[((row + xt[i]) & L->mask) + 3u] & 15u]; break;
            case 0x2C: for (int32_t i = 0; i < w; i++) o[i] = pal[g_vram[((row + xt[i]) & L->mask) + 3u] >> 4]; break;
            case 0x00: case 0x30: for (int32_t i = 0; i < w; i++) o[i] = vram_get32((row + xt[i]) & L->mask); break;
            case 0x01: case 0x31:
                for (int32_t i = 0; i < w; i++) {
                    uint32_t p = vram_get32((row + xt[i]) & L->mask) & 0xFFFFFFu;
                    o[i] = p | ((aem && !p) ? 0u : ta0 << 24);
                }
                break;
            case 0x02: case 0x0A: case 0x32: case 0x3A:
                for (int32_t i = 0; i < w; i++) {
                    uint32_t p = vram_get16((row + xt[i]) & L->mask);
                    uint32_t a = (p & 0x8000u) ? ta1 : ((aem && !(p & 0x7FFFu)) ? 0u : ta0);
                    o[i] = (gs_c16_to_32(p) & 0xFFFFFFu) | (a << 24);
                }
                break;
            default: for (int32_t i = 0; i < w; i++) o[i] = 0x80808080u; break;
        }
    }
}

#else /* no renderer linked (tools, builds without render/) */
static void hw_flip(uint32_t a, uint32_t b, uint32_t c) { (void)a; (void)b; (void)c; }
static int  hw_tri(GsVtx *a, GsVtx *b, GsVtx *c) { (void)a; (void)b; (void)c; return 0; }
static int  hw_sprite(const GsVtx *a, const GsVtx *b) { (void)a; (void)b; return 0; }
static int  hw_point(const GsVtx *a) { (void)a; return 0; }
static int  hw_line(const GsVtx *a, const GsVtx *b) { (void)a; (void)b; return 0; }
static void hw_before_write(uint32_t a, uint32_t b, uint32_t c, uint32_t d, uint32_t e, uint32_t f, uint32_t g) { (void)a; (void)b; (void)c; (void)d; (void)e; (void)f; (void)g; }
static void hw_before_read(uint32_t a, uint32_t b, uint32_t c, uint32_t d, uint32_t e, uint32_t f, uint32_t g) { (void)a; (void)b; (void)c; (void)d; (void)e; (void)f; (void)g; }
static void hw_switch(void) {}
static int  hw_feed_strip(const uint8_t *a, uint32_t b, int c) { (void)a; (void)b; (void)c; return 0; }
static int  hw_feed_sprites(const uint8_t *a, uint32_t b) { (void)a; (void)b; return 0; }
static void hw_clut_sync(uint32_t a, uint32_t b, uint32_t c) { (void)a; (void)b; (void)c; }
static int  hw_clut_ref(uint32_t a) { (void)a; return 0; }
static void hw_clut_fill(void) {}
#endif

/* renderer = hw: takes effect at the next displayed frame after the GPU device exists. */
void gs_hw_enable(int on) { InterlockedExchange(&g_hw_want, on); }
int  gs_hw_active(void) { return g_hw_on; }
