/* Host input: merges keyboard, mouse, script and XInput gamepad into one DualShock 2 state. */
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <math.h>
#include <string.h>
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include "ee_ctx.h"
#include "ee_mem.h"
#include "input_fps.h"

enum { B_SELECT = 1 << 0, B_L3 = 1 << 1, B_R3 = 1 << 2, B_START = 1 << 3, B_UP = 1 << 4, B_RIGHT = 1 << 5,
       B_DOWN = 1 << 6, B_LEFT = 1 << 7, B_L2 = 1 << 8, B_R2 = 1 << 9, B_L1 = 1 << 10, B_R1 = 1 << 11,
       B_TRIANGLE = 1 << 12, B_CIRCLE = 1 << 13, B_CROSS = 1 << 14, B_SQUARE = 1 << 15 };

/* ---- Gameplay detection and mouse look ---- */

static volatile ULONGLONG g_last_player_tick = 0;
static float g_mouse_rx = 0.0f, g_mouse_ry = 0.0f; /* right stick from the mouse for this game frame */

int moh_input_in_gameplay(void) {
    ULONGLONG t = g_last_player_tick;
    return t != 0 && GetTickCount64() - t < 700u; /* longer than one frame on a very slow host */
}

/* Seconds at full deflection per mouse count. The game turns by stick * rate * frame time, so
 * stick = counts * k / frame time turns the view by the same angle at any frame rate. */
static float mouse_k(void) {
    static float k = 0.0f;
    if (k == 0.0f) {
        const char *e = getenv("MOH_MOUSE_SENS");
        float s = e ? (float)atof(e) : 1.0f;
        if (!(s > 0.0f)) s = 1.0f;
        k = 0.0006f * s;
    }
    return k;
}

static float mouse_axis(float *carry, float add, float scale) {
    float v = *carry + add;
    float want = v * scale, used = want;
    if (used > 1.0f) used = 1.0f;
    if (used < -1.0f) used = -1.0f;
    v -= used / scale;
    /* A flick faster than the stick can turn finishes over the next frames; keep at most two. */
    float lim = 2.0f / scale;
    if (v > lim) v = lim;
    if (v < -lim) v = -lim;
    *carry = v;
    return used;
}

/* Entry hook of the player input update 0x001EE670 (tools/recomp.py ENTRY_HOOKS).
 * $a0 = controller object, port at +4; $f12 = frame time in seconds. */
void hle_player_input_tick(EEContext *ctx) {
    static float cx = 0.0f, cy = 0.0f;
    const uint8_t *port = ee_ptr(ctx, ctx->r[4].u32[0] + 4u);
    if (!port || *port != 0) return;
    g_last_player_tick = GetTickCount64();
    float dt = ctx->f[12].f;
    if (!(dt > 0.004f)) dt = 0.004f;
    if (dt > 0.25f) dt = 0.25f;
    float dx = g_moh_fps_input.mouse_dx, dy = g_moh_fps_input.mouse_dy;
    g_moh_fps_input.mouse_dx -= dx; /* the window thread may add between the read and here */
    g_moh_fps_input.mouse_dy -= dy;
    float scale = mouse_k() / dt;
    g_mouse_rx = mouse_axis(&cx, dx, scale);
    g_mouse_ry = mouse_axis(&cy, dy, scale);
}

/* ---- XInput gamepad ---- */

typedef struct { WORD wButtons; BYTE bLeftTrigger, bRightTrigger; SHORT sThumbLX, sThumbLY, sThumbRX, sThumbRY; } XiGamepad;
typedef struct { DWORD dwPacketNumber; XiGamepad Gamepad; } XiState;
typedef DWORD (WINAPI *XiGetStateFn)(DWORD, XiState *);

static XiGetStateFn load_xinput(void) {
    /* MOH_XINPUT_DLL=<path> loads another XInput implementation (tools/test/fake_xinput.c). */
    const char *over = getenv("MOH_XINPUT_DLL");
    const char *names[] = { over && *over ? over : "xinput1_4.dll", "xinput1_3.dll", "xinput9_1_0.dll" };
    for (int i = 0; i < 3; i++) {
        HMODULE m = LoadLibraryA(names[i]);
        XiGetStateFn fn = m ? (XiGetStateFn)(void *)GetProcAddress(m, "XInputGetState") : NULL;
        if (fn) return fn;
    }
    printf("[INPUT] XInput not available: no gamepad support\n");
    return NULL;
}

/* Radial dead zone, rescaled so that the edge of the dead zone maps to 0. */
static void xi_stick(SHORT x, SHORT y, float dead, float *ox, float *oy) {
    float fx = (float)x / 32767.0f, fy = (float)y / 32767.0f;
    float m = sqrtf(fx * fx + fy * fy);
    if (m <= dead) { *ox = *oy = 0.0f; return; }
    float t = (m > 1.0f ? 1.0f : m);
    t = (t - dead) / (1.0f - dead) / m;
    *ox = fx * t;
    *oy = -fy * t; /* XInput up is positive, DualShock up is 0 (negative here) */
}

static void poll_gamepad(MohPadState *p) {
    static int inited = 0, pad = -1;
    static ULONGLONG next_scan = 0;
    static XiGetStateFn get_state = NULL;
    if (!inited) { inited = 1; get_state = load_xinput(); }
    memset(p, 0, sizeof(*p));
    if (!get_state) return;
    XiState st;
    memset(&st, 0, sizeof(st));
    if (pad >= 0 && get_state((DWORD)pad, &st) != ERROR_SUCCESS) {
        printf("[INPUT] gamepad %d disconnected\n", pad);
        pad = -1;
    }
    if (pad < 0) {
        /* Asking for an empty slot is slow (device enumeration): scan every 2 s only. */
        ULONGLONG now = GetTickCount64();
        if (now < next_scan) return;
        next_scan = now + 2000u;
        for (int i = 0; i < 4 && pad < 0; i++) if (get_state((DWORD)i, &st) == ERROR_SUCCESS) pad = i;
        if (pad < 0) return;
        printf("[INPUT] gamepad connected: XInput slot %d\n", pad);
    }
    static int swap = -1;
    if (swap < 0) { const char *e = getenv("MOH_PAD_TRIGGERS"); swap = e && atoi(e) != 0; }
    static const struct { WORD xi; uint16_t ds; } map[] = {
        { 0x0001, B_UP }, { 0x0002, B_DOWN }, { 0x0004, B_LEFT }, { 0x0008, B_RIGHT }, { 0x0010, B_START },
        { 0x0020, B_SELECT }, { 0x0040, B_L3 }, { 0x0080, B_R3 }, { 0x1000, B_CROSS }, { 0x2000, B_CIRCLE },
        { 0x4000, B_SQUARE }, { 0x8000, B_TRIANGLE } };
    const XiGamepad *g = &st.Gamepad;
    uint16_t b = 0;
    for (size_t i = 0; i < sizeof(map) / sizeof(map[0]); i++) if (g->wButtons & map[i].xi) b |= map[i].ds;
    int lb = (g->wButtons & 0x0100) != 0, rb = (g->wButtons & 0x0200) != 0;
    int lt = g->bLeftTrigger > 40, rt = g->bRightTrigger > 40;
    if (swap ? lt : lb) b |= B_L1;
    if (swap ? rt : rb) b |= B_R1;
    if (swap ? lb : lt) b |= B_L2;
    if (swap ? rb : rt) b |= B_R2;
    p->buttons = b;
    xi_stick(g->sThumbLX, g->sThumbLY, 0.20f, &p->lx, &p->ly);
    xi_stick(g->sThumbRX, g->sThumbRY, 0.20f, &p->rx, &p->ry);
}

/* ---- Merge ---- */

static float clamp1(float v) { return v < -1.0f ? -1.0f : v > 1.0f ? 1.0f : v; }

static void input_log(const MohPadState *s, int playing) {
    static int on = -1, last_playing = -1;
    static MohPadState last;
    if (on < 0) { const char *e = getenv("MOH_INPUT_LOG"); on = e && atoi(e) != 0; }
    if (!on) return;
    if (playing == last_playing && s->buttons == last.buttons && fabsf(s->lx - last.lx) < 0.05f && fabsf(s->ly - last.ly) < 0.05f &&
        fabsf(s->rx - last.rx) < 0.05f && fabsf(s->ry - last.ry) < 0.05f) return;
    last = *s;
    last_playing = playing;
    printf("[INPUT] gameplay=%d buttons=0x%04X l=(%.2f,%.2f) r=(%.2f,%.2f)\n", playing, s->buttons,
           (double)s->lx, (double)s->ly, (double)s->rx, (double)s->ry);
}

void moh_input_merge(uint32_t ui_state, MohPadState *out) {
    const MohFpsInput *in = &g_moh_fps_input;
    int playing = moh_input_in_gameplay();
    MohPadState gp;
    poll_gamepad(&gp);
    if (!playing) g_mouse_rx = g_mouse_ry = 0.0f;

    uint16_t b = in->pad_buttons;
    /* Keyboard Enter (START) also confirms outside gameplay: CIRCLE ("Yes") in the Yes/No dialogue
     * (ui_state 12), CROSS ("OK") in other menus. A gamepad's own START stays START. */
    if ((b & B_START) && !playing) {
        if (ui_state == 12u) b = (uint16_t)((b & ~B_CROSS) | B_CIRCLE);
        else b |= B_CROSS;
    }
    out->buttons = (uint16_t)(b | gp.buttons);
    out->lx = clamp1(in->lx + gp.lx);
    out->ly = clamp1(in->ly + gp.ly);
    out->rx = clamp1(in->rx + gp.rx + g_mouse_rx);
    out->ry = clamp1(in->ry + gp.ry + g_mouse_ry);
    input_log(out, playing);
}
