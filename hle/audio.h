#pragma once
#include <stdint.h>

/* Host audio output for the SPU2 mixer: 48 kHz stereo s16.
 * - Device output through winmm waveOut on its own thread (MOH_AUDIO_DEVICE=0/1 overrides the
 *   default, which is on for the window build and off for --headless/--script runs).
 * - MOH_AUDIO_WAV=<path> also writes everything the mixer produced to a WAV file. */
void audio_set_device_default(int on);
void audio_push(const int16_t *stereo, int frames);   /* game thread only */
