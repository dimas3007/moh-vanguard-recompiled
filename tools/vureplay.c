/* Replays the VU1 run states written by MOH_VU_RECORD (gs/vu1.c): prints the time per run and a
 * hash of every result (registers, flags, data memory, GIF packets). Two interpreter builds are
 * equivalent on the recording when their hashes match.
 *
 *   clang -std=c11 -O2 -Iruntime -Ihle -Igs tools/vureplay.c gs/vu1.c gs/vu1_jit.c -o build/vureplay.exe
 *   build/vureplay.exe <recording> [passes] [-v]      -v: one hash per run
 * MOH_VU_JIT=0 replays with the interpreter; the first pass of the JIT includes compiling. */
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include "vu1.h"
#include "vu1_int.h"
#include "gs.h"

static uint64_t g_hash;
static int g_hashing;
static void mix(const void *p, size_t n) {
    const uint8_t *b = (const uint8_t *)p;
    for (; n >= 4; n -= 4, b += 4) {
        uint32_t v;
        memcpy(&v, b, 4);
        g_hash = (g_hash ^ v) * 0x100000001B3ull;
        g_hash ^= g_hash >> 29;
    }
}
uint32_t gs_gif_feed_packet(const uint8_t *data, uint32_t qwc) { if (g_hashing) mix(data, qwc * 16u); return qwc; }
uint64_t gs_get_kick_count(void) { return 0; }
void vu1_async_sync(void) {}

int main(int argc, char **argv) {
    enum { HEAD = offsetof(Vu1State, flag_pipe), REC = 8 + HEAD + 16 };
    if (argc < 2) return 1;
    int passes = argc > 2 ? atoi(argv[2]) : 1, verbose = argc > 3;
    FILE *f = fopen(argv[1], "rb");
    if (!f) return 1;
    _fseeki64(f, 0, SEEK_END);
    size_t n = (size_t)(_ftelli64(f) / REC);
    rewind(f);
    uint8_t *all = malloc(n * REC);
    if (!all || fread(all, REC, n, f) != n) return 1;
    uint64_t *best = calloc(n, sizeof(uint64_t)); /* fastest pass of each run: least disturbed by other processes */
    if (!best) return 1;
    uint64_t t = 0, t1 = 0, total = 14695981039346656037ull;
    for (int p = 0; p < passes; p++) {
        for (size_t i = 0; i < n; i++) {
            uint32_t hdr[2], tail[4];
            const uint8_t *r = all + i * REC;
            memcpy(hdr, r, 8);
            if (memcmp(g_vu1.code, r + 8, sizeof(g_vu1.code)) != 0) g_vu1_code_gen++;
            memcpy(&g_vu1, r + 8, HEAD);
            memcpy(tail, r + 8 + HEAD, 16);
            g_vu1.tops = tail[0]; g_vu1.top = tail[1]; g_vu1.itop = tail[2]; g_vu1.pc = tail[3];
            LARGE_INTEGER a, b;
            g_hashing = p == 0;
            g_hash = total;
            QueryPerformanceCounter(&a);
            vu1_run(hdr[0], (int)hdr[1]);
            QueryPerformanceCounter(&b);
            t += (uint64_t)(b.QuadPart - a.QuadPart);
            if (p == 0) t1 = t;
            if (p == 0 || (uint64_t)(b.QuadPart - a.QuadPart) < best[i]) best[i] = (uint64_t)(b.QuadPart - a.QuadPart);
            if (p == 0) {
                mix(g_vu1.mem, sizeof(g_vu1.mem));
                mix(g_vu1.vf, sizeof(g_vu1.vf));
                mix(&g_vu1.acc, 16);
                mix(g_vu1.vi, sizeof(g_vu1.vi));
                mix(&g_vu1.q, offsetof(Vu1State, flag_pipe) - offsetof(Vu1State, q));
                mix(&g_vu1.pc, 4);
                if (verbose) printf("%zu start=%u hash=%016llx\n", i, hdr[0], (unsigned long long)g_hash);
                total = verbose ? 14695981039346656037ull : g_hash;
            }
        }
    }
    LARGE_INTEGER fr;
    uint64_t tb = 0;
    for (size_t i = 0; i < n; i++) tb += best[i];
    QueryPerformanceFrequency(&fr);
    printf("%zu runs, hash %016llx, %.2f us/run", n, (unsigned long long)total,
           (double)t * 1e6 / (double)fr.QuadPart / (double)(n * (size_t)passes));
    if (passes > 1) printf(" (first pass %.2f, later %.2f, fastest %.2f)", (double)t1 * 1e6 / (double)fr.QuadPart / (double)n,
                           (double)(t - t1) * 1e6 / (double)fr.QuadPart / (double)(n * (size_t)(passes - 1)),
                           (double)tb * 1e6 / (double)fr.QuadPart / (double)n);
    printf("\n");
    if (getenv("MOH_VU_JIT_STATS")) vu1_jit_print_stats();
#ifdef VUJIT_PROFILE
    vu1_jit_profile();
#endif
    return 0;
}
