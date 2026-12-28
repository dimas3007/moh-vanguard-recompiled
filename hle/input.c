/* Host input.
 *
 * Keyboard and mouse: the window (render/src/input.rs) reports key and motion events, each key belongs
 * to actions (bind_<action> in moh.ini), and the actions are written into the game's own action table
 * after its per-frame input update. So one PS2 button that does several things (X: reload, use, leave a
 * vehicle) is several keys here, and a click shorter than a game frame is not lost. Mouse motion turns
 * the view directly.
 * Menus, dialogues, the XInput gamepad and scripts drive the emulated DualShock 2 (moh_input_merge). */
#include <ctype.h>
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
#include "moh_config.h"

enum { B_SELECT = 1 << 0, B_L3 = 1 << 1, B_R3 = 1 << 2, B_START = 1 << 3, B_UP = 1 << 4, B_RIGHT = 1 << 5,
       B_DOWN = 1 << 6, B_LEFT = 1 << 7, B_L2 = 1 << 8, B_R2 = 1 << 9, B_L1 = 1 << 10, B_R1 = 1 << 11,
       B_TRIANGLE = 1 << 12, B_CIRCLE = 1 << 13, B_CROSS = 1 << 14, B_SQUARE = 1 << 15 };

/* ---- Keys ---- */

/* Windows virtual key codes, plus the wheel. */
enum { K_WHEELUP = 0x100, K_WHEELDOWN = 0x101, K_COUNT = 0x102 };

static const struct { const char *name, *label; uint16_t code; } KEY_NAMES[] = {
    { "mouse1", "LMB", VK_LBUTTON }, { "mouse2", "RMB", VK_RBUTTON }, { "mouse3", "Middle Mouse", VK_MBUTTON },
    { "mouse4", "Mouse 4", VK_XBUTTON1 }, { "mouse5", "Mouse 5", VK_XBUTTON2 },
    { "wheelup", "Wheel Up", K_WHEELUP }, { "wheeldown", "Wheel Down", K_WHEELDOWN },
    { "space", "Space", VK_SPACE }, { "enter", "Enter", VK_RETURN }, { "escape", "Esc", VK_ESCAPE },
    { "tab", "Tab", VK_TAB }, { "backspace", "Backspace", VK_BACK }, { "capslock", "Caps Lock", VK_CAPITAL },
    { "shift", "Shift", VK_LSHIFT }, { "rshift", "Right Shift", VK_RSHIFT },
    { "ctrl", "Ctrl", VK_LCONTROL }, { "rctrl", "Right Ctrl", VK_RCONTROL },
    { "alt", "Alt", VK_LMENU }, { "ralt", "Right Alt", VK_RMENU },
    { "up", "Up", VK_UP }, { "down", "Down", VK_DOWN }, { "left", "Left", VK_LEFT }, { "right", "Right", VK_RIGHT },
    { "insert", "Insert", VK_INSERT }, { "delete", "Delete", VK_DELETE }, { "home", "Home", VK_HOME },
    { "end", "End", VK_END }, { "pageup", "Page Up", VK_PRIOR }, { "pagedown", "Page Down", VK_NEXT },
    { "minus", "-", VK_OEM_MINUS }, { "equals", "=", VK_OEM_PLUS }, { "comma", ",", VK_OEM_COMMA },
    { "period", ".", VK_OEM_PERIOD }, { "slash", "/", VK_OEM_2 }, { "semicolon", ";", VK_OEM_1 },
    { "quote", "'", VK_OEM_7 }, { "backquote", "`", VK_OEM_3 }, { "backslash", "\\", VK_OEM_5 },
    { "lbracket", "[", VK_OEM_4 }, { "rbracket", "]", VK_OEM_6 },
    { "kp0", "Num 0", VK_NUMPAD0 }, { "kp1", "Num 1", VK_NUMPAD1 }, { "kp2", "Num 2", VK_NUMPAD2 },
    { "kp3", "Num 3", VK_NUMPAD3 }, { "kp4", "Num 4", VK_NUMPAD4 }, { "kp5", "Num 5", VK_NUMPAD5 },
    { "kp6", "Num 6", VK_NUMPAD6 }, { "kp7", "Num 7", VK_NUMPAD7 }, { "kp8", "Num 8", VK_NUMPAD8 },
    { "kp9", "Num 9", VK_NUMPAD9 }, { "kpplus", "Num +", VK_ADD }, { "kpminus", "Num -", VK_SUBTRACT },
    { "kpmultiply", "Num *", VK_MULTIPLY }, { "kpdivide", "Num /", VK_DIVIDE }, { "kpperiod", "Num .", VK_DECIMAL },
};
#define N_KEY_NAMES (sizeof(KEY_NAMES) / sizeof(KEY_NAMES[0]))

static int key_code(const char *s) {
    if (s[0] && !s[1] && isalnum((unsigned char)s[0])) return toupper((unsigned char)s[0]);
    if (tolower((unsigned char)s[0]) == 'f' && isdigit((unsigned char)s[1])) {
        int n = atoi(s + 1);
        if (n >= 1 && n <= 24) return VK_F1 + n - 1;
    }
    for (size_t i = 0; i < N_KEY_NAMES; i++) if (_stricmp(s, KEY_NAMES[i].name) == 0) return KEY_NAMES[i].code;
    return 0;
}

static const char *key_label(int code) {
    static char buf[4][8];
    static int next;
    for (size_t i = 0; i < N_KEY_NAMES; i++) if (KEY_NAMES[i].code == code) return KEY_NAMES[i].label;
    char *b = buf[next++ & 3];
    if (code >= VK_F1 && code <= VK_F24) snprintf(b, 8, "F%d", code - VK_F1 + 1);
    else snprintf(b, 8, "%c", code);
    return b;
}

/* ---- Actions ---- */

enum { A_FORWARD, A_BACK, A_LEFT, A_RIGHT, A_FIRE, A_AIM, A_SPRINT, A_JUMP, A_CROUCH, A_PRONE, A_LEAN, A_RELOAD, A_USE,
       A_MELEE, A_GRENADE, A_WEAPON_NEXT, A_WEAPON_1, A_WEAPON_2, A_ZOOM_IN, A_ZOOM_OUT, A_OBJECTIVES, A_PAUSE,
       A_LOOK_UP, A_LOOK_DOWN, A_LOOK_LEFT, A_LOOK_RIGHT,
       A_MENU_UP, A_MENU_DOWN, A_MENU_LEFT, A_MENU_RIGHT, A_MENU_ACCEPT, A_MENU_BACK, A_MENU_SQUARE, A_MENU_CIRCLE,
       A_MENU_START, A_MENU_SELECT, A_MENU_L1, A_MENU_R1,
       A_FULLSCREEN, A_FREE_MOUSE, A_COUNT };
#define A_MENU_FIRST A_MENU_UP
#define A_MENU_LAST A_MENU_R1

typedef struct {
    const char *name, *def;
    uint16_t menu_bit;   /* menu actions: the pad button they stand for */
    uint16_t key[6];
    uint32_t seen[6];    /* presses already taken, per key */
    int pending, out;    /* gameplay: presses not delivered yet, last value delivered */
    uint32_t hold_upd;   /* menu: keep the button down until this input update ... */
    ULONGLONG hold_end;  /* ... or this time */
} Action;

static Action g_act[A_COUNT] = {
    [A_FORWARD] = { "forward", "w" }, [A_BACK] = { "back", "s" }, [A_LEFT] = { "left", "a" }, [A_RIGHT] = { "right", "d" },
    [A_FIRE] = { "fire", "mouse1" }, [A_AIM] = { "aim", "mouse2" }, [A_SPRINT] = { "sprint", "shift" },
    [A_JUMP] = { "jump", "space" }, [A_CROUCH] = { "crouch", "c, ctrl" }, [A_PRONE] = { "prone", "z" },
    [A_LEAN] = { "lean", "x" }, [A_RELOAD] = { "reload", "r" }, [A_USE] = { "use", "e" },
    [A_MELEE] = { "melee", "f, v, mouse4" }, [A_GRENADE] = { "grenade", "g, mouse5" },
    [A_WEAPON_NEXT] = { "weapon_next", "q, wheelup, wheeldown" }, [A_WEAPON_1] = { "weapon_1", "1" }, [A_WEAPON_2] = { "weapon_2", "2" },
    [A_ZOOM_IN] = { "zoom_in", "wheelup" }, [A_ZOOM_OUT] = { "zoom_out", "wheeldown" },
    [A_OBJECTIVES] = { "objectives", "tab" }, [A_PAUSE] = { "pause", "escape, p" },
    [A_LOOK_UP] = { "look_up", "up" }, [A_LOOK_DOWN] = { "look_down", "down" },
    [A_LOOK_LEFT] = { "look_left", "left" }, [A_LOOK_RIGHT] = { "look_right", "right" },
    [A_MENU_UP] = { "menu_up", "up, w, wheelup", B_UP }, [A_MENU_DOWN] = { "menu_down", "down, s, wheeldown", B_DOWN },
    [A_MENU_LEFT] = { "menu_left", "left, a", B_LEFT }, [A_MENU_RIGHT] = { "menu_right", "right, d", B_RIGHT },
    [A_MENU_ACCEPT] = { "menu_accept", "enter, space, mouse1", B_CROSS }, [A_MENU_BACK] = { "menu_back", "escape, backspace, mouse2", B_TRIANGLE },
    [A_MENU_SQUARE] = { "menu_square", "r", B_SQUARE }, [A_MENU_CIRCLE] = { "menu_circle", "c", B_CIRCLE },
    [A_MENU_START] = { "menu_start", "p", B_START }, [A_MENU_SELECT] = { "menu_select", "tab", B_SELECT },
    [A_MENU_L1] = { "menu_l1", "q", B_L1 }, [A_MENU_R1] = { "menu_r1", "e", B_R1 },
    [A_FULLSCREEN] = { "fullscreen", "f11" }, [A_FREE_MOUSE] = { "free_mouse", "f1, mouse3" },
};

/* All state below is shared by the window, tick and game threads. */
static SRWLOCK g_lock = SRWLOCK_INIT;
static uint8_t g_down[K_COUNT];
static uint8_t g_stale[K_COUNT];      /* held since before the last menu <-> game change */
static uint32_t g_presses[K_COUNT];
static float g_mouse_x, g_mouse_y;    /* counts since the last player input update */
static float g_wheel;
static int g_freed, g_kbm = 1;        /* pointer given back by the player; last used device */
static volatile uint32_t g_updates;   /* game input updates so far */
static float g_sens, g_aim_sens;
static int g_pause_unfocused, g_focus_pause; /* setting; the window lost the focus while playing */
static ULONGLONG g_reload_end;               /* ask for the reload until then */
static int g_invert, g_aim_toggle, g_crouch_toggle, g_sprint_toggle, g_aim_move, g_grenade_quick;
static INIT_ONCE g_cfg_once = INIT_ONCE_STATIC_INIT;

static BOOL CALLBACK load_config(PINIT_ONCE o, PVOID p, PVOID *c) {
    (void)o; (void)p; (void)c;
    for (int i = 0; i < A_COUNT; i++) {
        char name[48], list[208];
        snprintf(name, sizeof(name), "bind_%s", g_act[i].name);
        snprintf(list, sizeof(list), "%s", moh_cfg_str(name, g_act[i].def));
        int n = 0;
        char *save = NULL;
        for (char *t = strtok_s(list, " ,\t", &save); t; t = strtok_s(NULL, " ,\t", &save)) {
            int k = key_code(t);
            if (!k && _stricmp(t, "none") != 0) printf("[INPUT] %s: unknown key \"%s\"\n", name, t);
            if (k && n < 6) g_act[i].key[n++] = (uint16_t)k;
        }
    }
    g_sens = moh_cfg_float("sensitivity", 1.0f);
    if (!(g_sens > 0.0f)) g_sens = 1.0f;
    g_aim_sens = moh_cfg_float("aim_sensitivity", 1.0f);
    if (!(g_aim_sens > 0.0f)) g_aim_sens = 1.0f;
    g_invert = moh_cfg_int("invert_y", 0);
    g_aim_toggle = moh_cfg_int("aim_toggle", 0);
    g_crouch_toggle = moh_cfg_int("crouch_toggle", 1);
    g_sprint_toggle = moh_cfg_int("sprint_toggle", 0);
    g_aim_move = moh_cfg_int("aim_move", 1);
    g_grenade_quick = moh_cfg_int("grenade_quick", 1);
    g_pause_unfocused = moh_cfg_int("pause_unfocused", 1);
    return TRUE;
}
static void config(void) { InitOnceExecuteOnce(&g_cfg_once, load_config, NULL, NULL); }

/* ---- Gameplay detection ---- */

static volatile ULONGLONG g_last_player_tick = 0;
static volatile uint32_t g_last_player_upd = 0;
static volatile LONG g_menu_polled = 0; /* a menu took input after the last player update */
static volatile ULONGLONG g_movie_tick = 0;
static uint32_t g_pause_upd = 0x80000000u; /* input update that asked for the pause menu */
static uint32_t g_pause_player;            /* +0x20 of the player then; other once the level is gone */
static int g_paused;                       /* the menu on screen is the pause menu or one under it */
static volatile LONG g_question;           /* a yes/no question was put on the screen and not answered yet */

int moh_input_in_gameplay(void) {
    ULONGLONG t = g_last_player_tick;
    /* Cutscenes keep updating the input without the player. While loading nothing updates, which looks
     * like a long hitch, so there only the time tells; keys must survive a hitch. */
    return t != 0 && !g_menu_polled && (int32_t)(g_updates - g_last_player_upd) < 30 && GetTickCount64() - t < 5000u;
}

/* Entry hook of the menu input poll 0x002AB4E8. */
void hle_menu_input_tick(EEContext *ctx) {
    (void)ctx;
    g_menu_polled = 1;
}

/* Entry hook of the movie player's skip poll 0x0027A358 (START or X). */
void hle_movie_input_tick(EEContext *ctx) {
    (void)ctx;
    g_movie_tick = GetTickCount64();
}
static int movie_live(void) { return g_movie_tick && GetTickCount64() - g_movie_tick < 500u; }

/* With the lock held. On a change between menu and game the keys that are down stay "stale" until they
 * are released: the click on "Resume" does not fire, the Escape that paused does not leave the menu. */
static int mode(void) {
    static int last = -1;
    int playing = moh_input_in_gameplay();
    if (playing != last) {
        last = playing;
        memcpy(g_stale, g_down, sizeof(g_stale));
        for (int i = 0; i < A_COUNT; i++) {
            Action *a = &g_act[i];
            for (int k = 0; k < 6; k++) a->seen[k] = g_presses[a->key[k]];
            a->pending = a->out = 0;
            a->hold_upd = 0;
            a->hold_end = 0;
        }
        g_mouse_x = g_mouse_y = 0.0f;
        g_question = 0;
        g_reload_end = 0;
        if (!playing) g_focus_pause = 0;
        g_paused = !playing && g_updates - g_pause_upd < 60u;
    }
    return playing;
}

/* ---- Events from the window (render/src/input.rs) and from scripts ---- */

enum { HOST_FULLSCREEN = 1 };

/* The mouse in the menus and the typewriter: hle/menu_mouse.c. */
extern int moh_menu_click(int down, int movie);
extern int moh_menu_typing(void);
extern void moh_menu_nav(int dir);
extern void moh_pointer_hide(void);
extern void moh_host_pointer(float fx, float fy);
extern void moh_host_char(uint32_t c);
static uint16_t g_press_bits;      /* pad buttons a click stands for, held like a key ... */
static uint32_t g_press_upd;       /* ... until this input update */
static ULONGLONG g_press_end;
static enum { PRESS_NONE, PRESS_NEW, PRESS_DOWN, PRESS_LET_GO } g_press; /* what the pad has shown of it */

/* Keys that write on the typewriter. */
static int is_text_key(int key) {
    return isalnum(key) || key == VK_SPACE || key == VK_BACK || key == VK_OEM_MINUS || key == VK_OEM_PERIOD ||
           (key >= VK_NUMPAD0 && key <= VK_NUMPAD9) || key == VK_SUBTRACT || key == VK_DECIMAL;
}

/* A key went down or up (no auto-repeat needed or harmful). Returns HOST_* requests for the window. */
int moh_host_key(int key, int down) {
    config();
    if (key <= 0 || key >= K_COUNT) return 0;
    int ret = 0;
    AcquireSRWLockExclusive(&g_lock);
    g_kbm = 1;
    if (down && key == VK_LBUTTON && g_freed) { /* a click into the picture takes the pointer again */
        g_freed = 0;
        ReleaseSRWLockExclusive(&g_lock);
        return 0;
    }
    if (key == VK_LBUTTON) {
        /* The menu looks what is under the pointer. */
        if (!(down && moh_input_in_gameplay()) && moh_menu_click(down, movie_live())) {
            ReleaseSRWLockExclusive(&g_lock);
            return 0;
        }
    } else if (down && key != VK_RBUTTON) {
        moh_pointer_hide();
        if (moh_menu_typing()) {
            int dir = key == VK_UP ? 0 : key == VK_DOWN ? 1 : key == VK_LEFT ? 2 : key == VK_RIGHT ? 3 : -1;
            if (dir >= 0) moh_menu_nav(dir);
            if (dir >= 0 || is_text_key(key)) {
                ReleaseSRWLockExclusive(&g_lock);
                return 0;
            }
        }
    }
    if (down && !g_down[key]) {
        g_presses[key]++;
        for (int k = 0; k < 6; k++) {
            if (g_act[A_FULLSCREEN].key[k] == key) ret |= HOST_FULLSCREEN;
            if (g_act[A_FREE_MOUSE].key[k] == key) g_freed = !g_freed;
        }
    }
    g_down[key] = down != 0;
    if (!down) g_stale[key] = 0;
    ReleaseSRWLockExclusive(&g_lock);
    return ret;
}

void moh_host_wheel(float notches) {
    config();
    AcquireSRWLockExclusive(&g_lock);
    g_kbm = 1;
    if (g_wheel * notches < 0.0f) g_wheel = 0.0f;
    g_wheel += notches;
    while (g_wheel >= 1.0f) { g_presses[K_WHEELUP]++; g_wheel -= 1.0f; }
    while (g_wheel <= -1.0f) { g_presses[K_WHEELDOWN]++; g_wheel += 1.0f; }
    ReleaseSRWLockExclusive(&g_lock);
}

/* Unaccelerated mouse counts (raw input). */
void moh_host_motion(float dx, float dy) {
    AcquireSRWLockExclusive(&g_lock);
    g_mouse_x += dx;
    g_mouse_y += dy;
    if (dx != 0.0f || dy != 0.0f) g_kbm = 1;
    ReleaseSRWLockExclusive(&g_lock);
}

/* The window lost the focus: key-up events go elsewhere, so let go of everything. */
void moh_host_release_all(void) {
    AcquireSRWLockExclusive(&g_lock);
    memset(g_down, 0, sizeof(g_down));
    memset(g_stale, 0, sizeof(g_stale));
    for (int i = 0; i < A_COUNT; i++) {
        for (int k = 0; k < 6; k++) g_act[i].seen[k] = g_presses[g_act[i].key[k]];
        g_act[i].pending = 0;
        g_act[i].hold_upd = 0;
        g_act[i].hold_end = 0;
    }
    g_mouse_x = g_mouse_y = g_wheel = 0.0f;
    ReleaseSRWLockExclusive(&g_lock);
}

/* The player went to another window: pause the level. */
void moh_host_focus_lost(void) {
    config();
    AcquireSRWLockExclusive(&g_lock);
    g_focus_pause = g_pause_unfocused && moh_input_in_gameplay();
    ReleaseSRWLockExclusive(&g_lock);
}

/* What the focused window does with the pointer: 0 = shows it (given back with bind_free_mouse),
 * 1 = hides and holds it (menus, movies, loading), 2 = also sends its motion (playing). */
int moh_host_capture(void) {
    int playing = moh_input_in_gameplay();
    return g_freed ? 0 : playing ? 2 : 1;
}

/* ---- Keys -> the game's actions ---- */

/* Action table of the game (0x005EF930 = input manager): the update 0x00210020 clears and refills the
 * records of each port every frame, and 0x00210488 returns a record's value to the game code. */
#define PAD_MANAGER  0x005EF930u
#define ACTION_VALUE(id) (PAD_MANAGER + 0x10u + 0x6Cu + 12u * (id) + 8u)
enum { G_SPRINT = 0x08, G_UP = 0x0A, G_DOWN = 0x0B, G_USE = 0x0C, G_FIRE = 0x0F, G_RELOAD = 0x10, G_AIM = 0x11,
       G_WEAPON = 0x14, G_MELEE = 0x17, G_RISER_R = 0x19, G_RISER_L = 0x1A, G_GRENADE = 0x1B, G_ZOOM_IN = 0x1E,
       G_ZOOM_OUT = 0x1F, G_PAUSE = 0x33, G_MOVE_X = 0x45, G_MOVE_Y = 0x46, G_LOOK_X = 0x47, G_LOOK_Y = 0x48,
       G_USE_HELD = 0x4A, G_LEAVE = 0x4B };

static uint32_t g_player = 0;             /* guest address of the local player */
static float g_look_yaw = 0.0f, g_look_pitch = 0.0f; /* radians still to be turned */
static int g_look_idle = 0;               /* player updates since the view integrators last ran */
static int g_want_stance = -1, g_stance_tries, g_stance_gap, g_crouch_held;
static int g_aim_on, g_sprint_on, g_lean_on, g_zoom;

static float guest_f32(EEContext *ctx, uint32_t addr) {
    float f = 0.0f;
    const uint8_t *p = ee_ptr(ctx, addr);
    if (p) memcpy(&f, p, 4);
    return f;
}

static uint32_t guest_u32(EEContext *ctx, uint32_t addr) {
    uint32_t v = 0;
    const uint8_t *p = ee_ptr(ctx, addr);
    if (p) memcpy(&v, p, 4);
    return v;
}

static uint32_t g_given[3]; /* action ids given since the last "player" script command */

static void give(EEContext *ctx, int id, int value) {
    uint8_t *p = ee_ptr(ctx, ACTION_VALUE((uint32_t)id));
    int32_t cur;
    if (!p) return;
    if (value) g_given[id >> 5] |= 1u << (id & 31);
    memcpy(&cur, p, 4);
    if (abs(value) > abs(cur)) memcpy(p, &value, 4);
}

/* Key held. Movement keys count even when they were already down in a menu. */
static int held(const Action *a, int stale_ok) {
    for (int k = 0; k < 6; k++) if (a->key[k] && g_down[a->key[k]] && (stale_ok || !g_stale[a->key[k]])) return 1;
    return 0;
}

static int new_presses(Action *a) {
    int n = 0;
    for (int k = 0; k < 6; k++) {
        if (!a->key[k]) continue;
        n += (int)(g_presses[a->key[k]] - a->seen[k]);
        a->seen[k] = g_presses[a->key[k]];
    }
    return n;
}

/* Level of an action for this game frame. Every press gives at least one frame down, and two quick
 * presses give a frame up in between, whatever the frame rate. *hit = 1 in the first frame. */
static int level(int id, int stale_ok, int *hit) {
    Action *a = &g_act[id];
    a->pending += new_presses(a);
    if (a->pending > 2) a->pending = 2;
    *hit = 0;
    if (a->pending && !a->out) { a->pending--; a->out = 1; *hit = 1; }
    else if (a->pending) a->out = 0;
    else a->out = held(a, stale_ok);
    return a->out;
}
static int hit(int id) { int h; level(id, 0, &h); return h; }

/* 0x488: 2 standing, 1 crouched, 0 prone. */
#define P_STANCE 0x488u
#define P_FLAGS 0x200u
#define F_AIMING 0x02000000u
#define F_LEANING 0x00040000u
#define F_CHUTE 0x400u
#define F_THROWING 0x04000000u  /* pin pulled */
#define F_CHANGING 0x20000000u  /* weapon change under way */

static int scoped(EEContext *ctx) {
    uint32_t weapon = guest_u32(ctx, g_player + 0x218u);
    return (guest_u32(ctx, g_player + P_FLAGS) & F_AIMING) && weapon && guest_u32(ctx, weapon + 0x12A8u) == 3u;
}

/* Grenade key. The game's action takes a grenade in the hand or puts it away again; fire pulls the pin
 * and letting go of fire throws. With grenade_quick one key does it all: take, pull, throw when the key
 * is let go, back to the weapon. */
static int g_quick, g_quick_wait;
static double g_game_time; /* seconds of player updates, for tests */
static void grenade_key(EEContext *ctx) {
    int press, down = level(A_GRENADE, 0, &press);
    uint32_t cur = guest_u32(ctx, g_player + 0x218u), grenade = guest_u32(ctx, g_player + 0x224u);
    uint32_t flags = guest_u32(ctx, g_player + P_FLAGS);
    if (!g_grenade_quick) {
        if (press) give(ctx, G_GRENADE, 1);
        return;
    }
    if (press && !g_quick) {
        if (cur != grenade) give(ctx, G_GRENADE, 1);
        g_quick = 1;
        g_quick_wait = 0;
        return;
    }
    if (!g_quick) return;
    if (++g_quick_wait > 300 || g_act[A_WEAPON_NEXT].pending || g_act[A_WEAPON_1].pending || g_act[A_WEAPON_2].pending) {
        g_quick = 0;
        return;
    }
    if (g_quick == 1) { /* no grenade left, or on a ladder: the weapon does not change */
        if (cur == grenade && !(flags & F_CHANGING)) g_quick = 2;
        else if (cur != grenade && !(flags & F_CHANGING) && g_quick_wait > 60) g_quick = 0;
    }
    if (g_quick == 2) {
        if (!(flags & F_THROWING) || down) give(ctx, G_FIRE, 1);
        else { g_quick = 3; g_quick_wait = 0; }
    } else if (g_quick == 3) {
        if (cur != grenade || (flags & F_CHANGING)) g_quick = 0; /* the game changes by itself after the last one */
        else if (!(flags & F_THROWING) && g_quick_wait % 4 == 0) give(ctx, G_GRENADE, 1);
    }
}

static void gameplay_actions(EEContext *ctx) {
    int h, run;
    /* Movement: unit length in every direction, as the stick gives. */
    int x = level(A_RIGHT, 1, &h) - level(A_LEFT, 1, &h), y = level(A_BACK, 1, &h) - level(A_FORWARD, 1, &h);
    float m = x && y ? 127.0f * 0.70710678f : 127.0f;
    give(ctx, G_MOVE_X, (int)lrintf((float)x * m));
    give(ctx, G_MOVE_Y, (int)lrintf((float)y * m));
    x = level(A_LOOK_RIGHT, 0, &h) - level(A_LOOK_LEFT, 0, &h);
    y = level(A_LOOK_DOWN, 0, &h) - level(A_LOOK_UP, 0, &h);
    give(ctx, G_LOOK_X, x * 127);
    give(ctx, G_LOOK_Y, y * 127);

    int aim_hit;
    int aim = level(A_AIM, 0, &aim_hit);
    run = level(A_SPRINT, 1, &h);
    if (g_sprint_toggle) {
        if (h) g_sprint_on = !g_sprint_on;
        if (!g_act[A_FORWARD].out) g_sprint_on = 0;
        run = g_sprint_on;
    }
    if (g_aim_toggle) {
        if (aim_hit) g_aim_on = !g_aim_on;
        if (h) g_aim_on = 0; /* sprinting puts the sights down */
        aim = g_aim_on;
    }
    if (run) give(ctx, G_SPRINT, 1);
    if (aim) { give(ctx, G_AIM, 255); give(ctx, G_RISER_L, 255); }
    /* The game drops a reload while the trigger is down and just after a shot. So the key counts for
     * 300 ms, and the trigger is let go meanwhile. */
    ULONGLONG now = GetTickCount64();
    if (hit(A_RELOAD)) g_reload_end = now + 300u;
    int reload = now < g_reload_end, fire = level(A_FIRE, 0, &h);
    if (h) { g_reload_end = 0; reload = 0; } /* a new press on the trigger wins */
    if (reload) give(ctx, G_RELOAD, 1);
    else if (fire) { give(ctx, G_FIRE, 1); give(ctx, G_RISER_R, 255); }
    g_lean_on = level(A_LEAN, 0, &h);

    /* Stance. The game has "up" (which jumps when standing) and "down", one step at a time. */
    int stance = (int)guest_u32(ctx, g_player + P_STANCE);
    int jump = hit(A_JUMP), prone = hit(A_PRONE), crouch_hit;
    int crouch = level(A_CROUCH, 0, &crouch_hit);
    int was = g_want_stance;
    if (jump) {
        if (guest_u32(ctx, g_player + P_FLAGS) & F_CHUTE) { give(ctx, G_USE_HELD, 255); give(ctx, G_LEAVE, 1); } /* flare; bind_use too */
        else if (stance < 2 && !g_look_idle) g_want_stance = 2;
        else give(ctx, G_UP, 1);
    }
    if (prone) g_want_stance = stance == 0 ? 2 : 0;
    if (g_crouch_toggle ? crouch_hit : crouch != g_crouch_held)
        g_want_stance = g_crouch_toggle ? (stance == 1 ? 2 : 1) : crouch ? 1 : 2;
    g_crouch_held = crouch;
    if (g_want_stance != was) { g_stance_tries = 0; g_stance_gap = 0; }
    if (g_want_stance == stance || g_stance_tries > 8) g_want_stance = -1;
    if (g_want_stance >= 0 && g_stance_gap-- <= 0) {
        give(ctx, g_want_stance > stance ? G_UP : G_DOWN, 1);
        g_stance_tries++;
        g_stance_gap = 2;
    }

    int use = level(A_USE, 0, &h);
    if (h) { give(ctx, G_USE, 1); give(ctx, G_LEAVE, 1); }
    if (use) give(ctx, G_USE_HELD, 255);
    if (hit(A_MELEE)) give(ctx, G_MELEE, 1);
    grenade_key(ctx);

    /* The wheel zooms a scope and changes the weapon otherwise. */
    int next = hit(A_WEAPON_NEXT), in = hit(A_ZOOM_IN), out = hit(A_ZOOM_OUT);
    if (scoped(ctx)) {
        if (in || out) { g_zoom = in ? 4 : -4; next = 0; }
        if (g_zoom > 0) { g_zoom--; give(ctx, G_ZOOM_IN, 1); }
        else if (g_zoom < 0) { g_zoom++; give(ctx, G_ZOOM_OUT, 1); }
    } else g_zoom = 0;
    uint32_t cur = guest_u32(ctx, g_player + 0x218u);
    uint32_t w1 = guest_u32(ctx, g_player + 0x21Cu), w2 = guest_u32(ctx, g_player + 0x220u);
    if (hit(A_WEAPON_1) && w1 && cur != w1) next = 1;
    if (hit(A_WEAPON_2) && w2 && cur != w2) next = 1;
    if (next) give(ctx, G_WEAPON, 1);

    int menu = hit(A_PAUSE);
    if (g_focus_pause) { menu = 1; g_focus_pause = 0; }
    if (hit(A_OBJECTIVES)) menu = 1; /* the pause menu opens on the objectives */
    if (menu) give(ctx, G_PAUSE, 1);
}

static void script_mouse(void) { /* the --script "mouse" command writes g_moh_fps_input */
    float dx = g_moh_fps_input.mouse_dx, dy = g_moh_fps_input.mouse_dy;
    g_moh_fps_input.mouse_dx -= dx;
    g_moh_fps_input.mouse_dy -= dy;
    g_mouse_x += dx;
    g_mouse_y += dy;
}

/* Test aid (--script "endlevel"): finishes the level the way an EndLevelTrigger does (0x002FB440),
 * without its prompt and camera: mission complete (game state +0xE24 bit 6), level over (0x002834C8),
 * end screens (0x004FE9C0, 0x004EDFF8), player controls off (0x0028D108). The trigger itself only
 * exists once the level's last part is reached. */
static volatile int g_endlevel;

extern void moh_dispatch(EEContext *ctx, uint32_t target);

static void script_endlevel(EEContext *ctx) {
    if (!g_endlevel) return;
    g_endlevel = 0;
    uint32_t gs = guest_u32(ctx, 0x005B4290u);
    EECpuSave sv;
    EE_CPU_SAVE(ctx, sv);
    ee_wr32(ctx, gs + 0xE24u, guest_u32(ctx, gs + 0xE24u) | 0x40u);
    ctx->r[4].u64[0] = 0x006303D8u;
    ctx->r[5].u64[0] = 1;
    moh_dispatch(ctx, 0x002834C8u);
    ee_wr32(ctx, 0x004FE9C0u, 1);
    ee_wr32(ctx, 0x004EDFF8u, 1);
    ctx->r[4].u64[0] = 0;
    moh_dispatch(ctx, 0x0028D108u);
    EE_CPU_RESTORE(ctx, sv);
    printf("[ENDLEVEL] level finished\n");
}

/* Entry hook of 0x0020FB98, the last call of the per-frame input update 0x00210020. */
void hle_input_update(EEContext *ctx) {
    config();
    AcquireSRWLockExclusive(&g_lock);
    g_updates++;
    if (mode()) {
        gameplay_actions(ctx);
        /* The mouse is never turned into a stick value: the hooks below add it to the view angles, and
         * while the game locks the view it does nothing. */
        script_mouse();
        if (guest_u32(ctx, ACTION_VALUE(G_PAUSE))) { /* key or gamepad */
            g_pause_upd = g_updates;
            g_pause_player = guest_u32(ctx, g_player + 0x20u);
        }
    } else {
        if (g_paused && guest_u32(ctx, g_player + 0x20u) != g_pause_player) g_paused = 0;
        g_want_stance = -1; g_aim_on = g_sprint_on = g_lean_on = g_zoom = g_quick = 0;
    }
    ReleaseSRWLockExclusive(&g_lock);
    script_endlevel(ctx);
}

/* ---- Mouse look ---- */

/* Radians per mouse count at sensitivity 1 and the game's default look speed. */
#define RAD_PER_COUNT 0.0012f

extern void moh_gameplay_frame(uint32_t player); /* hle/kernel.c */

/* Entry hook of the player input update 0x001EE670 (tools/recomp.py ENTRY_HOOKS).
 * $a0 = controller object with its port at +4, $a1 = player. */
void hle_player_input_tick(EEContext *ctx) {
    const uint8_t *port = ee_ptr(ctx, ctx->r[4].u32[0] + 4u);
    if (!port || *port != 0) return;
    config();
    g_last_player_tick = GetTickCount64();
    g_last_player_upd = g_updates;
    g_menu_polled = 0;
    g_player = ctx->r[5].u32[0];
    moh_gameplay_frame(g_player);
    AcquireSRWLockExclusive(&g_lock);
    float dx = g_mouse_x, dy = g_mouse_y;
    g_mouse_x = g_mouse_y = 0.0f;
    ReleaseSRWLockExclusive(&g_lock);
    /* The game's own scaling of the stick: the look speed option (0x001EFA80, limited to 0.2..0.9 at
     * 0x001DC3E0, 0.3 by default) and, with the view zoomed, field of view / normal field of view. */
    float speed = guest_f32(ctx, guest_u32(ctx, 0x005B4290u) + 0x28u);
    if (!(speed > 0.2f)) speed = 0.2f;
    if (speed > 0.9f) speed = 0.9f;
    speed *= RAD_PER_COUNT * g_sens / 0.3f;
    float fov = guest_f32(ctx, g_player + 0x170u), normal = guest_f32(ctx, 0x005EF040u);
    if (fov > 0.0f && fov < normal) speed *= fov / normal;
    if (guest_u32(ctx, g_player + P_FLAGS) & F_AIMING) speed *= g_aim_sens;
    /* Motion that the game does not use this frame (view locked) is dropped, not saved up. */
    g_look_yaw = -dx * speed;
    /* Options record at +0x28 (0x00281040): byte 8 = Invert Y Axis. That or invert_y inverts. */
    const uint8_t *opt = ee_ptr(ctx, guest_u32(ctx, 0x005B4290u) + 0x30u);
    g_look_pitch = (g_invert || (opt && *opt) ? dy : -dy) * speed;
    if (g_look_idle < 1000) g_look_idle++;
    g_game_time += guest_f32(ctx, g_player + 0x210u) / 60.0f;
}

/* Entry hooks of the yaw (0x001DBB58) and pitch (0x001DBEB0) integrators: angle += $f12 * frame
 * time, limits applied by the game. The mouse is added here because the stick path has a response
 * curve, smoothing and a slowdown over targets. Only the regular look update (return address inside
 * 0x001DC018, after its "view locked" exit) takes it. */
static void add_look(EEContext *ctx, uint32_t ret, float *pending) {
    uint32_t player = ctx->r[4].u32[0];
    if (ctx->r[31].u32[0] != ret || player != g_player) return;
    g_look_idle = 0;
    if (*pending == 0.0f) return;
    float dt = guest_f32(ctx, player + 0x210u) / 60.0f;
    if (dt > 0.0f) ctx->f[12].f += *pending / dt;
    *pending = 0.0f;
}
void hle_look_yaw(EEContext *ctx) { add_look(ctx, 0x001DC494u, &g_look_yaw); }
extern void moh_before_pitch(EEContext *ctx, uint32_t player); /* hle/kernel.c */
void hle_look_pitch(EEContext *ctx) {
    moh_before_pitch(ctx, ctx->r[4].u32[0]);
    add_look(ctx, 0x001DC4A0u, &g_look_pitch);
}

/* Entry hook of the parachute update 0x001E94B8: $a0 = player, $f14 = look x, $f15 = look y. It adds
 * look * 0.75 * frame time to the view angles (0x001E97B8, 0x001E9824). */
void hle_chute_update(EEContext *ctx) {
    if (ctx->r[4].u32[0] != g_player) return;
    float dt = guest_f32(ctx, g_player + 0x210u) / 60.0f * 0.75f;
    g_look_idle = 0;
    if (dt > 0.0f) {
        ctx->f[14].f += g_look_yaw / dt;
        ctx->f[15].f += g_look_pitch / dt;
    }
    g_look_yaw = g_look_pitch = 0.0f;
}

/* Entry hook of the movement update 0x001DB5F0: $a0 = player, $f12 = forward, $f13 = strafe. While
 * aiming, the PS2 game roots the player and the left stick leans (flag 0x40000, set when the sights go
 * up). With keys, walking while aiming is what a player expects: the flag is dropped and the game's own
 * factor for that state (0x005EF030, 0.5) applies; holding bind_lean brings the leaning back. */
void hle_player_move(EEContext *ctx) {
    if (ctx->r[4].u32[0] != g_player || !g_aim_move) return;
    uint8_t *p = ee_ptr(ctx, g_player + P_FLAGS);
    uint32_t f;
    if (!p) return;
    memcpy(&f, p, 4);
    if (!(f & F_AIMING)) {
        /* A reload puts the sights down and leaves the lean flag set while the aim key is held: walk. */
        if (!(f & F_LEANING) || !g_kbm || g_lean_on) return;
        f &= ~F_LEANING;
        memcpy(p, &f, 4);
        return;
    }
    if (!g_kbm || g_lean_on) f |= F_LEANING;
    else {
        f &= ~F_LEANING;
        float k = guest_f32(ctx, 0x005EF030u);
        ctx->f[12].f *= k;
        ctx->f[13].f *= k;
    }
    memcpy(p, &f, 4);
}

/* ---- Button prompts ---- */

/* The texts carry tokens for button pictures: "[$ACTION]", "[$CANCEL]" and "[>name]", where name is one
 * of the game's own action names. While the keyboard is in use they become the bound key's name. */
static uint32_t crc32_name(const char *s, size_t n) {
    uint32_t v = 0xFFFFFFFFu;
    for (size_t i = 0; i < n; i++) {
        v ^= (uint8_t)s[i];
        for (int b = 0; b < 8; b++) v = (v >> 1) ^ (0xEDB88320u & (0u - (v & 1u)));
    }
    return ~v;
}

static const char *token_label(const char *t, size_t n, int playing) {
    static const struct { uint32_t hash; int action; const char *text; } names[] = {
        { 0x406089A4u, A_USE, 0 }, { 0x312EF33Au, A_USE, 0 },              /* Action, Action_Action */
        { 0x0925F3EEu, A_AIM, 0 }, { 0x7B826E7Eu, A_AIM, 0 },              /* Aim, Action_Aim */
        { 0xB8B06400u, A_JUMP, 0 }, { 0xF7FC9DF1u, A_JUMP, 0 },            /* Stance_Up, Action_Jump */
        { 0x3EAD78D7u, A_CROUCH, 0 }, { 0xF6948CB0u, A_CROUCH, 0 },        /* Stance_Down, Action_Crouch */
        { 0x53FD645Bu, A_WEAPON_NEXT, 0 }, { 0x80C3BED0u, A_WEAPON_NEXT, 0 },
        { 0x42078790u, A_GRENADE, 0 }, { 0x55934314u, A_GRENADE, 0 },
        { 0xD45AB1FDu, A_RELOAD, 0 }, { 0xF1D943E1u, A_MELEE, 0 }, { 0x99622A1Fu, A_SPRINT, 0 },
        { 0x4E7AC4FEu, A_FIRE, 0 }, { 0x282ED675u, A_FIRE, 0 }, { 0x05671CABu, A_FIRE, 0 },
        { 0xFBC50CD3u, A_MENU_ACCEPT, 0 }, { 0xF82137E7u, A_MENU_BACK, 0 }, /* accept_button, cancel_button */
        { 0xC45986B1u, 0, "Mouse" }, { 0xA15A488Fu, 0, "Mouse" }, { 0x8D4ECC9Au, 0, "Mouse" },
    };
    int a = -1;
    if (n == 7 && memcmp(t, "$ACTION", 7) == 0) a = playing ? A_USE : A_MENU_ACCEPT;
    else if (n == 7 && memcmp(t, "$CANCEL", 7) == 0) a = A_MENU_BACK;
    else if (n > 1 && *t == '>') {
        uint32_t h = crc32_name(t + 1, n - 1);
        for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++)
            if (names[i].hash == h) { if (names[i].text) return names[i].text; a = names[i].action; }
    }
    if (a < 0 || !g_act[a].key[0]) return NULL;
    return key_label(g_act[a].key[0]);
}

/* Unused guest memory below the program (the EE kernel's area on a console). */
#define PROMPT_BUF 0x000F0000u
#define PROMPT_MAX 0x800u

/* Entry hook of 0x00293B70, set text of a rich text object ($a0) to $a1; it makes its own copy. */
void hle_prompt_text(EEContext *ctx) {
    static int on = -1, log = -1;
    config();
    if (on < 0) on = moh_cfg_int("key_prompts", 1);
    if (log < 0) log = moh_cfg_int("input_log", 0);
    const char *s = (const char *)ee_ptr(ctx, ctx->r[5].u32[0]);
    if (!s || !ctx->r[5].u32[0] || !strchr(s, '[')) return;
    if (strstr(s, "[$CANCEL]")) g_question = 1;
    if (log) printf("[INPUT] prompt \"%s\"\n", s);
    if (!on || !g_kbm) return;
    char out[PROMPT_MAX];
    size_t n = 0;
    int playing = moh_input_in_gameplay(), changed = 0;
    while (*s && n < sizeof(out) - 32) {
        const char *e = *s == '[' ? strchr(s, ']') : NULL;
        const char *label = e ? token_label(s + 1, (size_t)(e - s - 1), playing) : NULL;
        if (label) {
            n += (size_t)snprintf(out + n, 32, "(%.24s)", label);
            s = e + 1;
            changed = 1;
        } else out[n++] = *s++;
    }
    out[n] = 0;
    if (!changed || *s) return;
    memcpy(ee_ptr(ctx, PROMPT_BUF), out, n + 1);
    ctx->r[5].u64[0] = PROMPT_BUF;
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
    if (swap < 0) { swap = moh_cfg_int("pad_triggers", 0); }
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
    if (on < 0) { on = moh_cfg_int("input_log", 0); }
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

/* Some questions of the front end are answered with X = No and circle = Yes. There Enter is Yes and Escape
 * No too, as in all the others. hle/menu_keys.c reports such a question for every frame that shows it. */
static volatile ULONGLONG g_circle_yes;
void moh_menu_circle_yes(void) { g_circle_yes = GetTickCount64(); }
static int circle_yes(void) { return g_circle_yes && GetTickCount64() - g_circle_yes < 250u; }

static uint16_t menu_bit(int action) {
    if (circle_yes()) {
        if (action == A_MENU_ACCEPT) return B_CIRCLE;
        if (action == A_MENU_BACK) return B_CROSS;
    }
    return g_act[action].menu_bit;
}

/* Name of the key that stands for a pad button in the menus; NULL if there is none or a gamepad is used. */
const char *moh_menu_key_label(uint16_t button) {
    static int on = -1;
    config();
    if (on < 0) on = moh_cfg_int("key_prompts", 1);
    if (!on || !g_kbm) return NULL;
    for (int i = A_MENU_ACCEPT; i <= A_MENU_LAST; i++)
        if (menu_bit(i) == button && g_act[i].key[0]) return key_label(g_act[i].key[0]);
    return NULL;
}

/* Menu keys as pad buttons. A press lasts until the game has read it twice (or 1 s).
 * Back is TRIANGLE. The first page of the pause menu ignores that and goes back to the game with START.
 * The options page ignores START, so there back is both; a question ("Are you sure you want to quit?")
 * would close and let the START through to the first page. */
static uint16_t menu_buttons(void) {
    static uint16_t bit[A_COUNT]; /* the button a key was pressed for, until it is let go */
    uint16_t bits = 0;
    ULONGLONG now = GetTickCount64();
    int movie = movie_live();
    for (int i = A_MENU_FIRST; i <= A_MENU_LAST; i++) {
        Action *a = &g_act[i];
        if (new_presses(a)) {
            a->hold_upd = g_updates + 2u;
            a->hold_end = now + 1000u;
            bit[i] = menu_bit(i);
            if (i == A_MENU_BACK && movie) bit[i] = B_START;
            else if (i == A_MENU_BACK && g_paused && !g_question) bit[i] |= B_START;
            if (i == A_MENU_BACK || i == A_MENU_ACCEPT) g_question = 0;
        }
        if (held(a, 0) || (now < a->hold_end && (int32_t)(a->hold_upd - g_updates) >= 0))
            bits |= bit[i] ? bit[i] : a->menu_bit;
    }
    return bits;
}

/* Press pad buttons for a click in a menu (game thread). The pad is refreshed 60 times a second and the game
 * may run at three times that rate, so the updates are counted from the refresh that shows the button: a
 * count from the click could be over before any refresh, and the click was lost. */
void moh_menu_press(uint16_t buttons) {
    AcquireSRWLockExclusive(&g_lock);
    g_press_bits = buttons;
    g_press = PRESS_NEW;
    g_press_end = GetTickCount64() + 1000u;
    g_question = 0;
    ReleaseSRWLockExclusive(&g_lock);
}

/* The buttons for this refresh of the pad. */
static uint16_t press_buttons(void) {
    ULONGLONG now = GetTickCount64();
    if (g_press == PRESS_NEW) {
        if (now >= g_press_end) { g_press = PRESS_NONE; return 0; }
        g_press = PRESS_DOWN;
        g_press_upd = g_updates + 2u;
        g_press_end = now + 1000u;
    }
    if (g_press != PRESS_DOWN) return 0;
    if (now < g_press_end && (int32_t)(g_press_upd - g_updates) >= 0) return g_press_bits;
    g_press = PRESS_LET_GO;
    g_press_upd = g_updates + 2u;
    g_press_end = now + 1000u;
    return 0;
}

/* Still down, or not let go long enough for a second press. */
int moh_menu_press_busy(void) {
    if (g_press == PRESS_NONE) return 0;
    return GetTickCount64() < g_press_end && (g_press != PRESS_LET_GO || (int32_t)(g_press_upd - g_updates) >= 0);
}

/* Let the game read one of its own actions as pressed in this frame. */
void moh_menu_action(EEContext *ctx, int id) { give(ctx, id, 1); }

/* Called at each VBLANK of the game, 60 times a second (hle_pad_refresh). */
void moh_input_merge(MohPadState *out, MohPadState *out2) {
    const MohFpsInput *in = &g_moh_fps_input;
    config();
    /* pad_player = 2: the first gamepad is player 2, player 1 has keyboard and mouse. */
    static int first = -1;
    if (first < 0) first = moh_cfg_int("pad_player", 1) == 2;
    MohPadState gp;
    memset(&gp, 0, sizeof(gp));
    if (first) poll_gamepad(0, out2);
    else {
        poll_gamepad(0, &gp);
        poll_gamepad(1, out2);
    }
    AcquireSRWLockExclusive(&g_lock);
    int playing = mode();
    uint16_t keys = playing ? 0 : menu_buttons();
    if (playing) g_press = PRESS_NONE;
    else keys |= press_buttons();
    if (gp.buttons || gp.lx != 0.0f || gp.ly != 0.0f || gp.rx != 0.0f || gp.ry != 0.0f) { g_kbm = 0; moh_pointer_hide(); }
    ReleaseSRWLockExclusive(&g_lock);

    out->buttons = (uint16_t)(in->pad_buttons | gp.buttons | keys);
    out->lx = clamp1(in->lx + gp.lx);
    out->ly = clamp1(in->ly + gp.ly);
    out->rx = clamp1(in->rx + gp.rx);
    out->ry = clamp1(in->ry + gp.ry);
    input_log(0, out, playing);
    input_log(1, out2, playing);
}

/* ---- Script commands for tests (src/main.c --script) ---- */

/* key <name> down|up|<ms>   wheel <notches>   motion <dx> <dy>   focuslost   player
 * point <x> <y> (fractions of the picture)   type <text>
 * Same entry points as the window. Returns 0 for a command it does not know. */
extern void moh_menu_apt_script(const char *line);
int moh_input_script(EEContext *ctx, const char *line) {
    char cmd[32] = "", a[32] = "", b[32] = "";
    int n = sscanf(line, "%31s %31s %31s", cmd, a, b);
    if (strcmp(cmd, "key") == 0 && n == 3) {
        int k = key_code(a);
        if (!k) printf("[SCRIPT] unknown key %s\n", a);
        if (strcmp(b, "up") != 0) moh_host_key(k, 1);
        if (k == VK_BACK && strcmp(b, "up") != 0) moh_host_char(8);
        if (isdigit((unsigned char)b[0])) Sleep((DWORD)atoi(b));
        if (strcmp(b, "down") != 0) moh_host_key(k, 0);
    } else if (strcmp(cmd, "wheel") == 0) moh_host_wheel((float)atof(a));
    else if (strcmp(cmd, "motion") == 0) moh_host_motion((float)atof(a), (float)atof(b));
    else if (strcmp(cmd, "point") == 0) {
        g_kbm = 1;
        moh_host_pointer((float)atof(a) + 0.01f, (float)atof(b));
        moh_host_pointer((float)atof(a), (float)atof(b));
    } else if (strcmp(cmd, "type") == 0) {
        for (const char *c = a; *c; c++) {
            moh_host_key(toupper((unsigned char)*c), 1);
            moh_host_char((uint8_t)*c);
            moh_host_key(toupper((unsigned char)*c), 0);
        }
    } else if (strcmp(cmd, "endlevel") == 0) g_endlevel = 1;
    else if (strcmp(cmd, "apt") == 0) moh_menu_apt_script(line + 4);
    else if (strcmp(cmd, "focuslost") == 0) { moh_host_release_all(); moh_host_focus_lost(); }
    else if (strcmp(cmd, "player") == 0) {
        uint32_t p = g_player;
        printf("[PLAYER] given=");
        for (int i = 0; i < 0x60; i++) if (g_given[i >> 5] >> (i & 31) & 1u) printf("%02X,", i);
        memset(g_given, 0, sizeof(g_given));
        printf(" p=%08X play=%d yaw=%.6f pitch=%.6f pos=(%.3f,%.3f,%.3f) stance=%u flags=%08X fov=%.2f dt=%.4f weapon=%08X slots=%08X,%08X upd=%u time=%.4f\n",
               p, moh_input_in_gameplay(), (double)guest_f32(ctx, p + 0x12Cu), (double)guest_f32(ctx, p + 0x110u),
               (double)guest_f32(ctx, p + 0x90u), (double)guest_f32(ctx, p + 0x94u), (double)guest_f32(ctx, p + 0x98u),
               guest_u32(ctx, p + P_STANCE), guest_u32(ctx, p + P_FLAGS), (double)guest_f32(ctx, p + 0x170u),
               (double)guest_f32(ctx, p + 0x210u) / 60.0, guest_u32(ctx, p + 0x218u), guest_u32(ctx, p + 0x21Cu),
               guest_u32(ctx, p + 0x220u), g_updates, g_game_time);
    } else return 0;
    return 1;
}

/* Line i of the key section of a new moh.ini (hle/first_run.c). */
int moh_input_describe(int i, char *out, size_t n) {
    if (i < 0 || i >= A_COUNT) return 0;
    snprintf(out, n, "bind_%s = %s", g_act[i].name, g_act[i].def);
    return 1;
}
