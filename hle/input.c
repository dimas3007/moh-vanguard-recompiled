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
static volatile LONG g_menu_polled = 0; /* a menu took input after the last player update */

int moh_input_in_gameplay(void) {
    ULONGLONG t = g_last_player_tick;
    /* The time limit covers cutscenes and loading, which poll neither; it must be longer than one
     * frame on a very slow host. */
    return t != 0 && !g_menu_polled && GetTickCount64() - t < 2000u;
}

/* Entry hook of the menu input poll 0x002AB4E8. */
void hle_menu_input_tick(EEContext *ctx) {
    (void)ctx;
    g_menu_polled = 1;
}

/* Radians per mouse count at the default look speed. */
static float mouse_sens(void) {
    static float k = 0.0f;
    if (k == 0.0f) {
        const char *e = getenv("MOH_MOUSE_SENS");
        float s = e ? (float)atof(e) : 1.0f;
        if (!(s > 0.0f)) s = 1.0f;
        k = 0.0012f * s;
    }
    return k;
}

static float g_look_yaw = 0.0f, g_look_pitch = 0.0f; /* radians still to be turned */
static uint32_t g_look_player = 0;

static float guest_f32(EEContext *ctx, uint32_t addr) {
    float f = 0.0f;
    const uint8_t *p = ee_ptr(ctx, addr);
    if (p) memcpy(&f, p, 4);
    return f;
}

/* Entry hook of the player input update 0x001EE670 (tools/recomp.py ENTRY_HOOKS).
 * $a0 = controller object with its port at +4, $a1 = player. */
extern void moh_gameplay_frame(uint32_t player); /* hle/kernel.c */

void hle_player_input_tick(EEContext *ctx) {
    const uint8_t *port = ee_ptr(ctx, ctx->r[4].u32[0] + 4u);
    if (!port || *port != 0) return;
    g_last_player_tick = GetTickCount64();
    g_menu_polled = 0;
    g_look_player = ctx->r[5].u32[0];
    moh_gameplay_frame(g_look_player);
    float dx = g_moh_fps_input.mouse_dx, dy = g_moh_fps_input.mouse_dy;
    g_moh_fps_input.mouse_dx -= dx; /* the window thread may add between the read and here */
    g_moh_fps_input.mouse_dy -= dy;
    /* The game's own scaling of the stick: the look speed option (0x001EFA80, limited to 0.2..0.9 at
     * 0x001DC3E0, 0.3 by default) and, with the view zoomed, field of view / normal field of view. */
    const uint8_t *gp = ee_ptr(ctx, 0x005B4290u);
    uint32_t game = 0;
    if (gp) memcpy(&game, gp, 4);
    float speed = guest_f32(ctx, game + 0x28u);
    if (!(speed > 0.2f)) speed = 0.2f;
    if (speed > 0.9f) speed = 0.9f;
    speed *= mouse_sens() / 0.3f;
    float fov = guest_f32(ctx, g_look_player + 0x170u), normal = guest_f32(ctx, 0x005EF040u);
    if (fov > 0.0f && fov < normal) speed *= fov / normal;
    /* Motion that the game does not use this frame (view locked) is dropped, not saved up. */
    g_look_yaw = -dx * speed;
    g_look_pitch = -dy * speed;
}

/* Entry hooks of the yaw (0x001DBB58) and pitch (0x001DBEB0) integrators: angle += $f12 * frame
 * time, limits applied by the game. The mouse is added here because the stick path has a response
 * curve and smoothing. Only the regular look update (return address inside 0x001DC018, after its
 * "view locked" exit) takes it. */
static void add_look(EEContext *ctx, uint32_t ret, float *pending) {
    uint32_t player = ctx->r[4].u32[0];
    if (*pending == 0.0f || ctx->r[31].u32[0] != ret || player != g_look_player) return;
    float dt = guest_f32(ctx, player + 0x210u) / 60.0f;
    if (dt > 0.0f) ctx->f[12].f += *pending / dt;
    *pending = 0.0f;
}
void hle_look_yaw(EEContext *ctx) { add_look(ctx, 0x001DC494u, &g_look_yaw); }
void hle_look_pitch(EEContext *ctx) { add_look(ctx, 0x001DC4A0u, &g_look_pitch); }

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

/* which: 0 = first gamepad found, 1 = second one */
static void poll_gamepad(int which, MohPadState *p) {
    static int inited = 0, pads[2] = { -1, -1 };
    static XiGetStateFn get_state = NULL;
    if (!inited) { inited = 1; get_state = load_xinput(); }
    int pad = pads[which];
    memset(p, 0, sizeof(*p));
    if (!get_state) return;
    XiState st;
    memset(&st, 0, sizeof(st));
    if (pad >= 0 && get_state((DWORD)pad, &st) != ERROR_SUCCESS) {
        printf("[INPUT] gamepad %d disconnected\n", pad);
        pad = pads[which] = -1;
    }
    if (pad < 0) {
        /* Asking for an empty slot is slow (device enumeration): scan every 2 s only. */
        static ULONGLONG next[2];
        ULONGLONG now = GetTickCount64();
        if (now < next[which] || (which == 1 && pads[0] < 0)) return;
        next[which] = now + 2000u;
        for (int i = 0; i < 4 && pad < 0; i++)
            if (i != pads[1 - which] && get_state((DWORD)i, &st) == ERROR_SUCCESS) pad = i;
        if (pad < 0) return;
        pads[which] = pad;
        printf("[INPUT] gamepad %d connected: XInput slot %d\n", which + 1, pad);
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

static void input_log(int port, const MohPadState *s, int playing) {
    static int on = -1, last_port_playing[2] = { -1, -1 };
    static MohPadState last_port[2];
#define last (last_port[port])
#define last_playing (last_port_playing[port])
    if (on < 0) { const char *e = getenv("MOH_INPUT_LOG"); on = e && atoi(e) != 0; }
    if (!on) return;
    if (playing == last_playing && s->buttons == last.buttons && fabsf(s->lx - last.lx) < 0.05f && fabsf(s->ly - last.ly) < 0.05f &&
        fabsf(s->rx - last.rx) < 0.05f && fabsf(s->ry - last.ry) < 0.05f) return;
    last = *s;
    last_playing = playing;
#undef last
#undef last_playing
    printf("[INPUT] port=%d gameplay=%d buttons=0x%04X l=(%.2f,%.2f) r=(%.2f,%.2f)\n", port + 1, playing, s->buttons,
           (double)s->lx, (double)s->ly, (double)s->rx, (double)s->ry);
}

void moh_input_merge(MohPadState *out, MohPadState *out2) {
    const MohFpsInput *in = &g_moh_fps_input;
    int playing = moh_input_in_gameplay();
    /* MOH_PAD_PLAYER=2: the first gamepad is player 2, player 1 has keyboard and mouse. */
    static int first = -1;
    if (first < 0) { const char *e = getenv("MOH_PAD_PLAYER"); first = e && atoi(e) == 2; }
    MohPadState gp;
    memset(&gp, 0, sizeof(gp));
    if (first) {
        poll_gamepad(0, out2);
    } else {
        poll_gamepad(0, &gp);
        poll_gamepad(1, out2);
    }

    out->buttons = (uint16_t)(in->pad_buttons | gp.buttons);
    out->lx = clamp1(in->lx + gp.lx);
    out->ly = clamp1(in->ly + gp.ly);
    out->rx = clamp1(in->rx + gp.rx);
    out->ry = clamp1(in->ry + gp.ry);
    input_log(0, out, playing);
    input_log(1, out2, playing);
}
