/* Software-rasterizer micro-benchmark: feeds gs/gs.c synthetic GIF packets shaped like one
 * frame of level 1_1 (as reported by MOH_GS_STATS=1) and reports CPU ms per pass and ns per
 * pixel. Built and run by tools/gsbench.py; links gs/gs.c alone, so compiler flags and
 * rasterizer changes can be compared in seconds without booting the game.
 *
 *   gsbench.exe [iterations] [dump.ppm]
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include "gs.h"

/* gs.c alone, without the queue to the GS thread (gs/gs_async.c) */
void gs_gif_feed_sync(const uint8_t *data, uint32_t qwc);
uint32_t gs_gif_feed_packet_sync(const uint8_t *data, uint32_t max_qwc);
void gs_priv_wr64_sync(uint32_t phys, uint64_t val);
void gs_gif_feed(const uint8_t *data, uint32_t qwc) { gs_gif_feed_sync(data, qwc); }
uint32_t gs_gif_feed_packet(const uint8_t *data, uint32_t max_qwc) { return gs_gif_feed_packet_sync(data, max_qwc); }
void gs_priv_wr64(uint32_t phys, uint64_t val) { gs_priv_wr64_sync(phys, val); }

/* ---- stubs for the few runtime symbols gs.c references ---- */
static uint8_t s_ram[32u * 1024u * 1024u], s_spr[16u * 1024u];
uint8_t *g_ee_ram = s_ram, *g_ee_spr = s_spr;
void moh_wake_game_thread(void) {}
void moh_fire_intc(EEContext *ctx, uint32_t cause) { (void)ctx; (void)cause; }
void moh_fire_dmac(EEContext *ctx, uint32_t ch) { (void)ctx; (void)ch; }
uint32_t ee_mmio_rd32(EEContext *ctx, uint32_t a) { (void)ctx; (void)a; return 0; }
uint64_t ee_mmio_rd64(EEContext *ctx, uint32_t a) { (void)ctx; (void)a; return 0; }
void ee_mmio_wr32(EEContext *ctx, uint32_t a, uint32_t v) { (void)ctx; (void)a; (void)v; }
void ee_mmio_wr64(EEContext *ctx, uint32_t a, uint64_t v) { (void)ctx; (void)a; (void)v; }
void ee_lq_mmio(EEContext *ctx, int rt, uint32_t a) { (void)ctx; (void)rt; (void)a; }
void ee_sq_mmio(EEContext *ctx, int rt, uint32_t a) { (void)ctx; (void)rt; (void)a; }
void ee_cop2_warn_callms(uint32_t pc) { (void)pc; }
void ee_cop2_warn_unimpl(uint32_t pc, uint32_t w) { (void)pc; (void)w; }
uint32_t g_vu0_ctl[32];

/* ---- GIF packet builder (PACKED, every register written as A+D) ---- */
static uint64_t *g_buf;
static size_t g_len, g_cap; /* in qwords */
static size_t g_tag_pos;

static void put_qw(uint64_t lo, uint64_t hi) {
    if (g_len + 1 > g_cap) {
        g_cap = g_cap ? g_cap * 2 : 4096;
        g_buf = (uint64_t *)realloc(g_buf, g_cap * 16);
    }
    g_buf[g_len * 2] = lo;
    g_buf[g_len * 2 + 1] = hi;
    g_len++;
}
static void tag_begin(void) { g_tag_pos = g_len; put_qw(0, 0xEull); }
static void ad(uint8_t reg, uint64_t v) { put_qw(v, reg); }
static void tag_end(void) {
    uint64_t nloop = g_len - g_tag_pos - 1;
    g_buf[g_tag_pos * 2] = nloop | (1ull << 60); /* NREG=1, FLG=PACKED, EOP=0 */
}

#define PRIM_SPRITE 6u
#define PRIM_TRI    3u
#define P_IIP (1u << 3)
#define P_TME (1u << 4)
#define P_ABE (1u << 6)
#define P_FST (1u << 8)

static uint64_t frame_reg(uint32_t fbp, uint32_t fbmsk) { return fbp | (10ull << 16) | ((uint64_t)fbmsk << 32); }
static uint64_t zbuf_reg(uint32_t zbp, uint32_t zpsm, int zmsk) { return zbp | ((uint64_t)(zpsm & 0xF) << 24) | ((uint64_t)zmsk << 32); }
static uint64_t tex0_reg(uint32_t tbp, uint32_t tbw, uint32_t psm, int lw, int lh, uint32_t cbp) {
    return tbp | ((uint64_t)tbw << 14) | ((uint64_t)psm << 20) | ((uint64_t)lw << 26) | ((uint64_t)lh << 30) |
           (1ull << 34) /* TCC */ | ((uint64_t)cbp << 37);
}
static uint64_t xyz(int x, int y, uint32_t z) { return (uint64_t)((x + 2048) << 4) | ((uint64_t)((y + 2048) << 4) << 16) | ((uint64_t)z << 32); }
static uint64_t uv(int u, int v) { return (uint64_t)(u << 4) | ((uint64_t)(v << 4) << 16); }

static void common_regs(void) {
    ad(0x18, (2048ull << 4) | ((2048ull << 4) << 32)); /* XYOFFSET_1 */
    ad(0x40, 0ull | (639ull << 16) | (0ull << 32) | (447ull << 48)); /* SCISSOR_1 0..639 x 0..447 */
    ad(0x1A, 1);   /* PRMODECONT */
    ad(0x46, 1);   /* COLCLAMP */
}

/* Full-screen pass as 20 vertical strips of 32x448 (how EAGL issues them). */
static uint64_t strips(uint32_t prim, uint32_t rgba, int textured) {
    ad(0x00, prim);
    ad(0x01, rgba);
    for (int s = 0; s < 20; s++) {
        int x0 = s * 32, x1 = x0 + 32;
        if (textured) ad(0x03, uv(x0, 0));
        ad(0x05, xyz(x0, 0, 0x1000));
        if (textured) ad(0x03, uv(x1, 448));
        ad(0x05, xyz(x1, 448, 0x1000));
    }
    return 32ull * 448 * 20;
}

typedef struct { const char *name; size_t q0, q1; uint64_t px; } Pass;
static Pass g_pass[16];
static int g_npass;

static void pass_begin(const char *name) { g_pass[g_npass].name = name; g_pass[g_npass].q0 = g_len; tag_begin(); common_regs(); }
static void pass_end(uint64_t px) { tag_end(); g_pass[g_npass].q1 = g_len; g_pass[g_npass].px = px; g_npass++; }

static void build_frame(void) {
    uint64_t px;
    /* 1. Z clear: ATST=NEVER, AFAIL=ZB_ONLY, ZTE ALWAYS (TEST=0x32001), untextured, 2 passes */
    pass_begin("zclear(test=32001)");
    ad(0x4C, frame_reg(0x8C, 0)); ad(0x4E, zbuf_reg(0x118, 1, 0)); ad(0x47, 0x32001);
    px = strips(PRIM_SPRITE, 0x80000000u, 0); px += strips(PRIM_SPRITE, 0x80000000u, 0);
    pass_end(px);
    /* 2. Destination-alpha setup: FBMSK=0x00FFFFFF, TEST=0x31001, 3 passes */
    pass_begin("alpha-only(fbmsk=00FFFFFF)");
    ad(0x4C, frame_reg(0x8C, 0x00FFFFFFu)); ad(0x47, 0x31001);
    px = strips(PRIM_SPRITE, 0x80000000u, 0); px += strips(PRIM_SPRITE, 0x80000000u, 0); px += strips(PRIM_SPRITE, 0x80000000u, 0);
    pass_end(px);
    /* 3. Blur/bloom passes into fbp=0x1C4: textured CT32 256x256, alpha blend 0x64 */
    pass_begin("blur(tex ct32,abe)");
    ad(0x4C, frame_reg(0x1C4, 0)); ad(0x4E, zbuf_reg(0, 0, 1)); ad(0x47, 0x3010C);
    ad(0x06, tex0_reg(0x3480, 4, 0x00, 8, 8, 0)); ad(0x42, 0x64);
    ad(0x00, PRIM_SPRITE | P_TME | P_ABE | P_FST); ad(0x01, 0x80808080u);
    px = 0;
    for (int i = 0; i < 9; i++) {
        ad(0x03, uv(0, 0)); ad(0x05, xyz(0, 0, 0));
        ad(0x03, uv(256, 256)); ad(0x05, xyz(255, 255, 0));
        px += 255ull * 255;
    }
    pass_end(px);
    /* 4. Full-screen textured post pass onto fbp=0x8C with blend 0x68 */
    pass_begin("post(tex ct32,abe)");
    ad(0x4C, frame_reg(0x8C, 0)); ad(0x4E, zbuf_reg(0x118, 1, 1)); ad(0x47, 0x3010C);
    ad(0x06, tex0_reg(0x3880, 4, 0x00, 8, 8, 0)); ad(0x42, 0x68);
    px = strips(PRIM_SPRITE | P_TME | P_ABE | P_FST, 0x80808080u, 1);
    pass_end(px);
    /* 5. Copy 0x8C -> 0x0 (textured, no blend, TEST=0x30002) */
    pass_begin("copy(tex ct32)");
    ad(0x4C, frame_reg(0x000, 0)); ad(0x47, 0x30002);
    ad(0x06, tex0_reg(0x1180, 10, 0x00, 10, 9, 0)); ad(0x42, 0x64);
    px = strips(PRIM_SPRITE | P_TME | P_FST, 0x80808080u, 1);
    pass_end(px);
    /* 6. 3D-style textured triangles: PSMT4 + CLUT, blend, Z test GEQUAL (TEST=0x3105A-like) */
    pass_begin("tris(t4 clut,abe,z)");
    ad(0x4C, frame_reg(0x8C, 0)); ad(0x4E, zbuf_reg(0x118, 1, 0)); ad(0x47, 0x3105A);
    ad(0x06, tex0_reg(0x34A0, 8, 0x14, 9, 8, 0x3700)); ad(0x42, 0x44);
    ad(0x00, PRIM_TRI | P_TME | P_ABE | P_FST | P_IIP);
    px = 0;
    for (int ty = 0; ty < 8; ty++) {
        for (int tx = 0; tx < 10; tx++) {
            int x0 = tx * 64, y0 = ty * 56, x1 = x0 + 64, y1 = y0 + 56;
            uint32_t z = 0x2000 + (uint32_t)(tx * 97 + ty * 31);
            ad(0x01, 0x407F7F7Fu); ad(0x03, uv(0, 0));    ad(0x05, xyz(x0, y0, z));
            ad(0x01, 0x407F7F7Fu); ad(0x03, uv(255, 0));  ad(0x05, xyz(x1, y0, z));
            ad(0x01, 0x407F7F7Fu); ad(0x03, uv(0, 255));  ad(0x05, xyz(x0, y1, z));
            px += 64ull * 56 / 2;
        }
    }
    pass_end(px);
}

static double thread_cpu_ms(void) {
    FILETIME c, e, k, u;
    GetThreadTimes(GetCurrentThread(), &c, &e, &k, &u);
    uint64_t t = (((uint64_t)k.dwHighDateTime << 32) | k.dwLowDateTime) + (((uint64_t)u.dwHighDateTime << 32) | u.dwLowDateTime);
    return (double)t / 10000.0;
}

static double now_ms(void) {
    static LARGE_INTEGER f;
    LARGE_INTEGER c;
    if (!f.QuadPart) QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&c);
    return (double)c.QuadPart * 1000.0 / (double)f.QuadPart;
}

int main(int argc, char **argv) {
    int iters = argc > 1 ? atoi(argv[1]) : 20;
    gs_init();
    build_frame();
    /* Fill VRAM with a deterministic pattern so texture fetches and blends see real data. */
    {
        uint32_t s = 12345u;
        /* IMAGE upload through the GIF: BITBLTBUF/TRXPOS/TRXREG/TRXDIR + IMAGE data */
        size_t q0 = g_len;
        tag_begin();
        ad(0x50, (0x3480ull << 32) | (16ull << 48) | (0ull << 56)); /* dbp=0x3480 dbw=16 CT32 */
        ad(0x51, 0); ad(0x52, 1024ull | (256ull << 32)); ad(0x53, 0);
        tag_end();
        size_t nq = 1024u * 256u / 4u;
        for (size_t i = 0; i < nq; i++) {
            if ((i & 16383u) == 0) put_qw(16384u | (2ull << 58), 0); /* IMAGE tag (NLOOP is 15 bits) */
            uint64_t a, b;
            s = s * 1664525u + 1013904223u; a = s; s = s * 1664525u + 1013904223u; a |= (uint64_t)s << 32;
            s = s * 1664525u + 1013904223u; b = s; s = s * 1664525u + 1013904223u; b |= (uint64_t)s << 32;
            put_qw(a, b);
        }
        gs_gif_feed((const uint8_t *)(g_buf + q0 * 2), (uint32_t)(g_len - q0));
        g_len = q0;
    }
    double best[16], sum[16];
    for (int p = 0; p < g_npass; p++) { best[p] = 1e30; sum[p] = 0; }
    double wall0 = now_ms(), cpu0 = thread_cpu_ms();
    for (int it = 0; it < iters; it++) {
        for (int p = 0; p < g_npass; p++) {
            double t0 = now_ms();
            gs_gif_feed((const uint8_t *)(g_buf + g_pass[p].q0 * 2), (uint32_t)(g_pass[p].q1 - g_pass[p].q0));
            double dt = now_ms() - t0;
            if (dt < best[p]) best[p] = dt;
            sum[p] += dt;
        }
    }
    double wall = now_ms() - wall0, cpu = thread_cpu_ms() - cpu0;
    uint64_t total_px = 0;
    double total_best = 0;
    printf("%-28s %10s %10s %10s %9s\n", "pass", "pixels", "best ms", "mean ms", "ns/px");
    for (int p = 0; p < g_npass; p++) {
        printf("%-28s %10llu %10.2f %10.2f %9.1f\n", g_pass[p].name, (unsigned long long)g_pass[p].px, best[p],
               sum[p] / iters, best[p] * 1e6 / (double)g_pass[p].px);
        total_px += g_pass[p].px;
        total_best += best[p];
    }
    printf("%-28s %10llu %10.2f %10.2f %9.1f\n", "FRAME", (unsigned long long)total_px, total_best, wall / iters,
           total_best * 1e6 / (double)total_px);
    printf("cpu %.0f ms / wall %.0f ms over %d frames (cpu share %.0f%%)\n", cpu, wall, iters, 100.0 * cpu / wall);
    if (argc > 2) gs_dump_fbp_ppm(argv[2], 0x8C, 10);
    return 0;
}
