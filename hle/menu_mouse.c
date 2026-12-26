/* Mouse and typed text in the menus.
 *
 * The front end and the options page of the pause menu are Flash movies of EA's APT player. This file asks
 * their scripts, by calling script functions by name, which entry is under the pointer, and then uses the
 * same functions and key events as the pad buttons. The first page of the pause menu is the game's own
 * code: see hle_pause_menu. The window (render/src/input.rs) reports the pointer and the characters, and
 * draws the arrow where moh_pointer says. */
#include <ctype.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include "ee_ctx.h"
#include "ee_mem.h"
#include "moh_config.h"

#define CALL_SCRIPT 0x00428640u /* (name, result, target clip, argument count, arguments...): all strings */
#define KEY_EVENT   0x004285E0u /* (code, 0 = down / 1 = up, controller) */
#define PATH        "_level0.mcFG."
#define KEYBOARD    PATH "vKeyBoardMenu"
#define NAME_LINE   PATH "vDisplay"
#define BUF 0x000F1000u         /* unused guest memory, see PROMPT_BUF in hle/input.c */
enum { KEY_LEFT = 1, KEY_RIGHT = 2, KEY_UP = 0x0E, KEY_DOWN = 0x0F, KEY_NONE = 0x136 /* no menu knows it */ };
/* Option pages, stage units: the bar of a slider, the arrows around a value. */
#define BAR_LEFT 474.0f
#define BAR_RIGHT 657.0f
#define ARROWS_LEFT 425.0f
#define ARROWS_MIDDLE 565.0f
/* Multiplayer player setup and lobby: four places; keyboard and mouse are the first, at the top left. */
#define SETUP       "ui_0."
#define PLACE_RIGHT 427.0f
#define PLACE_BOTTOM 261.0f
enum { B_RIGHT = 1 << 5, B_LEFT = 1 << 7, B_TRIANGLE = 1 << 12, B_CIRCLE = 1 << 13, B_CROSS = 1 << 14 };

extern void moh_dispatch(EEContext *ctx, uint32_t pc);
extern float moh_aspect(void);
extern void moh_menu_press(uint16_t buttons);          /* hle/input.c */
extern int moh_menu_press_busy(void);
extern void moh_menu_action(EEContext *ctx, int id);
extern int moh_menu_text_at(float x, float y, char *out, size_t n, float *middle); /* hle/menu_keys.c */
extern int moh_menu_text(int i, float *left, float *right, float *middle);
extern int moh_menu_text_centre(float y, char *out, size_t n, float *x);

/* ---- Events from the window ---- */

static SRWLOCK g_lock = SRWLOCK_INIT;
static float g_fx, g_fy;           /* pointer as a fraction of the picture */
static int g_ref, g_visible;       /* a first position is known; the player moved the mouse last */
static int g_moved, g_clicks, g_held;
static ULONGLONG g_click_at;       /* time of the last click */
static char g_chars[32];
static int g_nchars;
static volatile ULONGLONG g_tick;  /* last time a menu took input */
static volatile int g_typing;      /* the typewriter for the profile name is on the screen */
static int g_log = -1;

static int menu_live(void) { return g_tick && GetTickCount64() - g_tick < 300u; }

void moh_host_pointer(float fx, float fy) {
    fx = fminf(fmaxf(fx, 0.0f), 1.0f);
    fy = fminf(fmaxf(fy, 0.0f), 1.0f);
    AcquireSRWLockExclusive(&g_lock);
    int far_enough = fabsf(fx - g_fx) + fabsf(fy - g_fy) > 0.002f;
    if (!g_ref || (g_visible ? fx != g_fx || fy != g_fy : far_enough)) {
        if (g_ref) { g_visible = 1; g_moved = 1; } /* the first position is where the window put the pointer */
        g_fx = fx;
        g_fy = fy;
        g_ref = 1;
    }
    ReleaseSRWLockExclusive(&g_lock);
}

/* The window took or gave back the pointer: its next position is no movement by the player. */
void moh_host_pointer_reset(void) {
    AcquireSRWLockExclusive(&g_lock);
    g_ref = g_visible = g_moved = g_clicks = g_held = 0;
    ReleaseSRWLockExclusive(&g_lock);
}

/* Keyboard or gamepad in use. */
static volatile int g_row; /* row of the game settings that the pointer chose, see menu() */
void moh_pointer_hide(void) { g_visible = 0; g_row = 0; }

/* Where the window draws the arrow; 0 = nowhere. */
int moh_pointer(float *fx, float *fy) {
    AcquireSRWLockExclusive(&g_lock);
    int on = g_visible && menu_live();
    *fx = g_fx;
    *fy = g_fy;
    ReleaseSRWLockExclusive(&g_lock);
    return on;
}

/* A menu that has not run for longer than menu_live() allows may only be held up. A click then waits this long
 * for it: as the accept button it would press whatever has the focus, wherever the pointer is. */
enum { CLICK_WAIT = 2000 };

/* Left button. Returns 1 if a menu takes it; otherwise it is the accept button as on a pad (movies). */
int moh_menu_click(int down, int movie) {
    int take = 0;
    AcquireSRWLockExclusive(&g_lock);
    if (!down) g_held = 0;
    else if (menu_live() || (!movie && g_tick && GetTickCount64() - g_tick < CLICK_WAIT)) {
        g_held = take = 1;
        g_clicks++;
        g_click_at = GetTickCount64();
    }
    ReleaseSRWLockExclusive(&g_lock);
    return take;
}

int moh_menu_typing(void) { return g_typing && menu_live(); }

void moh_host_char(uint32_t c) {
    if (!moh_menu_typing()) return;
    if (c != 8 && !(c < 128 && (isalnum((int)c) || strchr(" _-.@", (int)c))) ) return;
    if (!c) return;
    AcquireSRWLockExclusive(&g_lock);
    if (g_nchars < (int)sizeof(g_chars)) g_chars[g_nchars++] = (char)c;
    ReleaseSRWLockExclusive(&g_lock);
}

/* ---- Calls into the scripts ---- */

static const char *callv(EEContext *ctx, const char *target, const char *fn, int argc, const char *const *argv) {
    static char out[4][128];
    static int next;
    char *o = out[next++ & 3];
    uint32_t p = BUF + 256u, a[2 + 4];
    const char *s[2 + 4] = { fn, target };
    for (int i = 0; i < argc; i++) s[2 + i] = argv[i];
    *(char *)ee_ptr(ctx, BUF) = 0;
    for (int i = 0; i < argc + 2; i++) {
        if (!s[i]) { a[i] = 0; continue; }
        size_t l = strlen(s[i]) + 1;
        memcpy(ee_ptr(ctx, p), s[i], l);
        a[i] = p;
        p += (uint32_t)((l + 15) & ~(size_t)15);
    }
    EECpuSave sv;
    EE_CPU_SAVE(ctx, sv);
    ctx->r[4].u64[0] = a[0];
    ctx->r[5].u64[0] = BUF;
    ctx->r[6].u64[0] = a[1];
    ctx->r[7].u64[0] = (uint64_t)argc;
    for (int i = 0; i < argc; i++) ctx->r[8 + i].u64[0] = a[2 + i];
    moh_dispatch(ctx, CALL_SCRIPT);
    EE_CPU_RESTORE(ctx, sv);
    snprintf(o, sizeof(out[0]), "%s", (const char *)ee_ptr(ctx, BUF));
    return o;
}
static const char *call(EEContext *ctx, const char *target, const char *fn) { return callv(ctx, target, fn, 0, NULL); }
static const char *call1(EEContext *ctx, const char *target, const char *fn, const char *arg) { return callv(ctx, target, fn, 1, &arg); }
static const char *calli(EEContext *ctx, const char *target, const char *fn, int arg) {
    char s[16];
    snprintf(s, sizeof(s), "%d", arg);
    return call1(ctx, target, fn, s);
}

static void key(EEContext *ctx, int code) {
    for (int up = 0; up < 2; up++) {
        EECpuSave sv;
        EE_CPU_SAVE(ctx, sv);
        ctx->r[4].u64[0] = (uint64_t)code;
        ctx->r[5].u64[0] = (uint64_t)up;
        ctx->r[6].u64[0] = 1; /* first controller */
        moh_dispatch(ctx, KEY_EVENT);
        EE_CPU_RESTORE(ctx, sv);
    }
}

/* Is the stage position inside the clip? -1 = there is no such clip. */
static int hit(EEContext *ctx, const char *clip, float x, float y) {
    char sx[16], sy[16];
    const char *a[3] = { sx, sy, "false" };
    snprintf(sx, sizeof(sx), "%.1f", (double)x);
    snprintf(sy, sizeof(sy), "%.1f", (double)y);
    const char *r = callv(ctx, clip, "hitTest", 3, a);
    return !*r ? -1 : r[0] == '1' || r[0] == 't';
}

/* ---- Help texts: "(Enter) Select", "(Esc) Back" ---- */

typedef struct { uint16_t button; float l, t, r, b; ULONGLONG seen; } Help;
enum { N_HELP = 24 }; /* up to five per place in the multiplayer screens */
static Help g_help[N_HELP];
static int fresh(const Help *h) { return h->button && GetTickCount64() - h->seen < 150u; }

/* hle/menu_keys.c draws the picture or name of a button and its text here (stage units of the texts). */
void moh_menu_help(uint16_t button, float l, float t, float r, float b) {
    Help *h = NULL;
    ULONGLONG now = GetTickCount64();
    for (int i = 0; i < N_HELP; i++) {
        if (g_help[i].button == button && fabsf(g_help[i].l - l) < 4.0f && fabsf(g_help[i].t - t) < 4.0f) { h = &g_help[i]; break; }
        if (!h || g_help[i].seen < h->seen) h = &g_help[i];
    }
    *h = (Help){ button, l, t, r, b, now };
}
static int helps(void) {
    int n = 0;
    for (int i = 0; i < N_HELP; i++) n += fresh(&g_help[i]);
    return n;
}
static uint16_t help_at(float x, float y) {
    for (int i = 0; i < N_HELP; i++) {
        const Help *h = &g_help[i];
        if (fresh(h) && x > h->l - 6.0f && x < h->r + 6.0f && y > h->t - 6.0f && y < h->b + 6.0f) return h->button;
    }
    return 0;
}

/* "Press (Enter) to join", "Ready": the words around the picture of the button belong to it. */
static int accept_near(float x, float y) {
    for (int i = 0; i < N_HELP; i++) {
        const Help *h = &g_help[i];
        if (fresh(h) && h->button == B_CROSS && fabsf(x - (h->l + h->r) * 0.5f) < 75.0f && y > h->t - 40.0f && y < h->b + 30.0f) return 1;
    }
    return 0;
}

/* ---- Typewriter ---- */

static const struct { const char *clip; char c; int8_t next[4]; } KEYS[] = {
#define K(a, c, u, d, l, r) { a, c, { u, d, l, r } }
    /* up, down, left, right: neighbors_param of scrns/vKeyBrd.swf */
    K("OK_key", 0, 11, 31, 30, 21),                                                          /* 0 */
    K("1_key", '1', 41, 11, 10, 2), K("2_key", '2', 41, 12, 1, 3), K("3_key", '3', 41, 13, 2, 4), /* 1.. */
    K("4_key", '4', 41, 14, 3, 5), K("5_key", '5', 42, 15, 4, 6), K("6_key", '6', 42, 16, 5, 7),
    K("7_key", '7', 42, 17, 6, 8), K("8_key", '8', 43, 18, 7, 9), K("9_key", '9', 43, 19, 8, 10),
    K("0_key", '0', 43, 20, 9, 1),
    K("A_key", 'a', 1, 0, 20, 12), K("B_key", 'b', 2, 21, 11, 13), K("C_key", 'c', 3, 22, 12, 14), /* 11.. */
    K("D_key", 'd', 4, 23, 13, 15), K("E_key", 'e', 5, 24, 14, 16), K("F_key", 'f', 6, 25, 15, 17),
    K("G_key", 'g', 7, 26, 16, 18), K("H_key", 'h', 8, 27, 17, 19), K("I_key", 'i', 9, 28, 18, 20),
    K("J_key", 'j', 10, 29, 19, 11),
    K("K_key", 'k', 12, 32, 0, 22), K("L_key", 'l', 13, 33, 21, 23), K("M_key", 'm', 14, 34, 22, 24), /* 21.. */
    K("N_key", 'n', 15, 35, 23, 25), K("O_key", 'o', 16, 36, 24, 26), K("P_key", 'p', 17, 37, 25, 27),
    K("Q_key", 'q', 18, 38, 26, 28), K("R_key", 'r', 19, 39, 27, 29), K("S_key", 's', 20, 40, 28, 30),
    K("T_key", 't', 20, 44, 29, 0),
    K("U_key", 'u', 0, 41, 44, 32), K("V_key", 'v', 21, 41, 31, 33), K("W_key", 'w', 22, 41, 32, 34), /* 31.. */
    K("X_key", 'x', 23, 41, 33, 35), K("Y_key", 'y', 24, 42, 34, 36), K("Z_key", 'z', 25, 42, 35, 37),
    K("US_key", '_', 26, 42, 36, 38), K("HYP_key", '-', 27, 42, 37, 39), K("Period_key", '.', 28, 43, 38, 40),
    K("AT_key", '@', 29, 43, 39, 44),
    K("spaceBar", ' ', 34, 3, 43, 42), K("BSBar", 8, 38, 7, 41, 43), K("ACC_Bar", 0, 44, 10, 42, 41), /* 41.. */
    K("Shift_key", 0, 30, 43, 40, 31),
#undef K
};
enum { N_KEYS = sizeof(KEYS) / sizeof(KEYS[0]), KEY_OK = 0 };
static int g_key;      /* highlighted key */
static ULONGLONG g_lit[64]; /* typed keys to be let go at that time */
static int g_edited;   /* the player changed the name the game proposes */

/* Move the highlight the way the arrow keys do: the class has no function to put it on a key. */
static void go_to_key(EEContext *ctx, int to) {
    int8_t from[N_KEYS], step[N_KEYS], q[N_KEYS], path[N_KEYS];
    int head = 0, tail = 0, n = 0;
    if (to == g_key) return;
    memset(from, -1, sizeof(from));
    q[tail++] = (int8_t)g_key;
    from[g_key] = (int8_t)g_key;
    while (head < tail && from[to] < 0) {
        int k = q[head++];
        for (int d = 0; d < 4; d++) {
            int t = KEYS[k].next[d];
            if (from[t] >= 0) continue;
            from[t] = (int8_t)k;
            step[t] = (int8_t)d;
            q[tail++] = (int8_t)t;
        }
    }
    for (int k = to; k != g_key; k = from[k]) path[n++] = step[k];
    while (n--) calli(ctx, KEYBOARD, "nextButton", path[n]);
    g_key = to;
}

static void type_char(EEContext *ctx, char c) {
    char s[2] = { c, 0 };
    if (c == 8) call(ctx, NAME_LINE, "backSpace");
    else {
        if (!g_edited) call(ctx, NAME_LINE, "clear"); /* typing replaces the proposed name */
        call1(ctx, NAME_LINE, "newChar", s);
    }
    g_edited = 1;
    for (int i = 0; i < N_KEYS; i++) {
        if (!KEYS[i].c || KEYS[i].c != tolower((unsigned char)c)) continue;
        char clip[64];
        snprintf(clip, sizeof(clip), PATH "%s", KEYS[i].clip);
        call(ctx, clip, "highlight");
        call(ctx, clip, "press");
        call(ctx, clip, "sfx");
        g_lit[i] = GetTickCount64() + 150u;
    }
    go_to_key(ctx, KEY_OK); /* so that Enter confirms the name */
}

/* Arrow keys and accept on the typewriter come here, so that the highlighted key is always known. */
static volatile LONG g_nav;
void moh_menu_nav(int dir) { InterlockedExchange(&g_nav, dir + 1); }

static void typewriter(EEContext *ctx, float x, float y, int moved, int clicks, const char *chars, int nchars) {
    int nav = (int)InterlockedExchange(&g_nav, 0);
    if (nav >= 1 && nav <= 4) {
        calli(ctx, KEYBOARD, "nextButton", nav - 1);
        g_key = KEYS[g_key].next[nav - 1];
    }
    for (int i = 0; i < nchars; i++) type_char(ctx, chars[i]);
    for (int i = 0; i < N_KEYS; i++) {
        if (!g_lit[i] || GetTickCount64() < g_lit[i]) continue;
        char clip[64];
        snprintf(clip, sizeof(clip), PATH "%s", KEYS[i].clip);
        if (i != g_key) call(ctx, clip, "normal");
        g_lit[i] = 0;
    }
    if (!moved && !clicks) return;
    uint16_t help = help_at(x, y);
    if (clicks && help && help != B_CROSS) { moh_menu_press(help); return; }
    /* The areas of neighbouring keys overlap: take the key that reaches furthest to both sides. */
    int best = -1, most = -1;
    for (int i = 0; i < N_KEYS; i++) {
        char clip[64];
        int n = 0;
        snprintf(clip, sizeof(clip), PATH "%s", KEYS[i].clip);
        if (hit(ctx, clip, x, y) != 1) continue;
        for (int d = 4; d <= 16; d += 4)
            n += (hit(ctx, clip, x - (float)d, y) == 1) + (hit(ctx, clip, x + (float)d, y) == 1)
               + (hit(ctx, clip, x, y - (float)d) == 1) + (hit(ctx, clip, x, y + (float)d) == 1);
        if (n > most) { most = n; best = i; }
    }
    if (best < 0) return;
    go_to_key(ctx, best);
    if (!clicks) return;
    if (best != KEY_OK) g_edited = 1;
    call(ctx, KEYBOARD, "executeCommand");
}

/* ---- Menus ---- */

static const char *const MENUS[] = { "profileMenu", "mainmenu", "campMenu", "extrasMenu", "sp_diff_menu", "MissSelect_Husky",
    "ms_neptune_menu", "ms_mg_menu", "ms_varsity_menu", "medalMenu", "optionsMenu", "avOptionMenu", "gameSetOptionsMenu",
    "cntrConfigMenu", "aMenu", "aMenu1", "aMenu3", "levelListMenu", "menuInput0",
    SETUP "mcMenuProfiles", SETUP "mcMenuPlayerName", SETUP "mcMenuCtrlConfig", SETUP "mcMenuCtrlOptions" };
enum { N_MENUS = sizeof(MENUS) / sizeof(MENUS[0]) };

/* What a click or a movement started and later frames finish. */
static struct {
    enum { J_NONE, J_LINE, J_SLIDER, J_CAROUSEL } what;
    char clip[96], text[32], now[32];
    int line, accept, last, same, pad;
    float want, y, left, right; /* left, right: the bar of the slider */
    ULONGLONG end, since;
} g_job;

static const char *find_menu(EEContext *ctx) {
    static int last;
    char clip[64];
    for (int i = 0; i < N_MENUS; i++) {
        int m = (last + i) % N_MENUS;
        snprintf(clip, sizeof(clip), PATH "%s", MENUS[m]);
        if (*call(ctx, clip, "get_focusIndex")) { last = m; return MENUS[m]; }
    }
    return NULL;
}

/* One step to the previous or next value. The multiplayer screens with four places do not take the key
 * events, so press the button of the first pad. (Their function nextButton compares its argument with
 * numbers, and arguments from here are strings.) */
static void step(EEContext *ctx, int pad, int right) {
    if (pad) moh_menu_press(right ? B_RIGHT : B_LEFT);
    else key(ctx, right ? KEY_RIGHT : KEY_LEFT);
}

static void job(EEContext *ctx) {
    if (g_job.what == J_NONE) return;
    if (GetTickCount64() > g_job.end) { g_job.what = J_NONE; return; }
    if (moh_menu_press_busy()) return;
    if (g_job.what == J_LINE) {
        int now = atoi(call(ctx, g_job.clip, "getFocusedLineNumber"));
        if (now == g_job.line) {
            if (g_job.accept) moh_menu_press(B_CROSS);
            g_job.what = J_NONE;
        } else if (now != g_job.last || ++g_job.same > 6) { /* key events are handled a frame later */
            g_job.last = now;
            g_job.same = 0;
            key(ctx, now < g_job.line ? KEY_DOWN : KEY_UP);
        }
    } else if (g_job.what == J_SLIDER) {
        /* 0..100 in steps of 5 */
        int now = atoi(call(ctx, g_job.clip, "get_selection"));
        int want = 5 * (int)lrintf(20.0f * fminf(fmaxf((g_job.want - g_job.left) / (g_job.right - g_job.left), 0.0f), 1.0f));
        if (now == want) { if (!g_held) g_job.what = J_NONE; }
        else if (now != g_job.last || ++g_job.same > 6) {
            g_job.last = now;
            g_job.same = 0;
            step(ctx, g_job.pad, now < want);
        }
    } else { /* J_CAROUSEL: turn until the text that was clicked is in the middle */
        char now[32];
        float x;
        if (!moh_menu_text_centre(g_job.y, now, sizeof(now), &x)) return;
        ULONGLONG t = GetTickCount64();
        if (fabsf(x - 427.0f) > 4.0f || strcmp(now, g_job.now) != 0) { /* still turning */
            snprintf(g_job.now, sizeof(g_job.now), "%s", now);
            g_job.since = t;
        } else if ((LONGLONG)(t - g_job.since) < (g_job.same ? 350 : 60)) {
        } else if (strcmp(now, g_job.text) == 0) {
            moh_menu_press(B_CROSS);
            g_job.what = J_NONE;
        } else {
            if (g_log) printf("[MOUSE] turn from \"%s\" to \"%s\"\n", now, g_job.text);
            key(ctx, g_job.want > 427.0f ? KEY_RIGHT : KEY_LEFT);
            g_job.same = 1;
            g_job.since = t + 300u; /* the text changes some frames later */
        }
    }
}

static void start_job(int what, const char *clip, float y, DWORD ms) {
    memset(&g_job, 0, sizeof(g_job));
    g_job.what = what;
    g_job.y = y;
    g_job.last = -1;
    g_job.end = GetTickCount64() + ms;
    snprintf(g_job.clip, sizeof(g_job.clip), "%s", clip);
}

/* Which visible row of a list is at height y; -1 = none. The scripts cannot tell, but the texts drawn can. */
static int list_row(EEContext *ctx, const char *clip, float y) {
    float rows[24], l, r, mid;
    int n = 0, best = -1, k = 0;
    for (int i = 0; n < 24 && moh_menu_text(i, &l, &r, &mid); i++) {
        int seen = 0;
        for (int j = 0; j < n; j++) seen |= fabsf(rows[j] - mid) < 6.0f; /* shadow and text */
        if (!seen && hit(ctx, clip, (l + r) * 0.5f, mid) == 1) rows[n++] = mid;
    }
    for (int j = 0; j < n; j++) if (fabsf(rows[j] - y) < 14.0f && (best < 0 || fabsf(rows[j] - y) < fabsf(rows[best] - y))) best = j;
    if (best < 0) return -1;
    for (int j = 0; j < n; j++) k += rows[j] < rows[best];
    return k;
}

/* Service Record. The controls of the menu have no area, the medals beside them do; those areas overlap, so
 * take the one that reaches furthest to both sides. */
static void medals(EEContext *ctx, const char *m, float x, float y) {
    static const char *const CLIPS[] = { "mcCampaignMedal", "mcBronzeStars", "mcSilverStar", "mcWings", "mcWwIiVictory",
        "mcOakLeaf", "mcWeaponExperts", "mcMarksmans" }; /* in the order of the controls */
    int best = -1, most = -1;
    for (int i = 0; i < 8; i++) {
        char c[64];
        int n = 0;
        snprintf(c, sizeof(c), PATH "%s", CLIPS[i]);
        if (hit(ctx, c, x, y) != 1) continue;
        if (i == 3 && strcmp(call(ctx, PATH "wingsBtn", "getlock"), "true") == 0) continue; /* not in every campaign */
        for (int d = 12; d <= 144; d += 12) n += (hit(ctx, c, x - (float)d, y) == 1) + (hit(ctx, c, x + (float)d, y) == 1);
        if (n > most) { most = n; best = i; }
    }
    if (best < 0 || best == atoi(call(ctx, m, "get_focusIndex"))) return;
    if (g_log) printf("[MOUSE] medal %s\n", CLIPS[best]);
    calli(ctx, m, "setFocus", best);
    call1(ctx, "_global", "playMenuSound", "Navigate");
}

/* Multiplayer game settings: two rows below the third are missing from the menu's list of controls. The
 * arrow keys reach them from the third row. Returns 1 if the pointer is on one of them. */
static int extra_row(EEContext *ctx, const char *m, float x, float y, int clicks) {
    static const char *const ROWS[] = { PATH "spnMaxTime", PATH "spnFriendlyFire" };
    for (int i = 0; i < 2; i++) {
        if (hit(ctx, ROWS[i], x, y) != 1) continue;
        if (strcmp(call(ctx, ROWS[i], "getlock"), "true") == 0) return 1;
        if (g_row != i + 1 || atoi(call(ctx, m, "get_focusIndex")) != -1) {
            calli(ctx, m, "setFocus", 2);
            for (int k = 0; k <= i; k++) calli(ctx, m, "nextButton", 1);
            g_row = i + 1;
        }
        if (clicks) key(ctx, x > ARROWS_LEFT && x < ARROWS_MIDDLE ? KEY_LEFT : KEY_RIGHT);
        return 1;
    }
    g_row = 0;
    return 0;
}

/* hitTest finds nothing in the player setup: the places of its controls, for the first player. */
static int setup_hit(const char *control, float x, float y) {
    static const struct { const char *name; float t, b; } ROWS[] = {
        { "spnInvertY", 119.0f, 153.0f }, { "spnVibration", 153.0f, 191.0f }, { "sliderXYSensitivity", 191.0f, 224.0f } };
    static const char PROFILE[] = "mcMiniProfile"; /* 0..7: two columns of four */
    if (strncmp(control, PROFILE, sizeof(PROFILE) - 1) == 0) {
        int k = atoi(control + sizeof(PROFILE) - 1);
        float left = k < 4 ? 156.0f : 292.0f, top = 119.0f + 26.2f * (float)(k & 3);
        return x >= left && x < left + 135.0f && y >= top && y < top + 26.2f;
    }
    for (int i = 0; i < 3; i++) if (strcmp(control, ROWS[i].name) == 0) return x > 156.0f && y >= ROWS[i].t && y < ROWS[i].b;
    return 0;
}

/* Does a click at x choose the previous value? */
static int previous(const char *name, const char *control, float x) {
    if (strcmp(name, "menuInput0") == 0) return x > 392.0f && x < 409.0f; /* both arrows at the right edge */
    if (strncmp(name, SETUP, sizeof(SETUP) - 1) == 0) return x < 250.0f;
    if (strcmp(control, "spnMap") == 0) return x < 250.0f;
    return x > ARROWS_LEFT && x < ARROWS_MIDDLE;
}

static void menu(EEContext *ctx, const char *name, float x, float y, int clicks) {
    char m[64], c[96], id[32];
    int setup = strncmp(name, SETUP, sizeof(SETUP) - 1) == 0;
    int places = setup || strcmp(name, "menuInput0") == 0;
    if (places && (x >= PLACE_RIGHT || y >= PLACE_BOTTOM)) return;
    snprintf(m, sizeof(m), PATH "%s", name);
    uint16_t help = clicks ? help_at(x, y) : 0;
    if (help) { moh_menu_press(help); return; }
    if (strcmp(name, "medalMenu") == 0) { medals(ctx, m, x, y); return; }
    if (strcmp(name, "avOptionMenu") == 0 && extra_row(ctx, m, x, y, clicks)) return;
    int focus = atoi(call(ctx, m, "get_focusIndex"));
    for (int i = 0; i < 16; i++) {
        const char *control = calli(ctx, m, "getControl", i);
        if (!*control || strcmp(control, "undefined") == 0) break;
        snprintf(c, sizeof(c), "%s%s", strncmp(control, "_level0", 7) == 0 ? "" : setup ? PATH SETUP : PATH, control);
        if (setup ? !setup_hit(control, x, y) : hit(ctx, c, x, y) != 1) continue;
        snprintf(id, sizeof(id), "%s", call(ctx, c, "getID"));
        if (g_log && clicks) printf("[MOUSE] click %s %d %s (%s) at %.0f,%.0f\n", name, i, c, id, (double)x, (double)y);
        if (strcmp(call(ctx, c, "getlock"), "true") == 0) return;
        if (i != focus) {
            if (g_log) printf("[MOUSE] focus %s %d %s (%s) from %d\n", name, i, c, id, focus);
            calli(ctx, m, "setFocus", i);
            call1(ctx, "_global", "playMenuSound", "Navigate");
            if (!places) key(ctx, KEY_NONE); /* some menus look at the focus after a key only */
        }
        if (strcmp(id, "ScrollingList") == 0) {
            int k = list_row(ctx, c, y);
            if (k >= 0) {
                int first = atoi(call(ctx, c, "getFocusedLineNumber")) - atoi(call(ctx, c, "getFocusedLineIndex"));
                start_job(J_LINE, c, y, 1500);
                g_job.line = first + k;
                g_job.accept = clicks > 0;
            }
        } else if (!clicks) {
        } else if (strcmp(id, "std_slider") == 0) {
            float left = setup ? 201.0f : BAR_LEFT, right = setup ? 382.0f : BAR_RIGHT;
            if (x >= left - 8.0f && x <= right + 8.0f) {
                start_job(J_SLIDER, c, y, 60000);
                g_job.left = left;
                g_job.right = right;
                g_job.pad = places;
                g_job.want = x;
            }
        } else if (strcmp(control, "mainMenuSpinner") == 0) {
            char text[32];
            float at;
            if (moh_menu_text_at(x, y, text, sizeof(text), &at)) {
                start_job(J_CAROUSEL, c, y, 8000);
                snprintf(g_job.text, sizeof(g_job.text), "%s", text);
                g_job.want = at;
            }
        } else if (id[0]) moh_menu_press(B_CROSS);
        else { /* a value between two arrows */
            step(ctx, places, !previous(name, strrchr(c, '.') + 1, x));
        }
        return;
    }
}

static char g_line[256];
static volatile LONG g_have;
/* Test: "apt <function> <clip> <arguments>" calls a script function and prints its answer. */
void moh_menu_apt_script(const char *line) {
    snprintf(g_line, sizeof(g_line), "%s", line);
    g_line[strcspn(g_line, "\r\n")] = 0;
    InterlockedExchange(&g_have, 1);
    for (int i = 0; i < 200 && g_have; i++) Sleep(5);
}
static void script(EEContext *ctx) {
    char copy[256], *av[8], *sv = NULL;
    int n = 0;
    snprintf(copy, sizeof(copy), "%s", g_line);
    for (char *t = strtok_s(copy, " ", &sv); t && n < 6; t = strtok_s(NULL, " ", &sv)) av[n++] = t;
    if (n >= 2) printf("[APT] %s = \"%s\"\n", g_line, callv(ctx, strcmp(av[1], "-") ? av[1] : NULL, av[0], n - 2, (const char *const *)av + 2));
    InterlockedExchange(&g_have, 0);
}

static int take_events(float *fx, float *fy, int *moved, int *clicks, char *chars) {
    AcquireSRWLockExclusive(&g_lock);
    int n = g_nchars;
    *fx = g_fx; *fy = g_fy;
    *moved = g_moved && g_visible;
    *clicks = GetTickCount64() - g_click_at < CLICK_WAIT ? g_clicks : 0; /* not one meant for an earlier screen */
    memcpy(chars, g_chars, sizeof(g_chars));
    g_moved = g_clicks = g_nchars = 0;
    ReleaseSRWLockExclusive(&g_lock);
    return n;
}

/* Entry hook of 0x002ACCD8, which passes the pad buttons to the Flash menus once per frame. */
void hle_menu_mouse_tick(EEContext *ctx) {
    static int wait;
    float fx, fy;
    int moved, clicks;
    char chars[sizeof(g_chars)];
    if (g_log < 0) g_log = moh_cfg_int("input_log", 0);
    ULONGLONG gap = GetTickCount64() - g_tick;
    g_tick += gap;
    if (g_have) script(ctx);
    /* After a hang the places of the texts are out of date: leave the events until they are drawn again. */
    static int settle;
    if (settle ? --settle > 0 : gap > 120u) {
        if (!settle) settle = 4;
        return;
    }
    int n = take_events(&fx, &fy, &moved, &clicks, chars);
    float x = 427.0f + (fx - 0.5f) * 640.0f * moh_aspect() / (4.0f / 3.0f), y = 16.0f + fy * 448.0f;
    if (!moved && !clicks && !n && !g_nav && g_job.what == J_NONE && ++wait < 6) return;
    wait = 0;
    int alert = strcmp(call(ctx, "_global.gStateHandler", "getAlertStatus"), "true") == 0;
    int typing = !alert && hit(ctx, KEYBOARD, 0.0f, 0.0f) >= 0;
    if (typing && !g_typing) { g_key = KEY_OK; g_edited = 0; g_nav = 0; }
    g_typing = typing;
    if (typing) { g_job.what = J_NONE; typewriter(ctx, x, y, moved, clicks, chars, n); return; }
    if (g_job.what == J_SLIDER && moved && g_held) g_job.want = x;
    else if (moved || clicks) {
        const char *name = alert ? NULL : find_menu(ctx);
        if (g_job.what == J_LINE || clicks) g_job.what = J_NONE;
        if (name && g_job.what == J_NONE) menu(ctx, name, x, y, clicks);
        else if (clicks) { /* a question, or "Press any button" */
            uint16_t b = help_at(x, y);
            if (g_log) printf("[MOUSE] click without a menu: alert %d, %d help texts, button %04X\n", alert, helps(), b);
            if (!alert && hit(ctx, PATH "ui_0", 0.0f, 0.0f) >= 0) { /* player setup without a menu: join, ready, waiting */
                if (x >= PLACE_RIGHT || y >= PLACE_BOTTOM) return;
                char text[32];
                float at; /* the triangle of the first page is a picture of its own, not recognised as a button */
                if (!b && (moh_menu_text_at(x, y, text, sizeof(text), &at) || moh_menu_text_at(x + 24.0f, y, text, sizeof(text), &at))
                    && strcmp(text, "Back") == 0) b = B_TRIANGLE;
                if (!b && accept_near(x, y)) b = B_CROSS;
                if (b) moh_menu_press(b);
            } else if (b) moh_menu_press(b);
            else if (helps() < 2) moh_menu_press(B_CROSS);
        }
    }
    job(ctx);
}

/* ---- First page of the pause menu ---- */

/* Entry hook of its update 0x002A83B0($a0 = menu): +0xC0 the texts Resume, Options, Restart, Quit; +0xD4
 * text of the question; +0xD8 chosen entry; +0xE0 0 = page, 1 = question, 2 = options (Flash). */
void hle_pause_menu(EEContext *ctx) {
    enum { G_LEFT = 0x37, G_RIGHT = 0x38, G_BACK = 0x39, G_ACCEPT = 0x3A };
    static int target = -1, accept;
    uint32_t m = ctx->r[4].u32[0], state = ee_rd32(ctx, m + 0xE0u);
    float fx, fy, narrow = (4.0f / 3.0f) / moh_aspect();
    int moved, clicks;
    char chars[sizeof(g_chars)];
    if (g_log < 0) g_log = moh_cfg_int("input_log", 0);
    if (!ee_rd32(ctx, 0x004F058Cu) || state == 2u) { target = -1; return; } /* not shown, or the options page */
    g_tick = GetTickCount64();
    g_typing = 0;
    take_events(&fx, &fy, &moved, &clicks, chars);
    float x = fx * 640.0f, y = fy * 448.0f;
    if (state == 1u) { /* one text of several lines; the last says "(Enter) Yes   (Esc) No" around the middle */
        target = -1;
        if (!clicks || y < 232.0f || y > 268.0f || fabsf(x - 320.0f) > 72.0f) return;
        if (g_log) printf("[MOUSE] pause question: %s\n", x < 320.0f ? "yes" : "no");
        moh_menu_action(ctx, x < 320.0f ? G_ACCEPT : G_BACK);
        return;
    }
    int entry = (int)ee_rd32(ctx, m + 0xD8u);
    if (moved || clicks) {
        target = -1;
        for (int i = 0; i < 4; i++) { /* text: +0x20/+0x24 left/top, +0x3C/+0x40 size */
            uint32_t t = ee_rd32(ctx, m + 0xC0u + 4u * (uint32_t)i), u[4];
            float f[4];
            for (uint32_t k = 0; k < 4u; k++) u[k] = ee_rd32(ctx, t + (k < 2u ? 0x20u + 4u * k : 0x34u + 4u * k));
            memcpy(f, u, sizeof(f));
            if (x < f[0] - 14.0f || x > f[0] + f[2] * narrow + 14.0f || y < f[1] - 8.0f || y > f[1] + f[3] + 8.0f) continue;
            target = i;
            accept = clicks > 0;
            if (g_log) printf("[MOUSE] pause entry %d from %d, click %d\n", i, entry, clicks);
        }
    }
    if (target < 0) return;
    if (entry != target) moh_menu_action(ctx, target > entry ? G_RIGHT : G_LEFT);
    else {
        if (accept) moh_menu_action(ctx, G_ACCEPT);
        target = -1;
    }
}
