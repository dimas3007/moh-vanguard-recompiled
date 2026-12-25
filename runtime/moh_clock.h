#pragma once
#include <stdint.h>
/* The guest's hardware clock: VBLANK, timers, alarms and the sound chip all read it.
 *
 * Normally it is QueryPerformanceCounter. With MOH_VIRTUAL_TIME=1 (tests) it stands still while
 * guest code runs and jumps to the next event when the guest waits, so a run behaves as on a
 * machine that never misses a frame, whatever the host load. Comparing 30 and 60 fps needs that. */
int64_t moh_clock_now(void);
int64_t moh_clock_freq(void);
int     moh_clock_virtual(void);
void    moh_clock_advance(int64_t ticks); /* virtual mode only */

/* Wakes the game thread out of moh_spin_wait: something it may be waiting for has changed
 * (called by the GS thread for SIGNAL / FINISH). */
void    moh_wake_game_thread(void);
