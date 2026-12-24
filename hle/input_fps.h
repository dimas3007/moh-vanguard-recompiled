#pragma once
#include <stdint.h>

/* PC input for Medal of Honor: Vanguard.
 *
 * The window (render/src/lib.rs) and the --script driver fill g_moh_fps_input. hle/input.c adds
 * an XInput gamepad and turns mouse motion into right-stick deflection. hle/sif.c writes the
 * merged state into the PADMAN buffers as a DualShock 2 in port 1; a second gamepad is port 2.
 */
typedef struct MohFpsInput {
    /* Raw mouse motion since the last player input update (counts) */
    float mouse_dx;
    float mouse_dy;
    float sensitivity_hip;   /* reserved */
    float sensitivity_ads;   /* reserved */
    int   raw_aim_active;    /* reserved */

    /* Digital DualShock 2 bitmask (active-low on PS2, active-high here before inversion) */
    uint16_t pad_buttons;
    /* Analog sticks in [-1.0, 1.0] (WASD -> left stick; arrow keys -> right stick) */
    float lx, ly;
    float rx, ry;
} MohFpsInput;

extern MohFpsInput g_moh_fps_input;

/* hle/input.c */
typedef struct MohPadState { uint16_t buttons; float lx, ly, rx, ry; } MohPadState;

/* 1 while the game polls a player's controls (in a level, not paused, no menu on top). */
int  moh_input_in_gameplay(void);
/* State for this instant. port1: keyboard, mouse, script and first gamepad merged. port2: second
 * gamepad, or the first one with MOH_PAD_PLAYER=2 (split-screen multiplayer). */
void moh_input_merge(MohPadState *port1, MohPadState *port2);
