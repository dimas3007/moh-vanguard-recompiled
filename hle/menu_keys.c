/* Key names in the Flash menus. Footers and yes/no questions of the front end draw pictures of the PS2
 * buttons. While keyboard and mouse are in use the picture is left out and the name of the bound key is
 * written in its place, in the font of the text beside it. (Texts with buttons inside them, such as
 * the pause menu's, are handled by hle_prompt_text in hle/input.c.) */
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include "ee_ctx.h"
#include "ee_mem.h"

#define MENU_MATRIX 0x006327C0u     /* 4x4, row vectors, shape to stage */
#define TEXT_DRAW   0x002B4600u
#define ALIGN_TABLE 0x00568C80u     /* jump table of the text's alignment, 5 entries */
#define ALIGN_RIGHT 0x002B465Cu     /* ... the one for "right" */
#define ALIGN_CENTRE 0x002B4668u
#define FRAME       0x004F04CCu
#define SCRATCH     0x000F0800u     /* unused guest memory, see PROMPT_BUF in hle/input.c */
#define TEXT_SIZE   0x64u           /* +8/+0x10 left/right, +0xC/+0x14 top/bottom, +0x18 width, +0x34 alignment, +0x60 UTF-16 string */

extern void moh_dispatch(EEContext *ctx, uint32_t pc);
extern void hle_ws_menu_shape(EEContext *ctx);
extern void hle_ws_menu_text(EEContext *ctx);
extern const char *moh_menu_key_label(uint16_t button); /* hle/input.c; NULL = draw the picture */
extern void moh_menu_circle_yes(void);
extern void moh_menu_help(uint16_t button, float l, float t, float r, float b); /* hle/menu_mouse.c */

static uint32_t rd(EEContext *ctx, uint32_t a) { return ee_rd32(ctx, a); }
static float rdf(EEContext *ctx, uint32_t a) { uint32_t u = rd(ctx, a); float f; memcpy(&f, &u, 4); return f; }
static void wrf(EEContext *ctx, uint32_t a, float f) { uint32_t u; memcpy(&u, &f, 4); ee_wr32(ctx, a, u); }

static uint32_t checksum(uint32_t v, const uint8_t *p, size_t n) {
    for (size_t i = 0; i < n; i++) v = (v ^ p[i]) * 16777619u;
    return v;
}

static int in_ram(uint32_t a, uint32_t n) { return a >= 0x00100000u && a < 0x02000000u - n && !(a & 3u); }

/* Pad button shown by a shape, 0 for any other shape. The pictures are 32x32 with 8 bit colours; they are
 * recognised by their contents, because each menu file numbers and places them differently.
 * Shape: +0 states, +0x6C/+0x7C bounding box; states +0x34 texture; texture +4 image header; image header
 * +0x44 pixels, +0x2C colours. */
static uint16_t shape_button(EEContext *ctx, uint32_t m) {
    static const struct { uint32_t sum; uint16_t button; } ICONS[] = {
        { 0x0BB64CC1u, 1u << 12 }, /* triangle */
        { 0x87D072F7u, 1u << 15 }, /* square */
        { 0xD3B868A1u, 1u << 13 }, /* circle */
        { 0xC4E42E7Au, 1u << 11 }, /* r1 */
        { 0xBCF28813u, 1u << 10 }, /* l1 */
        { 0x3C0B0CD7u, 1u << 14 }, /* cross */
        { 0x2890CA32u, 1u << 9 }, /* r2 */
        { 0xD0289B60u, 1u << 8 }, /* l2 */
    };
    if (!in_ram(m, 0x100u) || rdf(ctx, m + 0x7Cu) - rdf(ctx, m + 0x6Cu) != 32.0f || rdf(ctx, m + 0x80u) - rdf(ctx, m + 0x70u) != 32.0f) return 0;
    uint32_t p = rd(ctx, m), t = in_ram(p, 0x40u) ? rd(ctx, p + 0x34u) : 0u, h = in_ram(t, 0x10u) ? rd(ctx, t + 4u) : 0u;
    uint32_t px = in_ram(h, 0x48u) ? rd(ctx, h + 0x44u) : 0u, cl = in_ram(h, 0x40u) ? rd(ctx, h + 0x2Cu) : 0u;
    if (!in_ram(px, 1024u) || !in_ram(cl, 1024u)) return 0;
    uint32_t sum = checksum(checksum(2166136261u, ee_ptr(ctx, px), 1024), ee_ptr(ctx, cl), 1024);
    for (size_t i = 0; i < sizeof(ICONS) / sizeof(ICONS[0]); i++) if (ICONS[i].sum == sum) return ICONS[i].button;
    return 0;
}

/* Texts of the last frame and of this one, as they were drawn. A picture's text can come before or after it,
 * so the picture looks for its text in the last frame. */
typedef struct { uint8_t obj[TEXT_SIZE], matrix[64]; float left, right, top, middle; int yes; char s[32]; } Text;
#define MAX_TEXTS 128 /* the typewriter for the profile name has 60 */
static Text g_text[2][MAX_TEXTS];
static int g_texts[2], g_cur;
static uint32_t g_frame;

static void new_frame(EEContext *ctx) {
    uint32_t f = rd(ctx, FRAME);
    if (f == g_frame) return;
    g_cur ^= 1;
    g_texts[g_cur] = 0;
    if (f != g_frame + 1u) g_texts[g_cur ^ 1] = 0;
    g_frame = f;
}

static int s_inside; /* the text on its way is a key name */

/* Write the key's name in the style of text x, ending at stage position `right`. */
static void draw_label(EEContext *ctx, const Text *x, const char *label, float right) {
    uint32_t align = 0;
    float scale, move;
    uint8_t matrix[64];
    char s[28];
    memcpy(&scale, x->matrix, 4);
    memcpy(&move, x->matrix + 0x30, 4);
    while (align < 5u && rd(ctx, ALIGN_TABLE + 4u * align) != ALIGN_RIGHT) align++;
    if (align == 5u) return;
    snprintf(s, sizeof(s), "(%.24s)", label);
    uint16_t *w = (uint16_t *)(void *)ee_ptr(ctx, SCRATCH + TEXT_SIZE);
    for (size_t i = 0; i <= strlen(s); i++) w[i] = (uint8_t)s[i];
    memcpy(ee_ptr(ctx, SCRATCH), x->obj, TEXT_SIZE);
    right = (right - move) / scale;
    wrf(ctx, SCRATCH + 8u, right - 200.0f);
    wrf(ctx, SCRATCH + 0x10u, right);
    wrf(ctx, SCRATCH + 0x18u, 0.0f);
    ee_wr32(ctx, SCRATCH + 0x34u, align);
    ee_wr32(ctx, SCRATCH + 0x60u, SCRATCH + TEXT_SIZE);
    memcpy(matrix, ee_ptr(ctx, MENU_MATRIX), 64);
    memcpy(ee_ptr(ctx, MENU_MATRIX), x->matrix, 64);
    EECpuSave sv;
    EE_CPU_SAVE(ctx, sv);
    ctx->r[4].u64[0] = SCRATCH;
    s_inside = 1;
    moh_dispatch(ctx, TEXT_DRAW);
    s_inside = 0;
    EE_CPU_RESTORE(ctx, sv);
    memcpy(ee_ptr(ctx, MENU_MATRIX), matrix, 64);
}

/* Skip hook of 0x002B1870(shape, mask): draw one shape. */
int hle_menu_shape(EEContext *ctx) {
    uint32_t m = ctx->r[4].u32[0];
    uint16_t b = ctx->r[5].u32[0] == 0 ? shape_button(ctx, m) : 0;
    if (b) {
        new_frame(ctx);
        const Text *t = g_text[g_cur ^ 1], *best = NULL;
        int n = g_texts[g_cur ^ 1];
        float right = rdf(ctx, m + 0x7Cu) * rdf(ctx, MENU_MATRIX) + rdf(ctx, MENU_MATRIX + 0x30u);
        float y = (rdf(ctx, m + 0x70u) + rdf(ctx, m + 0x80u)) * 0.5f * rdf(ctx, MENU_MATRIX + 0x14u) + rdf(ctx, MENU_MATRIX + 0x34u);
        float nearest = 1e9f;
        for (int i = 0; i < n; i++) { /* the nearest text to the right, on the same line */
            float dy = fabsf(y - t[i].middle), dx = fabsf(t[i].left - right);
            if (dy > 12.0f || t[i].left < right - 8.0f || dx > 40.0f || dy * 2.0f + dx >= nearest) continue;
            nearest = dy * 2.0f + dx;
            best = &t[i];
        }
        if (best && b == 1u << 13 && best->yes) moh_menu_circle_yes();
        const char *label = best ? moh_menu_key_label(b) : NULL;
        if (best) {
            float bottom = best->middle * 2.0f - best->top;
            moh_menu_help(b, right - (label ? 9.0f * (float)(strlen(label) + 2) : 32.0f * rdf(ctx, MENU_MATRIX)), best->top, best->right, bottom);
        }
        else { /* player setup: the text is above and below the picture, or further away */
            float left = right - 32.0f * rdf(ctx, MENU_MATRIX);
            moh_menu_help(b, left - 12.0f, y - 14.0f, right + (b == 1u << 12 ? 40.0f : 12.0f), y + 30.0f);
        }
        if (label) {
            float left = best->left, top = best->top;
            for (int i = 0; i < n; i++) /* once more for each layer: shadow and text */
                if (t[i].left < left + 3.0f && t[i].left > left - 3.0f && t[i].top < top + 3.0f && t[i].top > top - 3.0f)
                    draw_label(ctx, &t[i], label, right + t[i].left - left);
            return 1;
        }
    }
    hle_ws_menu_shape(ctx);
    return 0;
}

/* Entry hook of 0x002B4600(text): draw one text. */
void hle_menu_text(EEContext *ctx) {
    if (s_inside) return;
    uint32_t t = ctx->r[4].u32[0];
    hle_ws_menu_text(ctx); /* sets the text's own matrix */
    new_frame(ctx);
    uint32_t str = in_ram(t, TEXT_SIZE) ? rd(ctx, t + 0x60u) : 0u;
    if (!ctx->r[4].u32[0] || g_texts[g_cur] == MAX_TEXTS || !in_ram(str & ~3u, 16u)) return;
    const uint16_t *w = (const uint16_t *)(const void *)ee_ptr(ctx, str);
    Text *x = &g_text[g_cur][g_texts[g_cur]];
    float sx = rdf(ctx, MENU_MATRIX), sy = rdf(ctx, MENU_MATRIX + 0x14u), dx = rdf(ctx, MENU_MATRIX + 0x30u), dy = rdf(ctx, MENU_MATRIX + 0x34u);
    float left = rdf(ctx, t + 8u), right = rdf(ctx, t + 0x10u), width = rdf(ctx, t + 0x18u);
    if (sx <= 0.0f || !w[0]) return;
    if (width > 0.0f && width < right - left) {
        uint32_t align = rd(ctx, t + 0x34u);
        align = align < 5u ? rd(ctx, ALIGN_TABLE + 4u * align) : 0u;
        if (align == ALIGN_RIGHT) left = right - width;
        else if (align == ALIGN_CENTRE) left = (left + right - width) * 0.5f;
        right = left + width;
    }
    x->left = left * sx + dx; x->right = right * sx + dx;
    float line = fminf(24.0f * rdf(ctx, t + 0x30u) + 6.0f, rdf(ctx, t + 0x14u) - rdf(ctx, t + 0xCu)); /* height of the first line */
    x->top = rdf(ctx, t + 0xCu) * sy + dy;
    x->middle = x->top + line * 0.5f * sy;
    x->yes = w[0] == 'Y' && w[1] == 'e' && w[2] == 's' && !w[3];
    size_t n = 0;
    for (; n < sizeof(x->s) - 1 && w[n]; n++) x->s[n] = w[n] < 128 ? (char)w[n] : '?';
    x->s[n] = 0;
    memcpy(x->obj, ee_ptr(ctx, t), TEXT_SIZE);
    memcpy(x->matrix, ee_ptr(ctx, MENU_MATRIX), 64);
    g_texts[g_cur]++;
}

/* Text of the last frame at a position; *middle = its centre. */
int moh_menu_text_at(float x, float y, char *out, size_t n, float *middle) {
    const Text *t = g_text[g_cur ^ 1];
    for (int i = 0; i < g_texts[g_cur ^ 1]; i++) {
        if (x < t[i].left - 8.0f || x > t[i].right + 8.0f || fabsf(y - t[i].middle) > 16.0f) continue;
        *middle = (t[i].left + t[i].right) * 0.5f;
        snprintf(out, n, "%s", t[i].s);
        return 1;
    }
    return 0;
}

/* Text of the last frame nearest to the middle of the screen, on the line at y. */
int moh_menu_text_centre(float y, char *out, size_t n, float *x) {
    const Text *t = g_text[g_cur ^ 1];
    float best = 1e9f;
    for (int i = 0; i < g_texts[g_cur ^ 1]; i++) {
        float m = (t[i].left + t[i].right) * 0.5f, d = fabsf(m - 427.0f);
        if (fabsf(y - t[i].middle) > 20.0f || d >= best) continue;
        best = d;
        *x = m;
        snprintf(out, n, "%s", t[i].s);
    }
    return best < 1e9f;
}

/* Position of text i of the last frame; 0 = there are not that many. */
int moh_menu_text(int i, float *left, float *right, float *middle) {
    const Text *t = &g_text[g_cur ^ 1][i];
    if (i >= g_texts[g_cur ^ 1]) return 0;
    *left = t->left; *right = t->right; *middle = t->middle;
    return 1;
}
