#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdlib.h>
#include "moh_clock.h"

static int64_t g_freq, g_virtual_now;
static int g_mode = -1;

int moh_clock_virtual(void) {
    if (g_mode < 0) {
        const char *e = getenv("MOH_VIRTUAL_TIME");
        g_mode = (e && *e && *e != '0') ? 1 : 0;
    }
    return g_mode;
}

int64_t moh_clock_freq(void) {
    if (!g_freq) {
        LARGE_INTEGER f;
        QueryPerformanceFrequency(&f);
        g_freq = f.QuadPart;
    }
    return g_freq;
}

int64_t moh_clock_now(void) {
    if (moh_clock_virtual()) {
        g_virtual_now += moh_clock_freq() / 1000000; /* a loop that polls the clock must end */
        return g_virtual_now;
    }
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return t.QuadPart;
}

void moh_clock_advance(int64_t ticks) { g_virtual_now += ticks; }
