#pragma once
#include <stdint.h>

/* Native PC Mouse & Keyboard FPS Input Contract for Medal of Honor: Vanguard
 *
 * Phase 1: Maps WASD/Space/R/Ctrl/Mouse buttons -> DualShock 2 (PADMAN HLE).
 * Phase 2: Injects raw mouse delta (SDL_SetWindowRelativeMouseMode) directly into
 *          player camera yaw/pitch angles in MOH5RDVD.ELF guest RAM when in gameplay.
 */
typedef struct MohFpsInput {
    /* Raw mouse deltas accumulated since last game frame (pixels) */
    float mouse_dx;
    float mouse_dy;
    float sensitivity_hip;   /* default ~0.0022 rad/px */
    float sensitivity_ads;   /* default ~0.0011 rad/px */
    int   raw_aim_active;    /* 1 in gameplay, 0 in menus/pause/cutscenes */

    /* Digital DualShock 2 bitmask (active-low on PS2, active-high here before inversion) */
    uint16_t pad_buttons;
    /* Analog sticks in [-1.0, 1.0] (WASD -> left stick; fallback mouse -> right stick) */
    float lx, ly;
    float rx, ry;
} MohFpsInput;

extern MohFpsInput g_moh_fps_input;
