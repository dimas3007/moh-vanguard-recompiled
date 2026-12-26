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
#define MENU_MATRIX 0x006327C0u /* 4x4, row vectors, shape to stage */
#define STAGE_W    854.0f
#define STAGE_H    480.0f
#define SCREEN_H   0x005B2688u
#define SCALE_X    0x005B268Cu
#define SCALE_Y    0x005B2690u
#define HALF_FOV   0.610865f /* 35 degrees, the game's normal horizontal half angle at 4:3 */

static float g_aspect = 0.0f, g_fov = 1.0f;

static void ws_init(void) {
    if (g_aspect != 0.0f) return;
    const char *s = moh_cfg_str("aspect", "16:9"), *c = strpbrk(s, ":/");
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

/* Called in the 2D element layout 0x00291D20 (tools/recomp.py MID_HOOKS) with $s0 = element, +0x20
 * its X from the screen anchor. Side anchors keep HUD elements at their side; a row as wide as the
 * 4:3 screen (pause menu options) is a menu and is centred as a whole instead. */
void hle_ws_hud_anchor(EEContext *ctx) {
    uint32_t e = ctx->r[16].u32[0], side = rd32(ctx, e + 0x4Cu) & 0x38u;
    float s = ws_scale(), width = rdf(ctx, e + 0x3Cu);
    if (!ws_on() || rd32(ctx, e) != 0u || (side != 8u && side != 0x10u) || width < 480.0f) return;
    float x = rdf(ctx, e + 0x20u), mid = (float)rd32(ctx, SCREEN_W) * 0.5f;
    if (side == 0x10u) x -= width * (1.0f - s); /* the 4:3 position */
    wrf(ctx, e + 0x20u, mid + (x - mid) * s);
}

/* 0x00250448, $s2 = request: scripted text without a side anchor belongs to the centred 4:3 area. */
void hle_ws_script_text(EEContext *ctx) {
    uint32_t e = ctx->r[18].u32[0];
    if (!ws_on() || (rd32(ctx, e + 0x3Cu) & 0x38u)) return;
    wrf(ctx, e + 0x20u, rdf(ctx, e + 0x20u) + (float)rd32(ctx, SCREEN_W) * 0.5f * (1.0f - ws_scale()));
}

/* 0x002C0268 places a movie: $f22/$f21 = X/Y scale, $f23/$f24 = left/top, $f6/$f5 = width/height
 * of the picture. The logo and the attract movie are 640x448, 4:3: they keep their shape, with black sides.
 * The title movie behind the main menu ($s4 = 1, stage units) is enlarged evenly like the other menu backdrops.
 * The story movies are 640x368, made with square pixels (lettering and logos have the same shape in both
 * sizes): 1.74 wide. They cover the screen, which cuts 2% at 16:9. Where that would cut more than
 * MOVIE_CUT (21:9, or nearly 4:3), the whole picture is shown with black bars. */
#define MOVIE_CUT 0.1f
void hle_ws_movie_place(EEContext *ctx) {
    if (!ws_on()) return;
    float s = ws_scale();
    if (ctx->r[20].u32[0] == 1u) {
        ctx->f[22].f /= s;
        ctx->f[21].f /= s;
        ctx->f[23].f = STAGE_W * 0.5f - (STAGE_W * 0.5f - ctx->f[23].f) / s;
        ctx->f[24].f = STAGE_H * 0.5f - (STAGE_H * 0.5f - ctx->f[24].f) / s;
    } else if (ctx->f[5].f > 0.0f && ctx->f[6].f / ctx->f[5].f > 1.5f) {
        float pw = ctx->f[6].f, ph = ctx->f[5].f, w = (float)rd32(ctx, SCREEN_W), h = (float)rd32(ctx, SCREEN_H);
        float rel = pw / ph / moh_aspect(); /* shape of the picture relative to the screen */
        int cover = (rel < 1.0f ? rel : 1.0f / rel) >= 1.0f - MOVIE_CUT;
        int by_width = cover == (rel < 1.0f);
        float over = 1.0f + 2.0f / w; /* a pixel beyond each side: the picture starts half a pixel late */
        float show_w = over * (by_width ? w : w * rel), show_h = over * (by_width ? h / rel : h);
        ctx->f[22].f = show_w / pw;
        ctx->f[21].f = show_h / ph;
        ctx->f[23].f = (w - show_w) * 0.5f;
        ctx->f[24].f = (h - show_h) * 0.5f;
    } else {
        float mid = (float)rd32(ctx, SCREEN_W) * 0.5f;
        ctx->f[22].f *= s;
        ctx->f[23].f = mid - (mid - ctx->f[23].f) * s;
    }
}

/* Entry hook of 0x00317780(player, list, line): movie subtitles. Player: +0 X offset, +8 X scale;
 * line: +0 X of its box (integer). */
void hle_ws_movie_text(EEContext *ctx) {
    uint32_t p = ctx->r[4].u32[0], line = ctx->r[6].u32[0];
    if (!ws_on() || !line) return;
    float s = ws_scale(), x = (float)(int32_t)rd32(ctx, line);
    wrf(ctx, p, ((float)rd32(ctx, SCREEN_W) * 0.5f - x) * (1.0f - s));
    wrf(ctx, p + 8u, s);
}

/* 0x002A5CA8 sizes the cinematic bars for a 16:9 picture; the height is negative on wider screens. */
void hle_ws_letterbox(EEContext *ctx) {
    if (ctx->r[16].s32[0] < 0) ctx->r[16].u64[0] = 0;
}

/* Sniper scope (SniperScopeFilter, 0x0015AEC0): $f16/$f18 = left/right texture coordinate of the scope
 * picture, 0..1 over the whole screen. The circle stays round in the middle and the clamped black edge
 * of the picture covers the sides. */
void hle_ws_scope(EEContext *ctx) {
    if (!ws_on()) return;
    float half = 0.5f / ws_scale();
    ctx->f[16].f = 0.5f - half;
    ctx->f[18].f = 0.5f + half;
}

/* The scope's dark frame (0x0028DA60): 4 vertices of 0x18 bytes at $a1 = texture U, V, X, Y; $s2 = weapon,
 * +0x12AC its picture. Same treatment; the picture's EAGL texture gets clamped wrap modes. */
void hle_ws_scope_frame(EEContext *ctx) {
    if (!ws_on()) return;
    uint32_t v = ctx->r[5].u32[0], pic = rd32(ctx, ctx->r[18].u32[0] + 0x12ACu), tex = pic ? rd32(ctx, pic + 4u) : 0u;
    if (tex) wr32(ctx, tex + 0x10u, (rd32(ctx, tex + 0x10u) & ~0x3Fu) | 0x15u);
    for (uint32_t i = 0; i < 4u; i++) wrf(ctx, v + i * 0x18u, 0.5f + (rdf(ctx, v + i * 0x18u) - 0.5f) / ws_scale());
}

/* Loading screen: four vertices of 0x18 bytes at $a1, X at +8, Y at +0xC. The picture (4 tiles, drawn in
 * 0x002BEBB0) is 4:3 and has the empty progress bar painted in at Y 358..365. It is enlarged upwards
 * from the bar until its shape is right, so the bar stays on its line. The red bar on top follows the
 * painted one; the emblem keeps its shape around the same point of the picture. */
#define LOAD_BAR_Y 361.5f
static void load_scale_y(EEContext *ctx, uint32_t v) {
    float mid = LOAD_BAR_Y * rdf(ctx, SCALE_Y);
    for (uint32_t i = 0; i < 4u; i++) wrf(ctx, v + i * 0x18u + 0xCu, mid + (rdf(ctx, v + i * 0x18u + 0xCu) - mid) / ws_scale());
}
/* Vertex +4 = texture V. The enlarged tiles (224 rows) stay half a row inside, or the filter mixes in the
 * unused row below the picture. */
void hle_ws_load_picture(EEContext *ctx) {
    if (!ws_on()) return;
    uint32_t v = ctx->r[5].u32[0];
    load_scale_y(ctx, v);
    for (uint32_t i = 0; i < 4u; i++) wrf(ctx, v + i * 0x18u + 4u, (0.5f + rdf(ctx, v + i * 0x18u + 4u) * 223.0f) / 224.0f);
    /* Cut at the top of the screen: at 21:9 the upper tiles start so far above it that they vanish. */
    uint32_t top = v, low = v;
    for (uint32_t i = 1; i < 4u; i++) {
        uint32_t p = v + i * 0x18u;
        if (rdf(ctx, p + 0xCu) < rdf(ctx, top + 0xCu)) top = p;
        if (rdf(ctx, p + 0xCu) > rdf(ctx, low + 0xCu)) low = p;
    }
    float y0 = rdf(ctx, top + 0xCu), y1 = rdf(ctx, low + 0xCu), v0 = rdf(ctx, top + 4u), v1 = rdf(ctx, low + 4u);
    if (y0 >= 0.0f || y1 <= 0.0f) return;
    for (uint32_t i = 0; i < 4u; i++) {
        uint32_t p = v + i * 0x18u;
        if (rdf(ctx, p + 0xCu) != y0) continue;
        wrf(ctx, p + 0xCu, 0.0f);
        wrf(ctx, p + 4u, v0 - y0 / (y1 - y0) * (v1 - v0));
    }
}

void hle_ws_load_emblem(EEContext *ctx) {
    if (!ws_on()) return;
    uint32_t v = ctx->r[5].u32[0];
    float s = ws_scale(), lo = rdf(ctx, v + 8u), hi = lo;
    for (int i = 1; i < 4; i++) {
        float x = rdf(ctx, v + (uint32_t)i * 0x18u + 8u);
        if (x < lo) lo = x;
        if (x > hi) hi = x;
    }
    float mid = (lo + hi) * 0.5f;
    for (uint32_t i = 0; i < 4u; i++) wrf(ctx, v + i * 0x18u + 8u, rdf(ctx, v + i * 0x18u + 8u) + mid / s - mid);
}
void hle_ws_load_bar(EEContext *ctx) {
    if (!ws_on()) return;
    uint32_t v = ctx->r[5].u32[0];
    for (uint32_t i = 0; i < 4u; i++) wrf(ctx, v + i * 0x18u + 8u, rdf(ctx, v + i * 0x18u + 8u) / ws_scale());
    load_scale_y(ctx, v);
}

/* Entry hook of the 2D element layout 0x00291D20(element). The game gives covers of the whole screen the
 * width 640 / X scale as an integer; the part cut off left a line open at the left edge.
 * MOH_WS_LOG=1 prints the layout of each element when it changes. */
void hle_ws_hud_layout(EEContext *ctx) {
    float full = ws_on() ? 640.0f / ws_scale() : 0.0f, w = ws_on() ? rdf(ctx, ctx->r[4].u32[0] + 0x3Cu) : 0.0f;
    if (w > 640.0f && w < full && full - w < 1.0f) wrf(ctx, ctx->r[4].u32[0] + 0x3Cu, ceilf(full));
    static int on = -1;
    if (on < 0) on = moh_cfg_int("ws_log", 0);
    if (!on) return;
    static uint32_t seen[4096][2];
    uint32_t e = ctx->r[4].u32[0];
    uint32_t h = rd32(ctx, e + 0x20u) * 31u ^ rd32(ctx, e + 0x24u) ^ rd32(ctx, e + 0x3Cu) * 7u ^ rd32(ctx, e + 0x4Cu) * 131u ^ rd32(ctx, e + 0x74u) * 65537u ^ rd32(ctx, e + 0x10u);
    uint32_t *s = seen[(e >> 4) & 4095u];
    if (s[0] == e && s[1] == h) return;
    s[0] = e; s[1] = h;
    printf("[WS] el=%08X vt=%08X ra=%08X parent=%08X off=(%.1f,%.1f) pos=(%.1f,%.1f) size=(%.1f,%.1f) pf=%X sf=%X dirty=%X crc=%08X\n",
           e, rd32(ctx, e + 0xB0u), ctx->r[31].u32[0], rd32(ctx, e), rdf(ctx, e + 0x10u), rdf(ctx, e + 0x14u), rdf(ctx, e + 0x20u), rdf(ctx, e + 0x24u),
           rdf(ctx, e + 0x3Cu), rdf(ctx, e + 0x40u), rd32(ctx, e + 0x48u), rd32(ctx, e + 0x4Cu), rd32(ctx, e + 0x74u), rd32(ctx, e + 0x30u));
}

/* Menu shapes. The Flash stage is 854x480, already 16:9, and the PS2 shows its middle 640x448. Text and
 * buttons were laid out for that middle part, and the cloud pictures only cover it. Pictures of
 * about the 4:3 size are enlarged evenly around the stage centre until they fill the screen; the
 * full-stage plain covers (fades) are widened when the screen is wider than the stage. */
static uint32_t s_matrix[16];
static int s_matrix_changed;

/* Entry hook of 0x002B0F28: the menus set the next shape's matrix. */
void hle_ws_menu_matrix(EEContext *ctx) { (void)ctx; s_matrix_changed = 0; }

static void menu_matrix_restore(EEContext *ctx) {
    if (s_matrix_changed)
        for (uint32_t i = 0; i < 16u; i++) wr32(ctx, MENU_MATRIX + 4u * i, s_matrix[i]);
    s_matrix_changed = 0;
}

/* Flash text setup (0x002B4238), scales already multiplied by the 2D scale. $f2/$f3 = X/Y scale: the
 * retail code moves the baseline by the X scale, which is only right while both are equal. */
void hle_ws_menu_text_base(EEContext *ctx) { ctx->f[2].f = ctx->f[3].f; }

/* $f0 = measured width in screen units; the menus place things beside the text with it, in stage units. */
void hle_ws_menu_text_width(EEContext *ctx) {
    float sx = rdf(ctx, SCALE_X);
    if (ws_on() && sx > 0.0f) ctx->f[0].f /= sx;
}

/* Entry hook of 0x002B4600(text): +8/+0x10 left/right of its box, +0x18 its width, +0x34 alignment.
 * Screens wider than 16:9 would show text parked beside the stage; the function draws nothing for a
 * null text. */
void hle_ws_menu_text(EEContext *ctx) {
    uint32_t t = ctx->r[4].u32[0], align;
    if (!ws_on() || !t) return;
    menu_matrix_restore(ctx);
    float a = rdf(ctx, MENU_MATRIX), b = rdf(ctx, MENU_MATRIX + 0x30u);
    float left = rdf(ctx, t + 8u), right = rdf(ctx, t + 0x10u), width = rdf(ctx, t + 0x18u);
    if (width > 0.0f && width < right - left) {
        align = rd32(ctx, t + 0x34u);
        align = align < 5u ? rd32(ctx, 0x00568C80u + 4u * align) : 0u; /* the function's jump table */
        if (align == 0x002B465Cu) left = right - width;
        else if (align == 0x002B4668u) { left = (left + right - width) * 0.5f; right = left + width; }
        else right = left + width;
    }
    if (right * a + b <= 0.0f || left * a + b >= STAGE_W) ctx->r[4].u64[0] = 0;
}

static void menu_cover(EEContext *ctx, uint32_t model) {
    float m[16], lo[2], hi[2];
    menu_matrix_restore(ctx);
    for (uint32_t i = 0; i < 16u; i++) {
        s_matrix[i] = rd32(ctx, MENU_MATRIX + 4u * i);
        m[i] = rdf(ctx, MENU_MATRIX + 4u * i);
    }
    for (uint32_t c = 0; c < 2u; c++) { /* bounding box, model +0x6C and +0x7C, on the stage */
        float x0 = rdf(ctx, model + 0x6Cu) * m[c], x1 = rdf(ctx, model + 0x7Cu) * m[c];
        float y0 = rdf(ctx, model + 0x70u) * m[4u + c], y1 = rdf(ctx, model + 0x80u) * m[4u + c];
        lo[c] = fminf(x0, x1) + fminf(y0, y1) + m[12u + c];
        hi[c] = fmaxf(x0, x1) + fmaxf(y0, y1) + m[12u + c];
    }
    if (hi[0] <= 1.0f || lo[0] >= STAGE_W - 1.0f) { /* parked beside the stage: keep it out of sight */
        wrf(ctx, MENU_MATRIX + 0x30u, m[12] + (hi[0] <= 1.0f ? -2000.0f : 2000.0f));
        s_matrix_changed = 1;
        return;
    }
    float w = hi[0] - lo[0], shown = 640.0f / ws_scale(), k[2] = { 1.0f, 1.0f };
    if (hi[1] - lo[1] < 440.0f || fabsf(lo[0] + hi[0] - STAGE_W) > 40.0f) return;
    if (w > 630.0f && w < 720.0f) k[0] = k[1] = 1.0f / ws_scale();
    else if (w >= 720.0f && w < shown + 8.0f) k[0] = (shown + 8.0f) / w;
    else return;
    for (uint32_t c = 0; c < 2u; c++) {
        float mid = c ? STAGE_H * 0.5f : STAGE_W * 0.5f;
        wrf(ctx, MENU_MATRIX + 4u * c, m[c] * k[c]);
        wrf(ctx, MENU_MATRIX + 0x10u + 4u * c, m[4u + c] * k[c]);
        wrf(ctx, MENU_MATRIX + 0x30u + 4u * c, (m[12u + c] - mid) * k[c] + mid);
    }
    s_matrix_changed = 1;
}

/* Entry hook of 0x002B1870(shape, mask): draw one shape. MOH_WS_LOG=1 lists them. */
void hle_ws_menu_shape(EEContext *ctx) {
    if (ws_on()) menu_cover(ctx, ctx->r[4].u32[0]);
    static int on = -1;
    if (on < 0) on = moh_cfg_int("ws_log", 0);
    if (!on) return;
    static uint32_t seen[1024];
    uint32_t m = ctx->r[4].u32[0], h = m;
    float f[24];
    for (int i = 0; i < 16; i++) { f[i] = rdf(ctx, MENU_MATRIX + 4u * (uint32_t)i); }
    for (int i = 0; i < 16; i++) h = h * 16777619u ^ rd32(ctx, MENU_MATRIX + 4u * (uint32_t)i);
    if (seen[h & 1023u] == h) return;
    seen[h & 1023u] = h;
    printf("[WSM] shape=%08X mask=%u scale=(%.3f,%.3f,%.3f,%.3f) at=(%.1f,%.1f) model:", m, ctx->r[5].u32[0], f[0], f[1], f[4], f[5], f[12], f[13]);
    for (uint32_t o = 0x6Cu; o < 0x9Cu; o += 4u) printf(" %.1f", rdf(ctx, m + o));
    printf(" a=%.2f\n", rdf(ctx, 0x006327A0u));
}

/* Debug: 2D polygons, drawn by 0x0013AA90(texture, vertices, count, primitive). */
void hle_ws_poly(EEContext *ctx) {
    static int on = -1;
    if (on < 0) on = moh_cfg_int("ws_log", 0);
    if (!on) return;
    static uint32_t seen[1024];
    uint32_t v = ctx->r[5].u32[0], n = ctx->r[6].u32[0], h = ctx->r[31].u32[0] ^ ctx->r[4].u32[0] * 31u;
    float lo[2] = { 1e9f, 1e9f }, hi[2] = { -1e9f, -1e9f };
    for (uint32_t i = 0; i < n && i < 64u; i++)
        for (uint32_t c = 0; c < 2u; c++) {
            float x = rdf(ctx, v + i * 0x18u + 8u + 4u * c);
            lo[c] = fminf(lo[c], x); hi[c] = fmaxf(hi[c], x);
        }
    h ^= (uint32_t)(int)(lo[0] + hi[0] * 7.0f + lo[1] * 61.0f + hi[1] * 997.0f) * 2654435761u;
    if (seen[h >> 22] == h) return;
    seen[h >> 22] = h;
    printf("[WSP] ra=%08X tex=%08X n=%u prim=%u x %.1f..%.1f y %.1f..%.1f\n", ctx->r[31].u32[0], ctx->r[4].u32[0], n, ctx->r[7].u32[0], lo[0], hi[0], lo[1], hi[1]);
}
