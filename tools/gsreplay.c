/* Deterministic GS replay: feeds a GIF/privileged-register log recorded by the game
 * (MOH_GS_RECORD=<file>, see gs/gs.c) through gs/gs.c and prints, for every DISPFB2 flip, a
 * hash of the presented 640x448 frame and of the whole 4 MB VRAM. Two builds of gs.c (for
 * example the one on main and an optimized one) must print identical lines: that is the
 * bit-exactness test of rasterizer changes. It also times the replay, so it doubles as a
 * benchmark on real game traffic.
 *
 * This file #includes the gs.c given by GS_C (default ../gs/gs.c) so it can read the VRAM.
 * Built and run by tools/gsreplay.py.
 *
 *   gsreplay.exe <log> [-q] [-dump <dir> <flip>[,<flip>...]] [-vram <dir> <flip>[,<flip>...]]
 *     -q      only print the summary (and a final combined hash)
 *     -stop N stop after N flips
 *     -sim K  (gs.c with GS_TEST_HOOKS) race test: no threads; every batch is drawn at its barrier
 *             one worker after the other, K=1 ascending, K=2 descending (MOH_GS_THREADS workers)
 *     -restart N  join and restart the rasterizer threads every N flips
 *     -cmp    (with MOH_GS_THREADS=0) draw every primitive with the AVX2 and the scalar rasterizer and
 *             report the first one that differs; very slow, use -stop
 *     -noraster  drop the draws: times parsing, uploads and vertex setup only
 *     -dump   write <dir>/f<flip>.ppm for the listed flips (presented frame)
 *     -vram   write <dir>/v<flip>.bin (raw 4 MB VRAM) for the listed flips
 *     -hw [N]    (built with --hw) use the hardware renderer at N x 640x448 (default 1); -dump writes the
 *             frame at 640x448, -shot the full-size frame; present hashes then depend on the GPU
 *     -shot   write <dir>/s<flip>.ppm at render size for the listed flips
 *     -skip K start timing after K flips
 *     -loop N play the part after the first K flips (-skip) N times: enough time to measure on a short log
 * PATH2/PATH3 records run with the EE thread's MXCSR (round toward zero), PATH1 records with VU1's
 * (round to nearest), as in the game: texture coordinates depend on it.
 */
#define GS_TEST_HOOKS 1
#ifndef GS_C
#define GS_C "../gs/gs.c"
#endif
#include GS_C
#include <xmmintrin.h>
#include <mmsystem.h>

#ifdef GS_HAS_SYNC_NAMES /* gs.c without its asynchronous front end (gs/gs_async.c) */
void gs_gif_feed(const uint8_t *data, uint32_t qwc) { gs_gif_feed_sync(data, qwc); }
uint32_t gs_gif_feed_packet(const uint8_t *data, uint32_t max_qwc) { return gs_gif_feed_packet_sync(data, max_qwc); }
void gs_priv_wr64(uint32_t phys, uint64_t val) { gs_priv_wr64_sync(phys, val); }
#endif

/* ---- stubs for the few runtime symbols gs.c references ---- */
static uint8_t s_ram[32u * 1024u * 1024u], s_spr[16u * 1024u];
uint8_t *g_ee_ram = s_ram, *g_ee_spr = s_spr;
void moh_wake_game_thread(void) {}
void moh_fire_intc(EEContext *ctx, uint32_t cause) { (void)ctx; (void)cause; }
void moh_fire_dmac(EEContext *ctx, uint32_t ch) { (void)ctx; (void)ch; }
uint32_t ee_mmio_rd32(EEContext *ctx, uint32_t a) { (void)ctx; (void)a; return 0; }
uint64_t ee_mmio_rd64(EEContext *ctx, uint32_t a) { (void)ctx; (void)a; return 0; }
void ee_mmio_wr32(EEContext *ctx, uint32_t a, uint32_t v) { (void)ctx; (void)a; (void)v; }
void ee_mmio_wr64(EEContext *ctx, uint32_t a, uint64_t v) { (void)ctx; (void)a; (void)v; }
void ee_lq_mmio(EEContext *ctx, int rt, uint32_t a) { (void)ctx; (void)rt; (void)a; }
void ee_sq_mmio(EEContext *ctx, int rt, uint32_t a) { (void)ctx; (void)rt; (void)a; }
void ee_cop2_warn_callms(uint32_t pc) { (void)pc; }
void ee_cop2_warn_unimpl(uint32_t pc, uint32_t w) { (void)pc; (void)w; }
uint32_t g_vu0_ctl[32];
/* the window side of the input (render/src/input.rs) */
int moh_host_key(int key, int down) { (void)key; (void)down; return 0; }
void moh_host_wheel(float n) { (void)n; }
void moh_host_motion(float dx, float dy) { (void)dx; (void)dy; }
void moh_host_release_all(void) {}
void moh_host_focus_lost(void) {}
float moh_aspect(void) { return 16.0f / 9.0f; }
int moh_host_capture(void) { return 0; }

static uint64_t hash64(const void *p, size_t n) {
    const uint64_t *q = (const uint64_t *)p;
    uint64_t h = 0x9E3779B97F4A7C15ull ^ (uint64_t)n;
    for (size_t i = 0; i < n / 8; i++) {
        h ^= q[i] * 0xC2B2AE3D27D4EB4Full;
        h = (h << 31) | (h >> 33);
        h *= 0x9E3779B97F4A7C15ull;
    }
    return h ^ (h >> 29);
}

static double now_ms(void) {
    static LARGE_INTEGER f;
    LARGE_INTEGER c;
    if (!f.QuadPart) QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&c);
    return (double)c.QuadPart * 1000.0 / (double)f.QuadPart;
}

static double ft_ms(FILETIME k, FILETIME u) {
    return (double)((((uint64_t)k.dwHighDateTime << 32) | k.dwLowDateTime) + (((uint64_t)u.dwHighDateTime << 32) | u.dwLowDateTime)) / 10000.0;
}

/* -prof <file>: sample the replay thread's instruction pointer about every millisecond and write
 * "<rva hex> <count>" lines (build with MOH_EXTRA_CFLAGS=-g and feed them to llvm-symbolizer). */
static HANDLE g_prof_thread;
static volatile LONG g_prof_stop;
static uint32_t *g_prof_hist, g_prof_len;
static uint64_t g_prof_base;
static DWORD WINAPI prof_main(LPVOID p) {
    (void)p;
    static CONTEXT c;
    while (!g_prof_stop) {
        Sleep(1);
        if (SuspendThread(g_prof_thread) == (DWORD)-1) break;
        c.ContextFlags = CONTEXT_CONTROL;
        BOOL ok = GetThreadContext(g_prof_thread, &c);
        ResumeThread(g_prof_thread);
        if (ok && c.Rip - g_prof_base < g_prof_len) g_prof_hist[c.Rip - g_prof_base]++;
    }
    return 0;
}

static void prof_write(const char *path) {
    if (!path) return;
    g_prof_stop = 1;
    FILE *o = fopen(path, "w");
    for (uint32_t i = 0; o && i < g_prof_len; i++) if (g_prof_hist[i]) fprintf(o, "%x %u\n", i, g_prof_hist[i]);
    if (o) fclose(o);
}

static double cpu_ms_thread(void) { FILETIME c, e, k, u; return GetThreadTimes(GetCurrentThread(), &c, &e, &k, &u) ? ft_ms(k, u) : 0; }
static double cpu_ms_proc(void) { FILETIME c, e, k, u; return GetProcessTimes(GetCurrentProcess(), &c, &e, &k, &u) ? ft_ms(k, u) : 0; }

static int in_list(const char *list, unsigned v) {
    if (!list) return 0;
    const char *p = list;
    while (*p) {
        char *e;
        unsigned long a = strtoul(p, &e, 10), b = a;
        if (*e == '-') b = strtoul(e + 1, &e, 10);
        if (v >= a && v <= b) return 1;
        if (*e != ',') break;
        p = e + 1;
    }
    return 0;
}

int main(int argc, char **argv) {
    if (argc < 2) { fprintf(stderr, "usage: gsreplay <log> [-q] [-dump dir flips] [-vram dir flips]\n"); return 2; }
    int quiet = 0, sim = 0;
    unsigned restart = 0;
    unsigned stop = 0xFFFFFFFFu;
    const char *dump_dir = NULL, *dump_list = NULL, *vram_dir = NULL, *vram_list = NULL;
    const char *prof = NULL, *shot_dir = NULL, *shot_list = NULL;
    int hw = 0;
    unsigned skip = 0, loops = 1;
    long loop_pos = -1;
    for (int i = 2; i < argc; i++) {
        if (!strcmp(argv[i], "-prof") && i + 1 < argc) { prof = argv[++i]; continue; }
        if (!strcmp(argv[i], "-shot") && i + 2 < argc) { shot_dir = argv[i + 1]; shot_list = argv[i + 2]; i += 2; continue; }
        if (!strcmp(argv[i], "-skip") && i + 1 < argc) { skip = (unsigned)strtoul(argv[++i], NULL, 10); continue; }
        if (!strcmp(argv[i], "-loop") && i + 1 < argc) { loops = (unsigned)strtoul(argv[++i], NULL, 10); continue; }
        if (!strcmp(argv[i], "-hw")) { hw = 1; if (i + 1 < argc && argv[i + 1][0] >= '1' && argv[i + 1][0] <= '9') hw = atoi(argv[++i]); continue; }
        if (!strcmp(argv[i], "-q")) quiet = 1;
        else if (!strcmp(argv[i], "-stop") && i + 1 < argc) stop = (unsigned)strtoul(argv[++i], NULL, 10);
        else if (!strcmp(argv[i], "-sim") && i + 1 < argc) sim = atoi(argv[++i]);
#ifdef GS_AVX
        else if (!strcmp(argv[i], "-cmp")) g_q_cmp = 1;
#endif
        else if (!strcmp(argv[i], "-noraster")) gs_set_raster(0);
        else if (!strcmp(argv[i], "-restart") && i + 1 < argc) restart = (unsigned)strtoul(argv[++i], NULL, 10);
        else if (!strcmp(argv[i], "-dump") && i + 2 < argc) { dump_dir = argv[i + 1]; dump_list = argv[i + 2]; i += 2; }
        else if (!strcmp(argv[i], "-vram") && i + 2 < argc) { vram_dir = argv[i + 1]; vram_list = argv[i + 2]; i += 2; }
    }
    FILE *f = fopen(argv[1], "rb");
    if (!f) { fprintf(stderr, "cannot open %s\n", argv[1]); return 2; }
    setvbuf(f, NULL, _IOFBF, 1 << 22);
    size_t cap = 1 << 20;
    uint8_t *buf = (uint8_t *)malloc(cap);
    uint32_t *fb = (uint32_t *)malloc(640 * 448 * 4);
    unsigned flips = 0;
    uint64_t combined = 0, feeds = 0, qw = 0;
    double t_gs = 0, hw_cpu0 = 0, hw_proc0 = 0, hw_wall0 = 0;
#ifdef GS_ACQ /* gs.c versions with the threaded rasterizer */
    g_q_sim = sim;
#else
    if (sim || restart) { fprintf(stderr, "-sim/-restart: not supported by this gs.c\n"); return 2; }
#endif
    if (prof) {
        g_prof_base = (uint64_t)GetModuleHandle(NULL);
        g_prof_len = 8u << 20;
        g_prof_hist = (uint32_t *)calloc(g_prof_len, 4);
        DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &g_prof_thread, 0, FALSE, DUPLICATE_SAME_ACCESS);
        timeBeginPeriod(1);
        CreateThread(NULL, 0, prof_main, NULL, 0, NULL);
    }
    gs_init();
#ifdef GS_HAVE_HW
    if (hw) {
        char v[16];
        snprintf(v, sizeof v, "%d", hw);
        if (!getenv("MOH_SCALE")) _putenv_s("MOH_SCALE", v);
        if (hw == 1 && !getenv("MOH_AA")) _putenv_s("MOH_AA", "1"); /* comparable with the software renderer */
        if (!moh_hw_init_offscreen()) { fprintf(stderr, "no usable GPU\n"); return 2; }
        gs_hw_enable(1);
        hw_switch();
    }
#else
    if (hw) { fprintf(stderr, "built without --hw\n"); return 2; }
#endif
    for (;;) {
        if (loop_pos < 0 && flips && flips == skip) loop_pos = ftell(f);
        int type = fgetc(f);
        if (type == EOF) {
            if (loop_pos < 0 || loops < 2) break;
            loops--;
            fseek(f, loop_pos, SEEK_SET);
            continue;
        }
        if (type == 'I') {
            gs_init();
#ifdef GS_HAS_STATE_RECORD
        } else if (type == 'S') { /* log started in the middle of a run (script command gsrecord) */
            if (!gs_state_io(f, 1)) { fprintf(stderr, "state record does not fit this gs.c\n"); return 3; }
#endif
        } else if (type == 'F' || type == 'K') {
            uint32_t n;
            if (fread(&n, 4, 1, f) != 1) break;
            if ((size_t)n * 16u > cap) { while ((size_t)n * 16u > cap) cap *= 2; buf = (uint8_t *)realloc(buf, cap); }
            if (fread(buf, 16, n, f) != n) break;
            double t0 = now_ms();
            unsigned csr = _mm_getcsr();
            _mm_setcsr(type == 'F' ? 0xFFC0u : 0x9FC0u);
            if (type == 'F') gs_gif_feed(buf, n); else gs_gif_feed_packet(buf, n);
            _mm_setcsr(csr);
            t_gs += now_ms() - t0;
            feeds++; qw += n;
        } else if (type == 'P') {
            uint32_t phys; uint64_t val;
            if (fread(&phys, 4, 1, f) != 1 || fread(&val, 8, 1, f) != 1) break;
            double t0 = now_ms();
            gs_priv_wr64(phys, val);
            t_gs += now_ms() - t0;
            if (phys == 0x12000090u) {
                int w, h;
#ifdef GS_HAVE_HW
                if (hw) {
                    if (flips + 1 == skip) { moh_hw_finish(); t_gs = 0; feeds = 0; hw_cpu0 = cpu_ms_thread(); hw_proc0 = cpu_ms_proc(); hw_wall0 = now_ms(); }
                    int want = in_list(dump_list, flips) || in_list(shot_list, flips);
                    if (flips + 1 == skip && prof) memset(g_prof_hist, 0, g_prof_len * 4u);
                    if (!want && quiet) { flips++; if (flips >= stop) break; continue; }
                    moh_hw_finish();
                    if (!quiet) { char st[400]; moh_hw_stats(st, sizeof st); printf("flip %u 3d=%d %s\n", flips, gs_frame_is_3d(), st); }
                    if (in_list(shot_list, flips)) {
                        uint32_t sw = 0, sh = 0;
                        uint32_t *px = (uint32_t *)malloc(5120u * 3584u * 4u);
                        char name[600]; snprintf(name, sizeof name, "%s/s%05u.ppm", shot_dir, flips);
                        FILE *o = moh_hw_capture(px, 5120u * 3584u, &sw, &sh, 1) ? fopen(name, "wb") : NULL;
                        if (o) {
                            fprintf(o, "P6\n%u %u\n255\n", sw, sh);
                            for (uint32_t i = 0; i < sw * sh; i++) fwrite(&px[i], 1, 3, o);
                            fclose(o);
                        }
                        free(px);
                    }
                }
#endif
                gs_get_framebuffer(fb, &w, &h);
                uint64_t hp = hash64(fb, 640 * 448 * 4);
                uint64_t hv = hash64(g_vram, GS_VRAM_SIZE);
                combined = (combined ^ hp) * 0x100000001B3ull ^ hv;
                if (!quiet) printf("flip %u present=%016llx vram=%016llx\n", flips, (unsigned long long)hp, (unsigned long long)hv);
                if (in_list(dump_list, flips)) {
                    char name[600]; snprintf(name, sizeof name, "%s/f%05u.ppm", dump_dir, flips);
                    FILE *o = fopen(name, "wb");
                    if (o) {
                        fprintf(o, "P6\n640 448\n255\n");
                        for (int i = 0; i < 640 * 448; i++) { uint8_t c[3] = { (uint8_t)fb[i], (uint8_t)(fb[i] >> 8), (uint8_t)(fb[i] >> 16) }; fwrite(c, 1, 3, o); }
                        fclose(o);
                    }
                }
                if (in_list(vram_list, flips)) {
                    char name[600]; snprintf(name, sizeof name, "%s/v%05u.bin", vram_dir, flips);
                    FILE *o = fopen(name, "wb");
                    if (o) { fwrite(g_vram, 1, GS_VRAM_SIZE, o); fclose(o); }
                }
                flips++;
#ifdef GS_ACQ
                if (restart && flips % restart == 0) gs_shutdown();
#endif
                if (flips >= stop) break;
            }
        } else {
            fprintf(stderr, "bad record type 0x%02X at %ld\n", type, ftell(f) - 1);
            return 3;
        }
    }
#ifdef GS_HAVE_HW
    if (hw) {
        char st[400];
        moh_hw_finish();
        moh_hw_stats(st, sizeof st);
        printf("texture memo: %u hits, %u misses\n", g_hw_memo_hit, g_hw_memo_miss);
        unsigned n = flips > skip ? flips - skip : 1;
        printf("hw %s\nhw per flip: gs_thread_cpu_ms=%.2f process_cpu_ms=%.2f wall_ms=%.2f (%u flips)\n", st,
               (cpu_ms_thread() - hw_cpu0) / n, (cpu_ms_proc() - hw_proc0) / n, (now_ms() - hw_wall0) / n, n);
        fflush(stdout);
        prof_write(prof);
        TerminateProcess(GetCurrentProcess(), 0);
    }
#endif
#ifdef GS_ACQ
    printf("batches=%llu serial=%llu\n", (unsigned long long)g_q_stat_barrier, (unsigned long long)g_q_stat_serial);
    { double t0 = now_ms(); gs_shutdown(); t_gs += now_ms() - t0; }
#endif
    prof_write(prof);
    FILETIME c, e, k, u;
    double main_cpu = 0, proc_cpu = 0;
    if (GetThreadTimes(GetCurrentThread(), &c, &e, &k, &u)) main_cpu = ft_ms(k, u);
    if (GetProcessTimes(GetCurrentProcess(), &c, &e, &k, &u)) proc_cpu = ft_ms(k, u);
    printf("summary flips=%u feeds=%llu qw=%llu gs_ms=%.1f (%.2f ms/flip) main_cpu_ms=%.0f process_cpu_ms=%.0f combined=%016llx\n", flips,
           (unsigned long long)feeds, (unsigned long long)qw, t_gs, flips ? t_gs / flips : 0.0, main_cpu, proc_cpu,
           (unsigned long long)combined);
    return 0;
}
