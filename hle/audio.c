/* Host audio output (see audio.h). */
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <mmsystem.h>
#include "audio.h"

#define RATE        48000
#define RING_FRAMES (RATE / 2)          /* 0.5 s */
#define HDR_FRAMES  480             /* 10 ms per waveOut buffer */
#define NUM_HDRS    4               /* 40 ms queued in the driver */
#define MAX_BACKLOG (RATE / 5)      /* more than 200 ms buffered: drop down to KEEP_BACKLOG */
#define KEEP_BACKLOG (RATE / 10)

static int g_dev_default = 0;
static int g_inited = 0;

/* SPSC ring: producer = game thread, consumer = waveOut thread. */
static int16_t g_ring[RING_FRAMES * 2];
static volatile LONG g_wpos = 0, g_rpos = 0;   /* frame counters (mod 2^31) */

static FILE *g_wav = NULL;
static uint32_t g_wav_frames = 0, g_wav_flushed = 0;

void audio_set_device_default(int on) { g_dev_default = on; }

static void wav_header(FILE *f, uint32_t frames) {
    uint32_t data = frames * 4u, riff = 36u + data, fmt_size = 16u, rate = RATE, brate = RATE * 4u;
    uint16_t pcm = 1, ch = 2, align = 4, bits = 16;
    fseek(f, 0, SEEK_SET);
    fwrite("RIFF", 1, 4, f); fwrite(&riff, 4, 1, f); fwrite("WAVEfmt ", 1, 8, f);
    fwrite(&fmt_size, 4, 1, f); fwrite(&pcm, 2, 1, f); fwrite(&ch, 2, 1, f); fwrite(&rate, 4, 1, f);
    fwrite(&brate, 4, 1, f); fwrite(&align, 2, 1, f); fwrite(&bits, 2, 1, f);
    fwrite("data", 1, 4, f); fwrite(&data, 4, 1, f);
    fseek(f, 0, SEEK_END);
}

static DWORD WINAPI wave_thread(LPVOID p) {
    (void)p;
    HANDLE ev = CreateEventA(NULL, FALSE, FALSE, NULL);
    WAVEFORMATEX wf;
    memset(&wf, 0, sizeof(wf));
    wf.wFormatTag = WAVE_FORMAT_PCM; wf.nChannels = 2; wf.nSamplesPerSec = RATE;
    wf.wBitsPerSample = 16; wf.nBlockAlign = 4; wf.nAvgBytesPerSec = RATE * 4;
    HWAVEOUT wo;
    MMRESULT mr = waveOutOpen(&wo, WAVE_MAPPER, &wf, (DWORD_PTR)ev, 0, CALLBACK_EVENT);
    if (mr != MMSYSERR_NOERROR) {
        printf("[AUDIO] waveOutOpen failed (%u); no device output\n", (unsigned)mr);
        return 0;
    }
    printf("[AUDIO] waveOut device open: 48000 Hz stereo s16\n");
    static int16_t bufs[NUM_HDRS][HDR_FRAMES * 2];
    WAVEHDR hdr[NUM_HDRS];
    memset(hdr, 0, sizeof(hdr));
    for (int i = 0; i < NUM_HDRS; i++) {
        hdr[i].lpData = (LPSTR)bufs[i];
        hdr[i].dwBufferLength = sizeof(bufs[i]);
        waveOutPrepareHeader(wo, &hdr[i], sizeof(WAVEHDR));
        hdr[i].dwFlags |= WHDR_DONE;
    }
    for (;;) {
        for (int i = 0; i < NUM_HDRS; i++) {
            if (!(hdr[i].dwFlags & WHDR_DONE)) continue;
            LONG avail = g_wpos - g_rpos;
            /* Keep latency bounded: the producer renders ~100 ms ahead of the wall clock (hle/iop.c);
             * if more piled up (device clock drift, catch-up bursts), drop the oldest audio. */
            if (avail > MAX_BACKLOG) { g_rpos = g_wpos - KEEP_BACKLOG; avail = KEEP_BACKLOG; }
            int n = avail < HDR_FRAMES ? (int)avail : HDR_FRAMES;
            for (int k = 0; k < n; k++) {
                uint32_t r = (uint32_t)(g_rpos + k) % RING_FRAMES;
                bufs[i][k * 2] = g_ring[r * 2];
                bufs[i][k * 2 + 1] = g_ring[r * 2 + 1];
            }
            memset(&bufs[i][n * 2], 0, (size_t)(HDR_FRAMES - n) * 4u);
            InterlockedExchangeAdd(&g_rpos, n);
            hdr[i].dwFlags &= ~WHDR_DONE;
            waveOutWrite(wo, &hdr[i], sizeof(WAVEHDR));
        }
        WaitForSingleObject(ev, 50);
    }
    return 0;
}

static void audio_init(void) {
    g_inited = 1;
    const char *wav = getenv("MOH_AUDIO_WAV");
    if (wav && *wav) {
        g_wav = fopen(wav, "wb");
        if (g_wav) { wav_header(g_wav, 0); printf("[AUDIO] writing mixer output to %s\n", wav); }
    }
    const char *dev = getenv("MOH_AUDIO_DEVICE");
    int want = dev ? atoi(dev) != 0 : g_dev_default;
    if (want) CreateThread(NULL, 0, wave_thread, NULL, 0, NULL);
}

void audio_push(const int16_t *stereo, int frames) {
    if (!g_inited) audio_init();
    if (g_wav) {
        fwrite(stereo, 4, (size_t)frames, g_wav);
        g_wav_frames += (uint32_t)frames;
        if (g_wav_frames - g_wav_flushed >= RATE / 2) {   /* keep the header valid if killed */
            wav_header(g_wav, g_wav_frames);
            fflush(g_wav);
            g_wav_flushed = g_wav_frames;
        }
    }
    for (int k = 0; k < frames; k++) {
        uint32_t w = (uint32_t)(g_wpos + k) % RING_FRAMES;
        g_ring[w * 2] = stereo[k * 2];
        g_ring[w * 2 + 1] = stereo[k * 2 + 1];
    }
    InterlockedExchangeAdd(&g_wpos, frames);
}
