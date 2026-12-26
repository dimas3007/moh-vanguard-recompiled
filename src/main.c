#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include "ee_ctx.h"
#include "ee_mem.h"
#include "iso9660.h"
#include "input_fps.h"
#include "memcard.h"
#include "gs.h"
#include "recomp_decls.h"

#ifdef MOH_HAS_WGPU_RENDER
typedef void (*MohFbCallback)(uint32_t *out_rgba, int *out_w, int *out_h);
#include "gs_hw.h"
extern int  moh_render_shot(const char *path, unsigned w, unsigned h);
extern void moh_render_run_window(MohFbCallback fb_cb, MohFpsInput *input);
#endif

extern void moh_dump_threads(void);
extern int moh_input_script(EEContext *ctx, const char *line); /* hle/input.c */

static int g_test_yes = 0;
static int g_test_campaign = 0;
static EEContext *g_crash_ctx = NULL;
static char g_crash_log_path[MAX_PATH] = "crash.log";

void moh_write_crash_log(const char *reason, uint32_t pc, uint32_t code, void *rip, uint64_t fault_va) {
    /* MOH_CRASH_RAM=<path>: guest RAM at the time of the crash, for offline analysis. */
    const char *ram_path = getenv("MOH_CRASH_RAM");
    FILE *rf = ram_path && g_crash_ctx ? fopen(ram_path, "wb") : NULL;
    if (rf) { fwrite(g_crash_ctx->ram, 1, EE_RAM_SIZE, rf); fclose(rf); }
    FILE *f = fopen(g_crash_log_path, "a");
    fprintf(stderr, "\n=== [MOH CRASH: %s] ===\n", reason);
    fprintf(stderr, "pc=0x%08X code=0x%08X rip=%p fault_va=0x%llX\n",
            pc, code, rip, (unsigned long long)fault_va);
    if (g_crash_ctx) {
        fprintf(stderr, "Guest EE: ra=0x%08X sp=0x%08X a0=0x%08X a1=0x%08X v0=0x%08X syscalls=%llu\n",
                g_crash_ctx->r[31].u32[0], g_crash_ctx->r[29].u32[0],
                g_crash_ctx->r[4].u32[0], g_crash_ctx->r[5].u32[0], g_crash_ctx->r[2].u32[0],
                (unsigned long long)g_crash_ctx->syscall_count);
    }
    if (g_crash_ctx) {
        /* Guest call chain hint: code addresses found on the guest stack (return addresses). */
        uint32_t sp = g_crash_ctx->r[29].u32[0];
        int found = 0;
        fprintf(stderr, "Guest stack code ptrs:");
        for (uint32_t off = 0; off < 0x1000u && found < 48; off += 4) {
            /* RAM/scratchpad only: ee_rd32 on a bad sp would run MMIO side effects */
            const uint8_t *p = ee_ptr(g_crash_ctx, (sp + off) & ~3u);
            if (!p) break;
            uint32_t v;
            memcpy(&v, p, 4);
            if (v >= 0x0010A000u && v < 0x004ED870u && (v & 3u) == 0) {
                fprintf(stderr, " %X:%08X", off, v);
                found++;
            }
        }
        fprintf(stderr, "\n");
    }
    fflush(stderr);
    if (f) {
        fprintf(f, "\n=== [MOH CRASH: %s] ===\n", reason);
        fprintf(f, "pc=0x%08X code=0x%08X rip=%p fault_va=0x%llX\n",
                pc, code, rip, (unsigned long long)fault_va);
        if (g_crash_ctx) {
            fprintf(f, "Guest EE: ra=0x%08X sp=0x%08X a0=0x%08X a1=0x%08X v0=0x%08X syscalls=%llu\n",
                    g_crash_ctx->r[31].u32[0], g_crash_ctx->r[29].u32[0],
                    g_crash_ctx->r[4].u32[0], g_crash_ctx->r[5].u32[0], g_crash_ctx->r[2].u32[0],
                    (unsigned long long)g_crash_ctx->syscall_count);
        }
        fclose(f);
    }
}

static LONG WINAPI moh_crash_handler(EXCEPTION_POINTERS *ep) {
    DWORD code = ep && ep->ExceptionRecord ? ep->ExceptionRecord->ExceptionCode : 0;
    void *addr = ep && ep->ExceptionRecord ? ep->ExceptionRecord->ExceptionAddress : NULL;
    ULONG_PTR fault_va = (ep && ep->ExceptionRecord && ep->ExceptionRecord->NumberParameters >= 2)
                             ? ep->ExceptionRecord->ExceptionInformation[1] : 0;
    moh_write_crash_log("WIN32_EXCEPTION", 0, (uint32_t)code, addr, (uint64_t)fault_va);
    moh_dump_threads();
    return EXCEPTION_EXECUTE_HANDLER;
}

static DWORD WINAPI headless_watchdog(LPVOID param) {
    EEContext *ctx = (EEContext *)param;
    if (g_test_campaign) {
        Sleep(20000);
        const struct { const char *name; uint16_t btn; int wait_ms; } seq[] = {
            { "1: MC -> Yes (CIRCLE)",         1u << 13, 2500 },
            { "2: Title -> Profile (CROSS)",   1u << 14, 2500 },
            { "3: Profile -> New (CROSS)",     1u << 14, 2500 },
            { "4: Name -> OK (START)",         1u << 3,  2500 },
            { "5: Save? -> No (CIRCLE)",       1u << 13, 2500 },
            { "6: Sure? -> Yes (CIRCLE)",      1u << 13, 3000 },
            { "7: MainMenu -> Campaign (CROSS)", 1u << 14, 3000 },
            { "8: Difficulty -> Start (CROSS)",  1u << 14, 3000 },
            { "9: Extra Confirm (CROSS)",        1u << 14, 4000 },
        };
        for (int s = 0; s < (int)(sizeof(seq)/sizeof(seq[0])); s++) {
            printf("[TEST-CAMP] %s\n", seq[s].name);
            fflush(stdout);
            g_moh_fps_input.pad_buttons |= seq[s].btn;
            Sleep(250);
            g_moh_fps_input.pad_buttons &= ~seq[s].btn;
            Sleep(seq[s].wait_ms);
        }
        Sleep(4000);
    } else if (g_test_yes) {
        Sleep(18000);
        printf("[TEST-INPUT] Pressing ENTER on Memory Card dialogue (should select Yes)...\n");
        g_moh_fps_input.pad_buttons |= (1u << 3);
        Sleep(300);
        g_moh_fps_input.pad_buttons &= ~(1u << 3);
        Sleep(3500);
        printf("[TEST-INPUT] Pressing ENTER on Title Screen (should open Main Menu)...\n");
        g_moh_fps_input.pad_buttons |= (1u << 3);
        Sleep(300);
        g_moh_fps_input.pad_buttons &= ~(1u << 3);
        Sleep(3500);
    } else {
        Sleep(18000);
    }
    printf("[WATCHDOG] snapshot: ra=0x%08X sp=0x%08X syscalls=%llu gif_kicks=%llu draws=%llu\n",
           ctx->r[31].u32[0], ctx->r[29].u32[0],
           (unsigned long long)ctx->syscall_count,
           (unsigned long long)gs_get_kick_count(),
           (unsigned long long)gs_get_draw_count());
    moh_dump_threads();
    gs_dump_ppm("build/frame.ppm");
    printf("[WATCHDOG] Framebuffer dumped to build/frame.ppm\n");
    fflush(stdout);
    ExitProcess(0);
    return 0;
}

/* Scripted input driver (--script <file>), for headless menu walkthroughs.
 * One command per line, '#' starts a comment:
 *   wait <ms>                 sleep
 *   frames <n>                wait for n game frames (GIF kicks)
 *   vb <n>                    run until n VBLANKs (1/59.94 s) after the last stop, and stop the
 *                             game there until the next vb (vb 0: let it run on)
 *   gameplay                  run until a player is in control, and stop there like vb
 *   endlevel                  finish the level as its end trigger does (hle/input.c)
 *   calls <file>              write and clear the call counts (MOH_RECOMP_COUNT, tools/recomp.py)
 *   press <button> [hold_ms]  tap a pad button (default hold 200 ms)
 *   hold <button>             press and keep a pad button down
 *   release <button>|all      let go of a held button (all: every button, sticks centred)
 *   stick <lx> <ly> <rx> <ry> set both analog sticks, each axis -1..1 (0 = centre;
 *                             ly -1 = forward/up, rx +1 = turn right); stays until changed
 *   mouse <dx> <dy>           add mouse motion in counts (as the window does)
 *   dump <path.ppm>           dump the current framebuffer
 *   state                     print watchdog snapshot + threads
 *   pad                       print the game's port-0 pad record (type, state, buttons, sticks)
 *   memdump <addr> <len> <f>  write <len> bytes of guest RAM at <addr> (hex) to file <f>
 *   live <file>               continue with commands appended to <file> as they arrive
 *   peek <addr>               print one guest word (hex)
 *   peekf <addr> [n]          print n guest floats
 *   poke <addr> <value>       write one guest word (hex; RAM only)
 *   raster <0|1>              0 = skip GS drawing (fast-forward menus and loading), 1 = draw
 *   vurecord <0|1>            record VU1 run states to MOH_VU_RECORD (see gs/vu1.c)
 *   exit                      quit the process
 * Buttons: select l3 r3 start up right down left l2 r2 l1 r1 triangle circle cross square */
static const char *g_script_path = NULL;

/* Sampling profiler (script commands "prof start" / "prof dump <path>"): a host thread
 * suspends the game thread every ~1 ms and histograms its RIP. The dump lists
 * "<rva hex> <count>" lines; symbolize with llvm-nm on the exe (tools/profsym.py). */
#define PROF_HASH_BITS 20
static HANDLE g_prof_target = NULL;
static volatile int g_prof_on = 0;
static uint64_t *g_prof_keys = NULL;
static uint32_t *g_prof_counts = NULL;
static uint64_t g_prof_samples = 0;

static void prof_add(uint64_t rip) {
    uint32_t mask = (1u << PROF_HASH_BITS) - 1u;
    uint32_t h = (uint32_t)((rip * 0x9E3779B97F4A7C15ull) >> (64 - PROF_HASH_BITS));
    for (uint32_t n = 0; n <= mask; n++, h = (h + 1u) & mask) {
        if (g_prof_keys[h] == rip) { g_prof_counts[h]++; return; }
        if (g_prof_keys[h] == 0) { g_prof_keys[h] = rip; g_prof_counts[h] = 1; return; }
    }
}

static DWORD WINAPI prof_thread(LPVOID param) {
    (void)param;
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
    for (;;) {
        Sleep(1);
        if (!g_prof_on) continue;
        if (SuspendThread(g_prof_target) == (DWORD)-1) continue;
        CONTEXT c;
        memset(&c, 0, sizeof(c));
        c.ContextFlags = CONTEXT_CONTROL;
        if (GetThreadContext(g_prof_target, &c) && g_prof_on) {
            prof_add(c.Rip);
            g_prof_samples++;
        }
        ResumeThread(g_prof_target);
    }
    return 0;
}

static void prof_command(const char *arg, const char *line) {
    if (strcmp(arg, "start") == 0) {
        if (!g_prof_keys) {
            g_prof_keys = (uint64_t *)calloc((size_t)1 << PROF_HASH_BITS, sizeof(uint64_t));
            g_prof_counts = (uint32_t *)calloc((size_t)1 << PROF_HASH_BITS, sizeof(uint32_t));
            CreateThread(NULL, 0, prof_thread, NULL, 0, NULL);
        }
        g_prof_on = 1;
    } else if (strcmp(arg, "dump") == 0 && g_prof_keys) {
        char path[400] = {0};
        g_prof_on = 0;
        Sleep(20);
        if (sscanf(line, "%*s %*s %399s", path) != 1) return;
        FILE *f = fopen(path, "w");
        if (!f) return;
        uint64_t base = (uint64_t)(uintptr_t)GetModuleHandleA(NULL);
        fprintf(f, "# samples %llu base %llX\n", (unsigned long long)g_prof_samples, (unsigned long long)base);
        for (size_t i = 0; i < ((size_t)1 << PROF_HASH_BITS); i++) {
            if (!g_prof_keys[i]) continue;
            HMODULE mod = NULL;
            char mname[MAX_PATH] = "?";
            if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                   (LPCSTR)(uintptr_t)g_prof_keys[i], &mod) && mod != GetModuleHandleA(NULL)) {
                /* Outside the exe (ntdll wait, ucrt memcpy, ...): "<rva> <count> <module>!<offset>" */
                GetModuleFileNameA(mod, mname, MAX_PATH);
                const char *bs = strrchr(mname, '\\');
                fprintf(f, "%llX %u %s!%llX\n", (unsigned long long)(g_prof_keys[i] - base), g_prof_counts[i],
                        bs ? bs + 1 : mname, (unsigned long long)(g_prof_keys[i] - (uint64_t)(uintptr_t)mod));
                continue;
            }
            fprintf(f, "%llX %u\n", (unsigned long long)(g_prof_keys[i] - base), g_prof_counts[i]);
        }
        fclose(f);
        memset(g_prof_keys, 0, ((size_t)1 << PROF_HASH_BITS) * sizeof(uint64_t));
        memset(g_prof_counts, 0, ((size_t)1 << PROF_HASH_BITS) * sizeof(uint32_t));
        g_prof_samples = 0;
    }
}

static int script_button_bit(const char *name) {
    static const char *names[16] = { "select", "l3", "r3", "start", "up", "right", "down", "left",
                                     "l2", "r2", "l1", "r1", "triangle", "circle", "cross", "square" };
    for (int i = 0; i < 16; i++) if (_stricmp(name, names[i]) == 0) return i;
    return -1;
}

extern void moh_script_run_vblanks(int n); /* hle/kernel.c */
extern uint32_t g_gameplay_player;
extern void moh_dump_calls(const char *path);

static DWORD WINAPI script_driver(LPVOID param) {
    EEContext *ctx = (EEContext *)param;
    FILE *f = fopen(g_script_path, "r");
    if (!f) { fprintf(stderr, "[SCRIPT] cannot open %s\n", g_script_path); ExitProcess(2); }
    char line[512];
    DWORD t0 = GetTickCount();
    int live = 0;
    for (;;) {
        if (!fgets(line, sizeof(line), f)) {
            if (!live) break;
            clearerr(f); /* live mode: wait for more lines to be appended */
            Sleep(250);
            continue;
        }
        char *hash = strchr(line, '#');
        if (hash) *hash = '\0';
        char cmd[64] = {0}, arg[400] = {0};
        int hold = 200;
        int n = sscanf(line, "%63s %399s %d", cmd, arg, &hold);
        if (n <= 0) continue;
        uint32_t ui_st = ctx->ram ? ee_rd32(ctx, 0x004F0654u) : 0;
        printf("[SCRIPT t=%lu k=%llu ui=%u] %s %s\n", (unsigned long)(GetTickCount() - t0), (unsigned long long)gs_get_kick_count(), ui_st, cmd, arg);
        fflush(stdout);
        if (strcmp(cmd, "wait") == 0) {
            Sleep((DWORD)atoi(arg));
        } else if (strcmp(cmd, "frames") == 0) {
            /* Wait for N game frames (GIF kicks), at most 120 s (or the optional third argument,
             * in ms, for slow or heavily loaded hosts): steps follow game speed. */
            uint64_t target = gs_get_kick_count() + (uint64_t)atoi(arg);
            DWORD limit = (n >= 3 && hold > 0) ? (DWORD)hold : 120000u;
            DWORD ts = GetTickCount();
            while (gs_get_kick_count() < target && GetTickCount() - ts < limit) Sleep(5);
        } else if (strcmp(cmd, "vb") == 0) {
            moh_script_run_vblanks(atoi(arg));
        } else if (strcmp(cmd, "gameplay") == 0) {
            moh_script_run_vblanks(-1);
            printf("[GAMEPLAY] player=0x%08X vblank=%u\n", g_gameplay_player, ee_rd32(ctx, 0x004EDB10u));
        } else if (strcmp(cmd, "calls") == 0) {
            moh_dump_calls(arg);
        } else if (strcmp(cmd, "press") == 0) {
            int bit = script_button_bit(arg);
            if (bit < 0) { fprintf(stderr, "[SCRIPT] unknown button %s\n", arg); continue; }
            g_moh_fps_input.pad_buttons |= (uint16_t)(1u << bit);
            Sleep((DWORD)hold);
            g_moh_fps_input.pad_buttons &= (uint16_t)~(1u << bit);
        } else if (strcmp(cmd, "hold") == 0 || strcmp(cmd, "release") == 0) {
            int down = (cmd[0] == 'h');
            if (!down && _stricmp(arg, "all") == 0) {
                g_moh_fps_input.pad_buttons = 0;
                g_moh_fps_input.lx = g_moh_fps_input.ly = 0.0f;
                g_moh_fps_input.rx = g_moh_fps_input.ry = 0.0f;
                continue;
            }
            int bit = script_button_bit(arg);
            if (bit < 0) { fprintf(stderr, "[SCRIPT] unknown button %s\n", arg); continue; }
            if (down) g_moh_fps_input.pad_buttons |= (uint16_t)(1u << bit);
            else      g_moh_fps_input.pad_buttons &= (uint16_t)~(1u << bit);
        } else if (strcmp(cmd, "stick") == 0) {
            float lx = 0, ly = 0, rx = 0, ry = 0;
            if (sscanf(line, "%*s %f %f %f %f", &lx, &ly, &rx, &ry) < 2) {
                fprintf(stderr, "[SCRIPT] stick needs <lx> <ly> [<rx> <ry>]\n");
                continue;
            }
            g_moh_fps_input.lx = lx; g_moh_fps_input.ly = ly;
            g_moh_fps_input.rx = rx; g_moh_fps_input.ry = ry;
        } else if (strcmp(cmd, "mouse") == 0) {
            float dx = 0, dy = 0;
            if (sscanf(line, "%*s %f %f", &dx, &dy) == 2) { g_moh_fps_input.mouse_dx += dx; g_moh_fps_input.mouse_dy += dy; }
        } else if (strcmp(cmd, "dump") == 0) {
            gs_async_sync();
            gs_dump_ppm(arg);
#ifdef MOH_HAS_WGPU_RENDER
        } else if (strcmp(cmd, "shot") == 0) { /* shot <file.ppm> [w h]: the picture as the window shows it (hardware renderer) */
            char path[512] = {0};
            unsigned w = 1920, h = 1080;
            if (sscanf(line, "%*s %511s %u %u", path, &w, &h) >= 1) {
                gs_async_sync();
                moh_hw_finish();
                if (!moh_render_shot(path, w, h)) printf("[SCRIPT] shot: the hardware renderer is not active\n");
            }
        } else if (strcmp(cmd, "hwstats") == 0) {
            char st[400] = "";
            moh_hw_stats(st, sizeof st);
            printf("[SCRIPT] hw %s\n", st);
#endif
        } else if (strcmp(cmd, "dumpfb") == 0) { /* dumpfb <fbp hex> <path> [fbw]: raw PSMCT32 buffer, 640x448 */
            char path[512] = {0};
            unsigned fbp = 0;
            unsigned fbw = 10;
            if (sscanf(line, "%*s %x %511s %u", &fbp, path, &fbw) >= 2) { gs_async_sync(); gs_dump_fbp_ppm(path, fbp, fbw); }
        } else if (strcmp(cmd, "state") == 0) {
            printf("[SCRIPT] ra=0x%08X sp=0x%08X syscalls=%llu gif_kicks=%llu draws=%llu\n",
                   ctx->r[31].u32[0], ctx->r[29].u32[0], (unsigned long long)ctx->syscall_count,
                   (unsigned long long)gs_get_kick_count(), (unsigned long long)gs_get_draw_count());
            moh_dump_threads();
        } else if (strcmp(cmd, "pad") == 0) { /* game-side pad record, port 0 slot 0 (fn_00354B50) */
            printf("[SCRIPT] pad0 rec @0x0064AA80:");
            const uint8_t *pr = ee_ptr(ctx, 0x0064AA80u);
            for (int i = 0; i < 32 && pr; i++) printf(" %02X", pr[i]);
            printf("\n");
        } else if (strcmp(cmd, "memdump") == 0) { /* memdump <addr hex> <len hex> <file>: raw guest RAM */
            unsigned addr = 0, len = 0;
            char path[400] = {0};
            if (sscanf(line, "%*s %x %x %399[^\r\n]", &addr, &len, path) == 3) {
                FILE *mf = fopen(path, "wb");
                if (mf) {
                    /* guest RAM/scratchpad only (this runs on the script thread: no MMIO) */
                    for (unsigned i = 0; i < len; i++) {
                        const uint8_t *p = ee_ptr(ctx, addr + i);
                        fputc(p ? *p : 0, mf);
                    }
                    fclose(mf);
                }
            }
        } else if (strcmp(cmd, "live") == 0) {
            /* live <file>: keep reading commands appended to <file> (interactive control). */
            char path[512] = {0};
            if (sscanf(line, "%*s %511[^\r\n]", path) == 1) {
                FILE *lf = fopen(path, "r");
                if (!lf) { fprintf(stderr, "[SCRIPT] cannot open live file %s\n", path); continue; }
                fclose(f);
                f = lf;
                live = 1;
            }
        } else if (strcmp(cmd, "perf") == 0) {
            /* Game-thread CPU time per GIF kick since the previous "perf": a load-independent
             * cost measure when other processes compete for the host CPU. */
            static uint64_t last_cpu = 0, last_kicks = 0, last_gs_wait = 0, last_gs_waits = 0;
            static DWORD last_wall = 0;
            uint64_t gs_wait = 0, gs_waits = 0;
            gs_async_wait_stats(&gs_wait, &gs_waits);
            FILETIME ct, et, kt, ut;
            uint64_t cpu = 0;
            if (g_prof_target && GetThreadTimes(g_prof_target, &ct, &et, &kt, &ut)) {
                cpu = ((((uint64_t)kt.dwHighDateTime << 32) | kt.dwLowDateTime) +
                       (((uint64_t)ut.dwHighDateTime << 32) | ut.dwLowDateTime)) / 10000u;
            }
            uint64_t kicks = gs_get_kick_count();
            DWORD wall = GetTickCount();
            static uint32_t last_flips = 0;
            static double last_gs = 0, last_vu = 0, last_wk = 0;
            uint32_t flips = gs_get_flip_count();
            double gs_ms = 0, vu_ms = 0, wk_ms = gs_worker_cpu_ms();
            gs_async_cpu_ms(&gs_ms, &vu_ms);
            if (last_wall) {
                uint64_t dk = kicks - last_kicks;
                printf("[PERF] kicks=%llu wall=%lums cpu=%llums -> %.2f kicks/s, %.2f cpu-ms/kick\n",
                       (unsigned long long)dk, (unsigned long)(wall - last_wall),
                       (unsigned long long)(cpu - last_cpu),
                       dk * 1000.0 / (double)((wall - last_wall) ? (wall - last_wall) : 1),
                       dk ? (double)(cpu - last_cpu) / (double)dk : 0.0);
                printf("[PERF] game thread blocked on the GS worker: %llu ms in %llu waits\n",
                       (unsigned long long)((gs_wait - last_gs_wait) / 1000u), (unsigned long long)(gs_waits - last_gs_waits));
                uint32_t df = flips - last_flips;
                double n = df ? (double)df : 1.0;
                printf("[PERF] flips=%u (%.2f/s), cpu-ms/flip: game %.1f, VU1 %.1f, GS %.1f, raster workers %.1f\n",
                       df, df * 1000.0 / (double)((wall - last_wall) ? (wall - last_wall) : 1),
                       (double)(cpu - last_cpu) / n, (vu_ms - last_vu) / n, (gs_ms - last_gs) / n, (wk_ms - last_wk) / n);
                gs_async_pace_report();
                extern uint64_t moh_vblanks(uint64_t *dropped);
                static uint64_t last_vb, last_drop;
                uint64_t drop, vb = moh_vblanks(&drop);
                printf("[PERF] VBLANKs %.2f/s, dropped %llu\n", (double)(vb - last_vb) * 1000.0 / (double)((wall - last_wall) ? (wall - last_wall) : 1),
                       (unsigned long long)(drop - last_drop));
                last_vb = vb; last_drop = drop;
            }
            last_cpu = cpu; last_kicks = kicks; last_wall = wall; last_gs_wait = gs_wait; last_gs_waits = gs_waits;
            last_flips = flips; last_gs = gs_ms; last_vu = vu_ms; last_wk = wk_ms;
        } else if (strcmp(cmd, "peek") == 0) {
            /* peek <hex addr>: print one guest word (e.g. 4EDB10 = VBLANK count the frame
             * limiter at 0x0012ED38 waits on, 4EDB34 = VBLANKs per frame). */
            uint32_t a = (uint32_t)strtoul(arg, NULL, 16) & ~3u;
            const uint8_t *p = ee_ptr(ctx, a); /* RAM/scratchpad only: no MMIO from this thread */
            uint32_t v = 0;
            if (p) memcpy(&v, p, 4);
            if (p) printf("[PEEK] %08X = %08X (%u)\n", a, v, v);
            else printf("[PEEK] %08X unmapped (not RAM/scratchpad)\n", a);
        } else if (strcmp(cmd, "peekf") == 0) {
            /* peekf <hex addr> [n]: print n guest floats (default 4) */
            uint32_t a = (uint32_t)strtoul(arg, NULL, 16) & ~3u;
            int cnt = n >= 3 ? hold : 4;
            printf("[PEEKF] %08X:", a);
            for (int i = 0; i < cnt; i++) {
                const uint8_t *p = ee_ptr(ctx, a + 4u * (uint32_t)i);
                float v = 0;
                if (p) memcpy(&v, p, 4);
                printf(" %g", v);
            }
            printf("\n");
        } else if (strcmp(cmd, "poke") == 0) {
            unsigned a = 0, v = 0;
            uint8_t *p = NULL;
            if (sscanf(line, "%*s %x %x", &a, &v) == 2) p = ee_ptr(ctx, a & ~3u);
            if (p) memcpy(p, &v, 4);
            printf("[POKE] %08X = %08X%s\n", a, v, p ? "" : " (failed)");
        } else if (strcmp(cmd, "vurecord") == 0) {
            extern int g_vu_record; /* gs/vu1.c, output file from MOH_VU_RECORD */
            g_vu_record = atoi(arg);
        } else if (strcmp(cmd, "gsrecord") == 0) { /* gsrecord <file> [flips]: log for tools/gsreplay.c */
            gs_record_request(arg, n >= 3 ? hold : 10);
        } else if (strcmp(cmd, "raster") == 0) {
            gs_set_raster(atoi(arg));
        } else if (strcmp(cmd, "prof") == 0) {
            prof_command(arg, line);
        } else if (moh_input_script(ctx, line)) { /* key, wheel, motion, focuslost, player */
        } else if (strcmp(cmd, "exit") == 0) {
            break;
        }
    }
    fclose(f);
    fflush(stdout);
    ExitProcess(0);
    return 0;
}

static DWORD WINAPI gui_test_yes_thread(LPVOID param) {
    (void)param;
    if (g_test_campaign) {
        Sleep(20000);
        const struct { const char *name; uint16_t btn; int wait_ms; } seq[] = {
            { "1: MC -> Yes (CIRCLE)",            1u << 13, 2500 },
            { "2: Title -> Profile (CROSS)",      1u << 14, 2500 },
            { "3: Profile -> New (CROSS)",        1u << 14, 2000 },
            { "4: Name -> OK (CROSS)",            1u << 14, 2500 },
            { "5: Save? -> No (CIRCLE)",          1u << 13, 2500 },
            { "6: Sure? -> Yes (CIRCLE)",         1u << 13, 3000 },
            { "7: MainMenu -> Campaign (CROSS)",  1u << 14, 2500 },
            { "8: Campaign -> New (CROSS)",       1u << 14, 2500 },
            { "9: Difficulty -> Start (CROSS)",   1u << 14, 4000 },
            { "10: Extra Confirm (CROSS)",        1u << 14, 5000 },
        };
        for (int s = 0; s < (int)(sizeof(seq)/sizeof(seq[0])); s++) {
            uint32_t ui_st = (g_crash_ctx && g_crash_ctx->ram) ? ee_rd32(g_crash_ctx, 0x004F0654u) : 0;
            printf("[TEST-CAMP] %s (ui_state=%u)\n", seq[s].name, ui_st);
            fflush(stdout);
            g_moh_fps_input.pad_buttons |= seq[s].btn;
            Sleep(250);
            g_moh_fps_input.pad_buttons &= ~seq[s].btn;
            Sleep(seq[s].wait_ms);
        }
        printf("[TEST-CAMP] Completed sequence without crash!\n");
        fflush(stdout);
        ExitProcess(0);
    }
    Sleep(16000);
    printf("[TEST-INPUT] Pressing ENTER on Memory Card dialogue...\n");
    g_moh_fps_input.pad_buttons |= (1u << 3);
    Sleep(300);
    g_moh_fps_input.pad_buttons &= ~(1u << 3);
    Sleep(3500);
    printf("[TEST-INPUT] Pressing ENTER on Title Screen...\n");
    g_moh_fps_input.pad_buttons |= (1u << 3);
    Sleep(300);
    g_moh_fps_input.pad_buttons &= ~(1u << 3);
    return 0;
}

static DWORD WINAPI game_thread_proc(LPVOID param) {
    EEContext *ctx = (EEContext *)param;
    ee_fpu_set_host_mode();
    printf("[BOOT] Game thread jumping to moh_entry (0x0010A008)...\n");
    fflush(stdout);
    moh_entry(ctx);
    printf("[BOOT] moh_entry returned cleanly.\n");
    return 0;
}

static int load_elf_segments(const char *elf_path, uint8_t *ram) {
    FILE *f = fopen(elf_path, "rb");
    if (!f) {
        fprintf(stderr, "[BOOT] ERROR: cannot open %s\n", elf_path);
        return -1;
    }
    uint8_t ehdr[52];
    if (fread(ehdr, 1, sizeof(ehdr), f) != sizeof(ehdr) || memcmp(ehdr, "\x7f""ELF", 4) != 0) {
        fprintf(stderr, "[BOOT] ERROR: invalid ELF header\n");
        fclose(f);
        return -1;
    }
    uint32_t phoff = *(uint32_t *)(ehdr + 28);
    uint16_t phentsize = *(uint16_t *)(ehdr + 42);
    uint16_t phnum = *(uint16_t *)(ehdr + 44);

    for (uint16_t i = 0; i < phnum; i++) {
        uint8_t ph[32];
        fseek(f, (long)(phoff + i * phentsize), SEEK_SET);
        if (fread(ph, 1, 32, f) != 32) continue;
        uint32_t p_type   = *(uint32_t *)(ph + 0);
        uint32_t p_offset = *(uint32_t *)(ph + 4);
        uint32_t p_vaddr  = *(uint32_t *)(ph + 8);
        uint32_t p_filesz = *(uint32_t *)(ph + 16);
        uint32_t p_memsz  = *(uint32_t *)(ph + 20);
        if (p_type != 1) continue; /* PT_LOAD */

        uint32_t phys = p_vaddr & 0x1FFFFFFFu;
        if (phys + p_memsz > EE_RAM_SIZE) {
            fprintf(stderr, "[BOOT] ERROR: segment 0x%08X + 0x%08X exceeds 32MB EE RAM\n", phys, p_memsz);
            fclose(f);
            return -1;
        }
        memset(ram + phys, 0, p_memsz);
        fseek(f, (long)p_offset, SEEK_SET);
        if (fread(ram + phys, 1, p_filesz, f) != p_filesz) {
            fprintf(stderr, "[BOOT] ERROR: short read on segment %u\n", i);
            fclose(f);
            return -1;
        }
        printf("[BOOT] Loaded PT_LOAD[%u]: vaddr=0x%08X filesz=0x%X memsz=0x%X\n",
               i, p_vaddr, p_filesz, p_memsz);
    }
    fclose(f);
    return 0;
}

static int file_exists(const char *p) {
    DWORD attr = GetFileAttributesA(p);
    return (attr != INVALID_FILE_ATTRIBUTES && !(attr & FILE_ATTRIBUTE_DIRECTORY));
}

static void resolve_default_paths(char *elf_out, size_t elf_sz, char *iso_out, size_t iso_sz) {
    char exe_dir[MAX_PATH] = {0};
    GetModuleFileNameA(NULL, exe_dir, MAX_PATH);
    char *slash = strrchr(exe_dir, '\\');
    if (!slash) slash = strrchr(exe_dir, '/');
    if (slash) *slash = '\0';

    const char *elf_cands[4];
    char e0[MAX_PATH], e1[MAX_PATH], e2[MAX_PATH];
    snprintf(e0, sizeof(e0), "%s\\extracted\\MOH5RDVD.ELF", exe_dir);
    snprintf(e1, sizeof(e1), "%s\\build\\extracted\\MOH5RDVD.ELF", exe_dir);
    snprintf(e2, sizeof(e2), "build/extracted/MOH5RDVD.ELF");
    elf_cands[0] = e0; elf_cands[1] = e1; elf_cands[2] = e2; elf_cands[3] = "extracted/MOH5RDVD.ELF";
    snprintf(elf_out, elf_sz, "%s", e0);
    for (int i = 0; i < 4; i++) {
        if (file_exists(elf_cands[i])) { snprintf(elf_out, elf_sz, "%s", elf_cands[i]); break; }
    }

    const char *iso_cands[5];
    char i0[MAX_PATH], i1[MAX_PATH], i2[MAX_PATH];
    snprintf(i0, sizeof(i0), "%s\\Medal of Honor - Vanguard (USA).iso", exe_dir);
    snprintf(i1, sizeof(i1), "%s\\..\\Medal of Honor - Vanguard (USA).iso", exe_dir);
    snprintf(i2, sizeof(i2), "%s\\..\\..\\Medal of Honor - Vanguard (USA).iso", exe_dir);
    iso_cands[0] = i0; iso_cands[1] = i1; iso_cands[2] = i2;
    iso_cands[3] = "../Medal of Honor - Vanguard (USA).iso";
    iso_cands[4] = "Medal of Honor - Vanguard (USA).iso";
    snprintf(iso_out, iso_sz, "%s", i2);
    for (int i = 0; i < 5; i++) {
        if (file_exists(iso_cands[i])) { snprintf(iso_out, iso_sz, "%s", iso_cands[i]); break; }
    }
}

/* A start error: on the console, and in a message box unless a script or a test runs the game. */
static void boot_message(const char *msg, const char *title) {
    const char *test = getenv("MOH_WINDOW_BACKGROUND");
    fprintf(stderr, "[BOOT] %s\n", msg);
    if (!g_script_path && !(test && *test == '1')) MessageBoxA(NULL, msg, title, MB_ICONERROR | MB_OK);
}

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IONBF, 0);
    setvbuf(stderr, NULL, _IONBF, 0);
    {
        char exe_dir[MAX_PATH] = {0};
        GetModuleFileNameA(NULL, exe_dir, MAX_PATH);
        char *slash = strrchr(exe_dir, '\\');
        if (!slash) slash = strrchr(exe_dir, '/');
        if (slash) *slash = '\0';
        snprintf(g_crash_log_path, sizeof(g_crash_log_path), "%s\\crash.log", exe_dir);
    }
    SetUnhandledExceptionFilter(moh_crash_handler);

    int headless = 0, windowed = 0;
    char default_elf[MAX_PATH], default_iso[MAX_PATH];
    resolve_default_paths(default_elf, sizeof(default_elf), default_iso, sizeof(default_iso));
    const char *elf_path = default_elf;
    const char *iso_path = default_iso;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--headless") == 0) headless = 1;
        else if (strcmp(argv[i], "--test-yes") == 0) g_test_yes = 1;
        else if (strcmp(argv[i], "--test-campaign") == 0) g_test_campaign = 1;
        else if (strcmp(argv[i], "--script") == 0 && i + 1 < argc) { g_script_path = argv[++i]; headless = 1; }
        else if (strcmp(argv[i], "--window") == 0) windowed = 1; /* with --script: keep the window */
        else if (strstr(argv[i], ".ELF") || strstr(argv[i], ".elf")) elf_path = argv[i];
        else if (strstr(argv[i], ".iso") || strstr(argv[i], ".ISO")) iso_path = argv[i];
    }

    if (windowed) headless = 0;
    gs_init();
    {
        extern void audio_set_device_default(int on);
        audio_set_device_default(!headless); /* hle/audio.c: speakers on for the window build */
    }
    if (!headless) {
        extern void moh_write_default_ini(void);
        moh_write_default_ini(); /* hle/first_run.c */
    }
    if (iso_mount(iso_path) != 0 && !headless) {
        char msg[512];
        snprintf(msg, sizeof(msg), "Gagal membuka ISO:\n%s\n\nPastikan file 'Medal of Honor - Vanguard (USA).iso' tersedia.", iso_path);
        boot_message(msg, "MOH Vanguard Recomp - ISO Error");
    }

    EEContext ctx;
    memset(&ctx, 0, sizeof(ctx));
    g_crash_ctx = &ctx;
    ee_window_init(); /* on failure the pointers stay NULL */
    ctx.ram = g_ee_ram;
    ctx.spr = g_ee_spr;
    if (!ctx.ram || !ctx.spr) {
        fprintf(stderr, "[BOOT] ERROR: out of memory allocating 32MB guest RAM\n");
        return 1;
    }

    if (load_elf_segments(elf_path, ctx.ram) != 0) {
        if (!headless) {
            char msg[512];
            snprintf(msg, sizeof(msg), "Gagal membuka ELF:\n%s\n\nJalankan 'python tools/extract_iso.py' terlebih dahulu.", elf_path);
            boot_message(msg, "MOH Vanguard Recomp - Boot Error");
        }
        return 1;
    }

    /* Initial stack pointer (SetupThread will finalize it) */
    ctx.r[29].u64[0] = EE_RAM_SIZE - 0x1000u; /* $sp */
    ctx.r[31].u64[0] = 0x00000000u;           /* $ra */

#ifdef MOH_HAS_WGPU_RENDER
    /* Headless runs use the software renderer unless MOH_RENDERER=hw asks for the GPU. */
    if (headless && getenv("MOH_RENDERER") && !strcmp(getenv("MOH_RENDERER"), "hw")) {
        if (moh_hw_init_offscreen()) gs_hw_enable(1);
        else printf("[BOOT] no usable GPU: software renderer\n");
    }
    if (!headless) {
        if (g_test_yes || g_test_campaign) {
            CreateThread(NULL, 0, gui_test_yes_thread, NULL, 0, NULL);
        }
        g_prof_target = CreateThread(NULL, 8 * 1024 * 1024, game_thread_proc, &ctx, 0, NULL); /* perf, prof */
        if (g_script_path) CreateThread(NULL, 0, script_driver, &ctx, 0, NULL);
        moh_render_run_window(gs_get_framebuffer, &g_moh_fps_input);
        /* Window closed. The game thread never returns, so end the process here, but let a memory
         * card save finish first. TerminateProcess instead of ExitProcess: the game, VU1, GS and
         * audio threads may hold CRT or heap locks that exit handlers would wait for. */
        for (int i = 0; i < 100 && hle_mc_busy(); i++) Sleep(50);
        printf("[EXIT] window closed\n");
        TerminateProcess(GetCurrentProcess(), 0);
    } else
#endif
    {
        (void)headless;
        DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &g_prof_target,
                        0, FALSE, DUPLICATE_SAME_ACCESS);
        CreateThread(NULL, 0, g_script_path ? script_driver : headless_watchdog, &ctx, 0, NULL);
        game_thread_proc(&ctx);
    }

    return 0;
}
