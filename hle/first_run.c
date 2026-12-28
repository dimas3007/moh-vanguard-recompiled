/* Writes moh.ini next to the exe when there is none: every player setting with its default, commented
 * out, so that a setting nobody touched follows the program's default. */
#include <stdio.h>
#include <string.h>
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include "moh_config.h"

static const char *const TEXT[] = {
    "# Medal of Honor: Vanguard - settings.\n"
    "# Take the # away from a line and change the value; the game reads this file when it starts.\n"
    "# Each line shows the default. Delete the file to get a fresh one.\n"
    "\n"
    "# ---- Disc ----\n"
    "# iso =                   # your disc image of the USA release (SLUS-21597); the launcher fills this in\n"
    "\n"
    "# ---- Picture ----\n"
    "# renderer = hw           # hw = graphics card, sw = processor\n"
    "# scale = window          # internal resolution: window = as sharp as the window, or 1 to 8 times 640x448\n"
    "# aspect = 16:9           # 4:3, 16:9, 16:10, 21:9\n"
    "# fov = 1.0               # field of view, times the game's own (0.6 to 1.6)\n"
    "# anisotropy = 8          # texture sharpness at flat angles: 1, 2, 4, 8, 16\n"
    "# aa = 4                  # edge smoothing (MSAA): off, 2, 4, 8\n"
    "# fps = display           # frame rate: display (as fast as the screen), 60 to 360, or 30 (as on the PS2)\n"
    "# vsync = 1               # 1 = wait for the screen, 0 = do not\n"
    "# window_size = 1600x900  # size of the window at start\n"
    "# fullscreen = 1          # 0 = start in a window (F11 and Alt+Enter change it any time)\n"
    "\n",
    "# ---- Soldiers ----\n"
    "# npc_fire_rate = 0.75    # submachine guns of soldiers: 1 = as on the PS2 (11 rounds a second), down to 0.3\n"
    "\n"
    "# ---- Mouse and aiming ----\n"
    "# sensitivity = 1.0       # mouse speed; 1.0 turns 0.069 degrees per mouse count\n"
    "# aim_sensitivity = 1.0   # times this while aiming (the zoom is already taken into account)\n"
    "# invert_y = 0            # 1 = mouse forward looks down\n"
    "# aim_toggle = 0          # 0 = hold to aim, 1 = press to aim, press again to stop\n"
    "# aim_move = 1            # 1 = walk while aiming, 0 = the movement keys lean, as on the PS2\n"
    "# crouch_toggle = 1       # 1 = press to crouch, press again to stand, 0 = hold to crouch\n"
    "# sprint_toggle = 0       # 1 = press once, sprint until you stop\n"
    "# grenade_quick = 1       # 1 = one key takes the grenade, throws it when you let go and returns to\n"
    "#                         # the weapon, 0 = the key takes the grenade, fire throws it\n"
    "# pause_unfocused = 1     # 1 = pause when another window comes to the front\n"
    "# key_prompts = 1         # 1 = texts name your key, 0 = pictures of the PS2 buttons\n"
    "\n",
    "# ---- Gamepad (XInput) ----\n"
    "# pad_triggers = 0        # 1 = fire and aim on RT and LT, grenade and sprint on RB and LB\n"
    "# pad_player = 1          # 2 = the gamepad is player 2, keyboard and mouse are player 1\n"
    "\n",
    "# ---- Keys ----\n"
    "# One or more keys per action, separated by commas; none = no key.\n"
    "# Names: a-z 0-9 f1-f24 mouse1 (left) mouse2 (right) mouse3 (middle) mouse4 mouse5 wheelup wheeldown\n"
    "# space enter escape tab backspace capslock shift rshift ctrl rctrl alt ralt up down left right insert\n"
    "# delete home end pageup pagedown minus equals comma period slash semicolon quote backquote backslash\n"
    "# lbracket rbracket kp0-kp9 kpplus kpminus kpmultiply kpdivide kpperiod\n",
    NULL };

extern int moh_input_describe(int i, char *out, size_t n); /* hle/input.c: "bind_x = keys" */

void moh_print_default_ini(FILE *f) {
    char line[256];
    for (int i = 0; TEXT[i]; i++) fputs(TEXT[i], f);
    for (int i = 0; moh_input_describe(i, line, sizeof(line)); i++) fprintf(f, "# %s\n", line);
}

void moh_write_default_ini(void) {
    char path[1100];
    FILE *f;
    if (moh_beside_exe(path, sizeof(path), "moh.ini") != 0) return;
    if (GetFileAttributesA("moh.ini") != INVALID_FILE_ATTRIBUTES) return;
    f = fopen(path, "wx"); /* fails when it exists */
    if (!f) return;
    moh_print_default_ini(f);
    fclose(f);
}
