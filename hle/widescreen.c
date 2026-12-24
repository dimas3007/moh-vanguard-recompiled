/* Widescreen: more to see at the sides (Hor+), 2D elements keep their shape.
 *
 * The game's picture stays 640x448 and is shown wider, so everything it draws has to be narrower by
 * S = (4/3) / aspect. The retail code has most of what is needed, with no option to reach it:
 * - game+0x9B74 is a widescreen flag. The camera's field of view setter 0x00130880 then widens the
 *   horizontal half angle by 4/3 and keeps the vertical one, and the level of detail code compares
 *   the field of view with that of a wide normal view;
 * - 0x005B268C / 0x005B2690 are the X and Y scale of all 2D elements. */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "ee_ctx.h"
#include "ee_mem.h"
#include "moh_config.h"
#include "widescreen.h"

#define GAME_PTR   0x005B4290u
#define WIDE_FLAG  0x9B74u
#define SCREEN_W   0x005B2684u
#define SCREEN_H   0x005B2688u
#define SCALE_X    0x005B268Cu
#define SCALE_Y    0x005B2690u
#define HALF_FOV   0.610865f /* 35 degrees, the game's normal horizontal half angle at 4:3 */

static float g_aspect = 0.0f, g_fov = 1.0f;

static void ws_init(void) {
    if (g_aspect != 0.0f) return;
    const char *s = moh_cfg_str("aspect", "16:9"), *c = strchr(s, ':');
    float a = (float)atof(s), b = c ? (float)atof(c + 1) : 1.0f, f = moh_cfg_float("fov", 1.0f);
    a = b > 0.0f ? a / b : 0.0f;
    if (!(a > 0.0f)) a = 16.0f / 9.0f;
    if (a < 4.0f / 3.0f + 0.005f) a = 4.0f / 3.0f;
    if (a > 2.4f) a = 2.4f;
    if (!(f > 0.0f)) f = 1.0f;
    g_fov = f < 0.6f ? 0.6f : f > 1.6f ? 1.6f : f;
    g_aspect = a;
}
float moh_aspect(void) { ws_init(); return g_aspect; }
float moh_fov(void) { ws_init(); return g_fov; }

/* Width of a 2D element in the game's picture relative to 4:3. */
static float ws_scale(void) { return (4.0f / 3.0f) / moh_aspect(); }
static int ws_on(void) { return moh_aspect() > 4.0f / 3.0f; }

static uint32_t rd32(EEContext *ctx, uint32_t a) {
    uint32_t v = 0;
    const uint8_t *p = ee_ptr(ctx, a);
    if (p) memcpy(&v, p, 4);
    return v;
}
static void wr32(EEContext *ctx, uint32_t a, uint32_t v) {
    uint8_t *p = ee_ptr(ctx, a);
    if (p) memcpy(p, &v, 4);
}
static float rdf(EEContext *ctx, uint32_t a) { uint32_t v = rd32(ctx, a); float f; memcpy(&f, &v, 4); return f; }
static void wrf(EEContext *ctx, uint32_t a, float f) { uint32_t v; memcpy(&v, &f, 4); wr32(ctx, a, v); }

/* Entry hook of the field of view setter 0x00130880(camera, half angle). */
void hle_ws_fov(EEContext *ctx) {
    /* Each unit has its own copy of atan(tan(35) * 4/3) in degrees, "the normal field of view when
     * wide"; these are the ones read. */
    static const uint32_t normal[] = { 0x005CA1F4u, 0x005EA85Cu, 0x0062ADE4u, 0x0062ADECu, 0x0062ADF4u, 0x0062AE3Cu };
    if (!ws_on() && moh_fov() == 1.0f) return;
    uint32_t game = rd32(ctx, GAME_PTR);
    if (game) wr32(ctx, game + WIDE_FLAG, 1u);
    float deg = atanf(tanf(HALF_FOV) * moh_fov() / ws_scale()) * 57.29578f;
    for (size_t i = 0; i < sizeof(normal) / sizeof(normal[0]); i++) wrf(ctx, normal[i], deg);
}

/* Entry hook of the camera's perspective setter 0x00130580(camera, horizontal half angle, vertical
 * half angle). Everything else comes from these two tangents: the projection sent to VU1, the
 * culling planes and the world-to-screen matrix. */
void hle_ws_perspective(EEContext *ctx) {
    if (!ws_on() && moh_fov() == 1.0f) return;
    uint32_t game = rd32(ctx, GAME_PTR);
    float done = game && rd32(ctx, game + WIDE_FLAG) && ctx->r[31].u32[0] < 0x00131000u ? 4.0f / 3.0f : 1.0f;
    ctx->f[12].f = atanf(tanf(ctx->f[12].f) * moh_fov() / (ws_scale() * done));
    ctx->f[13].f = atanf(tanf(ctx->f[13].f) * moh_fov());
}

/* 0x0012E618(display): makes a display current and sets the 2D scale from its size. */
void hle_ws_set_display(EEContext *ctx) {
    uint32_t d = ctx->r[4].u32[0], w = rd32(ctx, d + 8u), h = rd32(ctx, d + 0xCu), old = rd32(ctx, 0x004EDB0Cu);
    wr32(ctx, SCREEN_W, w);
    wr32(ctx, SCREEN_H, h);
    wrf(ctx, SCALE_X, (float)w * 0.0015625f * ws_scale());
    wrf(ctx, SCALE_Y, (float)(int32_t)h * (1.0f / 448.0f));
    if (old != d) {
        wr32(ctx, 0x004EDB0Cu, d);
        wr32(ctx, 0x004EDADCu, old);
    }
    ctx->r[2].s64[0] = (int32_t)old;
}

/* Entry hook of the view setup of the Flash menus 0x002B2F68(viewport, x, y): x' = scale X * (x + X).
 * Centres the 640 wide stage. */
void hle_ws_menu_view(EEContext *ctx) {
    float sx = rdf(ctx, SCALE_X);
    if (ws_on() && sx > 0.0f) ctx->f[12].f += (float)rd32(ctx, SCREEN_W) * 0.5f / sx - 320.0f;
}
