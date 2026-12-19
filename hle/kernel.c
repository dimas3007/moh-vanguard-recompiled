#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <mmsystem.h>
#include "ee_ctx.h"
#include "ee_mem.h"
#include "recomp_decls.h"

extern void moh_write_crash_log(const char *reason, uint32_t pc, uint32_t code, void *rip, uint64_t fault_va);

#define MAX_EE_THREADS 64
#define MAX_EE_SEMAS   256

enum {
    TH_FREE = 0,
    TH_DORMANT,
    TH_READY,
    TH_WAIT_SEMA,
    TH_SLEEP
};

typedef struct {
    int       state;
    int       tid;
    int       prio;
    uint32_t  entry_pc;
    uint32_t  stack_top;
    uint32_t  gp;
    int       wait_sema;
    int       wakeup_cnt;
    uint64_t  alarm_wake_ms;
    LPVOID    fiber;
    EEContext ctx; /* per-thread registers; shares ram/spr with main ctx */
} MohThread;

typedef struct {
    int in_use;
    int count;
    int max_count;
} MohSema;

static MohThread g_threads[MAX_EE_THREADS];
static MohSema   g_semas[MAX_EE_SEMAS];
static int       g_cur_tid = 1;
static int       g_t1_thread_started = 0;
static EEContext *g_main_ctx = NULL;

static void moh_schedule(EEContext *cur_ctx);
void moh_fire_intc(EEContext *ctx, uint32_t cause);

/* Alarms fire only from moh_idle_pump (no thread runnable). A short alarm armed just before
 * SleepThread must find its thread asleep, as on hardware; firing it at the next syscall makes
 * the handler see its target as the running thread and the wakeup is lost.
 * SetAlarm: the handler runs in interrupt context after `time` HBLANKs (15734 Hz) as
 * handler(alarm_id, time, common). Sony's DelayThread and EA Sound's timer both rely on it:
 * the handler calls iSignalSema/iWakeupThread and often re-arms with iSetAlarm. */
#define MAX_EE_ALARMS 64
typedef struct { int active; LONGLONG due; uint32_t handler; uint32_t common; uint32_t time; } MohAlarm;
static MohAlarm g_alarms[MAX_EE_ALARMS];
static LARGE_INTEGER g_alarm_freq;

static int moh_set_alarm(uint32_t time_hblank, uint32_t handler, uint32_t common) {
    LARGE_INTEGER now;
    if (g_alarm_freq.QuadPart == 0) QueryPerformanceFrequency(&g_alarm_freq);
    QueryPerformanceCounter(&now);
    for (int i = 0; i < MAX_EE_ALARMS; i++) {
        if (!g_alarms[i].active) {
            g_alarms[i].active  = 1;
            g_alarms[i].due     = now.QuadPart + (LONGLONG)((double)time_hblank * (double)g_alarm_freq.QuadPart / 15734.26);
            g_alarms[i].handler = handler;
            g_alarms[i].common  = common;
            g_alarms[i].time    = time_hblank & 0xFFFFu;
            return i;
        }
    }
    return -1;
}

static int g_in_idle = 0; /* interrupts delivered while no thread runs: iGetThreadId() == 0 */
static int g_in_alarm = 0;
void moh_fire_alarms(EEContext *ctx) {
    if (g_in_alarm || ctx->in_intc || g_alarm_freq.QuadPart == 0) return;
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    for (int i = 0; i < MAX_EE_ALARMS; i++) {
        if (!g_alarms[i].active || now.QuadPart < g_alarms[i].due) continue;
        g_alarms[i].active = 0; /* one-shot; the handler re-arms if it wants */
        if (getenv("MOH_TRACE_SEMA")) {
            static int fire_logs = 0;
            if (fire_logs++ < 10) printf("[ALARM] fire id=%d handler=0x%08X common=0x%08X tid=%d idle=%d\n",
                                         i, g_alarms[i].handler, g_alarms[i].common, g_cur_tid, g_in_idle);
        }
        if (!g_alarms[i].handler) continue;
        g_in_alarm = 1;
        ctx->in_intc = 1;
        EECpuSave sv;
        EE_CPU_SAVE(ctx, sv);
        ctx->r[4].u64[0] = (uint64_t)i;
        ctx->r[5].u64[0] = g_alarms[i].time;
        ctx->r[6].u64[0] = g_alarms[i].common;
        ctx->r[31].u64[0] = 0;
        moh_dispatch(ctx, g_alarms[i].handler);
        EE_CPU_RESTORE(ctx, sv);
        ctx->in_intc = 0;
        g_in_alarm = 0;
    }
}

/* Idle-time interrupt pump. When every EE thread is blocked, real hardware keeps delivering
 * VBLANK (59.94 Hz) and Timer 1 interrupts, whose handlers signal semaphores and wake threads.
 * Run them here, on the game thread, so blocked threads wake for the right reason. */
static void moh_deliver_interrupts(EEContext *ctx, int idle) {
    static LARGE_INTEGER freq, next_vb, next_t1;
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    if (freq.QuadPart == 0) {
        QueryPerformanceFrequency(&freq);
        next_vb.QuadPart = now.QuadPart;
        next_t1.QuadPart = now.QuadPart;
    }
    g_in_idle = idle;
    if (now.QuadPart >= next_vb.QuadPart) {
        /* Advance from the due time, not from now: a late delivery (long GS raster or DMA
         * without a back-edge poll) must not stretch the period, or the game's VBLANK-counted
         * frame limiter (2 VBLANKs per menu frame) waits longer than 1/30 s. Missed periods are
         * caught up one per poll, at most 4; a longer stall resynchronizes. */
        LONGLONG vb_period = freq.QuadPart * 1001 / 60000;
        next_vb.QuadPart += vb_period;
        if (now.QuadPart - next_vb.QuadPart > 4 * vb_period) next_vb.QuadPart = now.QuadPart + vb_period;
        moh_fire_intc(ctx, 2u); /* VBLANK_START */
        moh_fire_intc(ctx, 3u); /* VBLANK_END */
    }
    if (idle) moh_fire_alarms(ctx);
    {
        extern void hle_sif_pump_iop(EEContext *ctx);
        hle_sif_pump_iop(ctx);
    }
    if (now.QuadPart >= next_t1.QuadPart) {
        next_t1.QuadPart = now.QuadPart + freq.QuadPart / 100;
        moh_fire_intc(ctx, 10u); /* Timer 1 */
    }
    g_in_idle = 0;
}

static void moh_idle_pump(EEContext *ctx) { moh_deliver_interrupts(ctx, 1); }

volatile int g_moh_irq_pending = 0;

static DWORD WINAPI moh_irq_timer_thread(LPVOID param) {
    (void)param;
    timeBeginPeriod(1);
    for (;;) {
        Sleep(1);
        g_moh_irq_pending = 1; /* only a flag: guest memory is touched by the game thread alone */
    }
    return 0;
}

/* Called from recompiled loop back-edges when the timer flag is set. Runs due interrupts on
 * the running thread, then preempts it if a handler readied a higher-priority thread (on the
 * PS2, lower number = higher priority). Alarms stay idle-only (see moh_fire_alarms). */
void moh_irq_poll(EEContext *ctx) {
    g_moh_irq_pending = 0;
    if (!g_main_ctx || ctx->in_intc || g_in_alarm || !g_moh_ei) return;
    moh_deliver_interrupts(ctx, 0);
    int cur_prio = g_threads[g_cur_tid].prio;
    for (int i = 1; i < MAX_EE_THREADS; i++) {
        if (i != g_cur_tid && g_threads[i].state == TH_READY && g_threads[i].fiber &&
            g_threads[i].prio < cur_prio) {
            moh_schedule(ctx);
            break;
        }
    }
}

static VOID WINAPI moh_fiber_entry(LPVOID param) {
    MohThread *t = (MohThread *)param;
    ee_fpu_set_host_mode();
    uint32_t a0 = t->ctx.r[4].u32[0];
    uint32_t tf = a0 ? ee_rd32(&t->ctx, a0 + 4) : 0;
    uint32_t ta = a0 ? ee_rd32(&t->ctx, a0 + 8) : 0;
    printf("[KERNEL] Fiber tid=%d entering 0x%08X (a0=0x%08X -> target=0x%08X arg=0x%08X)\n",
           t->tid, t->entry_pc, a0, tf, ta);
    moh_dispatch(&t->ctx, t->entry_pc);
    printf("[KERNEL] Fiber tid=%d returned from 0x%08X\n", t->tid, t->entry_pc);
    t->state = TH_DORMANT;
    moh_schedule(&t->ctx);
}

static void moh_schedule(EEContext *cur_ctx) {
    /* Sync current register bank back to g_threads[g_cur_tid] if it's main */
    if (g_cur_tid == 1 && cur_ctx == g_main_ctx) {
        g_threads[1].ctx = *g_main_ctx;
    }

    int best = -1;
    uint64_t idle_since = 0;
    for (;;) {
        uint64_t now = GetTickCount64();
        /* Wake up any sleeping thread whose alarm expired */
        for (int i = 1; i < MAX_EE_THREADS; i++) {
            if (g_threads[i].state == TH_SLEEP && g_threads[i].alarm_wake_ms > 0 && now >= g_threads[i].alarm_wake_ms) {
                g_threads[i].alarm_wake_ms = 0;
                g_threads[i].state = TH_READY;
            }
        }

        best = -1;
        int best_prio = 999999;
        /* Round-robin starting after g_cur_tid so equal-priority threads share CPU */
        for (int step = 1; step <= MAX_EE_THREADS; step++) {
            int i = ((g_cur_tid - 1 + step) % (MAX_EE_THREADS - 1)) + 1;
            if (g_threads[i].state == TH_READY && g_threads[i].fiber != NULL) {
                if (g_threads[i].prio < best_prio) {
                    best_prio = g_threads[i].prio;
                    best = i;
                }
            }
        }
        if (best >= 0) break;

        /* Nothing ready: deliver interrupts until a handler (or an alarm) wakes a thread. */
        if (!cur_ctx->stop_requested) {
            if (idle_since == 0) idle_since = now;
            if (now - idle_since < 2000u) {
                moh_idle_pump(cur_ctx);
                Sleep(1);
                continue;
            }
        }
        /* Deadlock guard: nothing woke any thread for 2 s -> resume the current one */
        {
            static int deadlock_warns = 0;
            if (deadlock_warns++ < 20) {
                printf("[KERNEL] idle deadlock guard: resuming tid=%d (state=%d sema=%d ra=0x%08X)\n",
                       g_cur_tid, g_threads[g_cur_tid].state, g_threads[g_cur_tid].wait_sema,
                       cur_ctx->r[31].u32[0]);
            }
        }
        if (g_threads[g_cur_tid].state == TH_WAIT_SEMA) {
            int sid = g_threads[g_cur_tid].wait_sema;
            if (sid > 0 && sid < MAX_EE_SEMAS && g_semas[sid].count > 0) g_semas[sid].count--;
            g_threads[g_cur_tid].wait_sema = 0;
        }
        g_threads[g_cur_tid].state = TH_READY;
        return;
    }
    if (best == g_cur_tid) {
        return;
    }
    int prev = g_cur_tid;
    g_cur_tid = best;
    /* Share global kernel state across fibers */
    g_threads[best].ctx.heap_end = g_threads[prev].ctx.heap_end;
    g_threads[best].ctx.gs_imr   = g_threads[prev].ctx.gs_imr;
    memcpy(g_threads[best].ctx.intc_handlers, g_threads[prev].ctx.intc_handlers, sizeof(g_threads[best].ctx.intc_handlers));
    memcpy(g_threads[best].ctx.dmac_handlers, g_threads[prev].ctx.dmac_handlers, sizeof(g_threads[best].ctx.dmac_handlers));

    SwitchToFiber(g_threads[best].fiber);

    /* Returned back to prev fiber */
    if (prev == 1 && cur_ctx == g_main_ctx) {
        *g_main_ctx = g_threads[1].ctx;
    }
}

extern void hle_pad_refresh(EEContext *ctx);

static DWORD WINAPI moh_t1_tick_thread(LPVOID param) {
    EEContext *ctx = (EEContext *)param;
    volatile LONG *t1_a = (volatile LONG *)(ctx->ram + 0x00510A14u);
    volatile LONG *t1_b = (volatile LONG *)(ctx->ram + 0x00510A18u);
    volatile LONG *vb_end = (volatile LONG *)(ctx->ram + 0x004EDB10u);
    while (!ctx->stop_requested) {
        Sleep(10);
        InterlockedIncrement(t1_a);
        InterlockedIncrement(t1_b);
        InterlockedIncrement(vb_end);
        uint32_t eagl_ctx = 0;
        memcpy(&eagl_ctx, ctx->ram + 0x0050E100u, 4);
        if (eagl_ctx >= 0x00100000u && eagl_ctx + 2208u < EE_RAM_SIZE) {
            volatile LONG *vb = (volatile LONG *)(ctx->ram + eagl_ctx + 2204u);
            InterlockedIncrement(vb);
        }
        hle_pad_refresh(ctx);
    }
    return 0;
}

void moh_dump_threads(void) {
    printf("[THREADS] cur_tid=%d\n", g_cur_tid);
    for (int i = 1; i < MAX_EE_THREADS; i++) {
        if (g_threads[i].state != TH_FREE) {
            printf("  tid=%d state=%d prio=%d entry=0x%08X ra=0x%08X sp=0x%08X wait_sema=%d\n",
                   i, g_threads[i].state, g_threads[i].prio, g_threads[i].entry_pc,
                   g_threads[i].ctx.r[31].u32[0], g_threads[i].ctx.r[29].u32[0],
                   g_threads[i].wait_sema);
        }
    }
    if (g_main_ctx) {
        uint32_t sp = g_main_ctx->r[29].u32[0];
        printf("  tid=1 stack RAs:");
        int found = 0;
        for (uint32_t off = 0; off < 512 && found < 12; off += 4) {
            uint32_t v = ee_rd32(g_main_ctx, sp + off);
            if (v >= 0x0010A000u && v < 0x004ED870u && (v & 3u) == 0) {
                printf(" 0x%08X", v);
                found++;
            }
        }
        printf("\n");
        printf("  pad0_dev(0x0064AA80)=%u pad0_state_byte(0x0064AA87)=%u pad0_type=%u dma_state=%u dma_req=%u\n",
               ee_rd32(g_main_ctx, 0x0064AA80u),
               ee_rd8(g_main_ctx, 0x0064AA87u), ee_rd8(g_main_ctx, 0x0064AA86u),
               ee_rd8(g_main_ctx, 0x0064AB80u + 112u), ee_rd8(g_main_ctx, 0x0064AB80u + 113u));
    }
}

void moh_signal_sema(EEContext *ctx, int sid) {
    (void)ctx;
    if (sid < 1 || sid >= MAX_EE_SEMAS || !g_semas[sid].in_use) return;
    int woke = 0;
    for (int i = 1; i < MAX_EE_THREADS; i++) {
        if (g_threads[i].state == TH_WAIT_SEMA && g_threads[i].wait_sema == sid) {
            g_threads[i].state = TH_READY;
            g_threads[i].wait_sema = 0;
            woke = 1;
            break;
        }
    }
    if (!woke && g_semas[sid].count < g_semas[sid].max_count) {
        g_semas[sid].count++;
    }
}

void moh_fire_intc(EEContext *ctx, uint32_t cause) {
    if (cause >= 32 || ctx->intc_handlers[cause] == 0 || ctx->in_intc) return;
    ctx->in_intc = 1;
    EECpuSave sv;
    EE_CPU_SAVE(ctx, sv);
    ctx->r[4].u64[0] = cause;
    moh_dispatch(ctx, ctx->intc_handlers[cause]);
    EE_CPU_RESTORE(ctx, sv);
    ctx->in_intc = 0;
}

void moh_fire_dmac(EEContext *ctx, uint32_t channel) {
    if (channel >= 16 || ctx->dmac_handlers[channel] == 0) return;
    if (ctx->in_intc) {
        ctx->dmac_pending |= (1u << channel);
        return;
    }
    ctx->in_intc = 1;
    uint32_t pending = (1u << channel);
    int guard = 0;
    while (pending && guard++ < 64) {
        for (uint32_t ch = 0; ch < 16; ch++) {
            if ((pending & (1u << ch)) && ctx->dmac_handlers[ch]) {
                pending &= ~(1u << ch);
                EECpuSave sv;
                EE_CPU_SAVE(ctx, sv);
                ctx->r[4].u64[0] = ch;
                moh_dispatch(ctx, ctx->dmac_handlers[ch]);
                EE_CPU_RESTORE(ctx, sv);
            }
        }
        pending |= ctx->dmac_pending;
        ctx->dmac_pending = 0;
    }
    ctx->in_intc = 0;
}

void moh_syscall(EEContext *ctx, uint32_t pc) {
    int32_t num = (int32_t)ctx->r[3].s32[0]; /* $v1 */
    uint32_t a0 = ctx->r[4].u32[0];
    uint32_t a1 = ctx->r[5].u32[0];
    uint32_t a2 = ctx->r[6].u32[0];
    uint32_t a3 = ctx->r[7].u32[0];
    (void)pc; (void)a3;
    ctx->syscall_count++;

    switch (num) {
        case 0x02: /* SetGsCrt(interlace, mode, ffmd) */
            printf("[GS] SetGsCrt(interlace=%u, mode=%u, ffmd=%u)\n", a0, a1, a2);
            ctx->r[2].s64[0] = 0;
            break;
        case 0x10: /* AddIntcHandler(cause, handler, next) */
            printf("[KERNEL] AddIntcHandler(cause=%u, handler=0x%08X, next=%d)\n", a0, a1, (int32_t)a2);
            if (a0 < 32) ctx->intc_handlers[a0] = a1;
            ctx->r[2].s64[0] = 1;
            break;
        case 0x12: /* AddDmacHandler(channel, handler, next) */
            printf("[KERNEL] AddDmacHandler(channel=%u, handler=0x%08X, next=%d)\n", a0, a1, (int32_t)a2);
            if (a0 < 16) ctx->dmac_handlers[a0] = a1;
            ctx->r[2].s64[0] = 1;
            break;
        case 0x14: /* _EnableIntc(cause) */
            printf("[KERNEL] _EnableIntc(cause=%u)\n", a0);
            if (a0 == 10 && !g_t1_thread_started) {
                g_t1_thread_started = 1;
                CreateThread(NULL, 0, moh_t1_tick_thread, ctx, 0, NULL);
            }
            ctx->r[2].s64[0] = 1;
            break;
        case 0xFC: /* SetAlarm(time_hblanks, handler, common) */
        case 0xFD:  /* iSetAlarm */
        case -0xFD:
            ctx->r[2].s64[0] = moh_set_alarm(a0, a1, a2);
            if (getenv("MOH_TRACE_SEMA")) {
                static int set_logs = 0;
                if (set_logs++ < 10) printf("[ALARM] set(%d) time=%u handler=0x%08X common=0x%08X -> %d in_intc=%d\n",
                                            num, a0, a1, a2, (int)ctx->r[2].s64[0], ctx->in_intc);
            }
            break;
        case 0xFE: /* ReleaseAlarm(id) */
        case 0xFF:  /* iReleaseAlarm */
        case -0xFF:
            if (a0 < MAX_EE_ALARMS) g_alarms[a0].active = 0;
            ctx->r[2].s64[0] = 0;
            break;
        case 0x3C: { /* SetupThread(gp, stack, stack_size, args, root_func) */
            g_main_ctx = ctx;
            memset(g_threads, 0, sizeof(g_threads));
            memset(g_semas, 0, sizeof(g_semas));
            g_threads[1].state = TH_READY;
            g_threads[1].tid   = 1;
            g_threads[1].prio  = 64;
            g_threads[1].fiber = ConvertThreadToFiber(NULL);
            g_threads[1].ctx   = *ctx;
            g_cur_tid = 1;
            {
                static int irq_timer_started = 0;
                if (!irq_timer_started) {
                    irq_timer_started = 1;
                    CreateThread(NULL, 0, moh_irq_timer_thread, NULL, 0, NULL);
                }
            }

            uint32_t stack = a1;
            uint32_t stack_size = a2;
            uint32_t sp = (stack == 0xFFFFFFFFu || stack == 0) ? (EE_RAM_SIZE - 0x1000u) : (stack + stack_size);
            ctx->r[2].s64[0] = (int64_t)(int32_t)sp;
            break;
        }
        case 0x3D: { /* SetupHeap */
            uint32_t heap_start = a0, heap_size = a1;
            ctx->heap_end = (heap_size == 0xFFFFFFFFu) ? (EE_RAM_SIZE - 0x200000u) : (heap_start + heap_size);
            ctx->r[2].s64[0] = (int64_t)(int32_t)ctx->heap_end;
            break;
        }
        case 0x3E: /* EndOfHeap */
            ctx->r[2].s64[0] = (int64_t)(int32_t)ctx->heap_end;
            break;
        case 0x20: { /* CreateThread(ee_thread_t *param) */
            uint32_t func  = a0 ? ee_rd32(ctx, a0 + 4) : 0;
            uint32_t stack = a0 ? ee_rd32(ctx, a0 + 8) : 0;
            uint32_t stksz = a0 ? ee_rd32(ctx, a0 + 12) : 0x4000u;
            uint32_t gp    = a0 ? ee_rd32(ctx, a0 + 16) : ctx->r[28].u32[0];
            int      prio  = a0 ? (int)ee_rd32(ctx, a0 + 20) : 64;
            int tid = -1;
            for (int i = 2; i < MAX_EE_THREADS; i++) {
                if (g_threads[i].state == TH_FREE) { tid = i; break; }
            }
            if (tid < 0) { ctx->r[2].s64[0] = -1; break; }
            MohThread *t = &g_threads[tid];
            memset(t, 0, sizeof(*t));
            t->state     = TH_DORMANT;
            t->tid       = tid;
            t->prio      = prio;
            t->entry_pc  = func;
            t->stack_top = (stack + stksz) & ~15u;
            t->gp        = gp;
            t->ctx       = *ctx;
            memset(t->ctx.r, 0, sizeof(t->ctx.r));
            t->ctx.r[28].u64[0] = gp;
            t->ctx.r[29].u64[0] = t->stack_top;
            t->fiber = CreateFiber(1024 * 1024, moh_fiber_entry, t);
            printf("[KERNEL] CreateThread(func=0x%08X, sp=0x%08X, prio=%d) -> tid=%d\n", func, t->stack_top, prio, tid);
            ctx->r[2].s64[0] = tid;
            break;
        }
        case 0x21: { /* DeleteThread */
            if (a0 >= 2 && a0 < MAX_EE_THREADS && g_threads[a0].state != TH_FREE) {
                if (g_threads[a0].fiber) DeleteFiber(g_threads[a0].fiber);
                g_threads[a0].state = TH_FREE;
                g_threads[a0].fiber = NULL;
            }
            ctx->r[2].s64[0] = 0;
            break;
        }
        case 0x22: { /* StartThread(tid, arg) */
            printf("[KERNEL] StartThread(tid=%u, arg=0x%08X)\n", a0, a1);
            if (a0 >= 2 && a0 < MAX_EE_THREADS && g_threads[a0].state == TH_DORMANT) {
                g_threads[a0].ctx.r[4].u64[0] = a1;
                g_threads[a0].state = TH_READY;
                ctx->r[2].s64[0] = 0;
                moh_schedule(ctx);
            } else {
                ctx->r[2].s64[0] = 0;
            }
            break;
        }
        case 0x29: /* ChangeThreadPriority(tid, prio) */
        case -0x2A: {
            int tid = (a0 == 0) ? g_cur_tid : (int)a0;
            int old_p = (tid >= 1 && tid < MAX_EE_THREADS) ? g_threads[tid].prio : 64;
            if (tid >= 1 && tid < MAX_EE_THREADS) g_threads[tid].prio = (int)a1;
            ctx->r[2].s64[0] = old_p;
            if (num > 0) moh_schedule(ctx);
            break;
        }
        case 0x2B: /* RotateThreadReadyQueue */
            ctx->r[2].s64[0] = 0;
            moh_schedule(ctx);
            break;
        case 0x2F: /* GetThreadId */
        case -0x2F:
            ctx->r[2].s64[0] = g_in_idle ? 0 : g_cur_tid;
            break;
        case 0x30: /* ReferThreadStatus(tid, ee_thread_status_t *info) */
        case -0x31: {
            int tid = (a0 == 0) ? g_cur_tid : (int)a0;
            if (a1 && tid >= 1 && tid < MAX_EE_THREADS) {
                ee_wr32(ctx, a1 + 0, (uint32_t)g_threads[tid].state);
                ee_wr32(ctx, a1 + 4, g_threads[tid].entry_pc);
                ee_wr32(ctx, a1 + 16, g_threads[tid].gp);
                ee_wr32(ctx, a1 + 20, (uint32_t)g_threads[tid].prio);
                ee_wr32(ctx, a1 + 24, (uint32_t)g_threads[tid].prio);
            }
            ctx->r[2].s64[0] = (tid >= 1 && tid < MAX_EE_THREADS) ? g_threads[tid].state : -1;
            break;
        }
        case 0x32: /* SleepThread */
            if (g_threads[g_cur_tid].wakeup_cnt > 0) {
                g_threads[g_cur_tid].wakeup_cnt--;
            } else {
                g_threads[g_cur_tid].state = TH_SLEEP;
                moh_schedule(ctx);
            }
            ctx->r[2].s64[0] = 0;
            break;
        case 0x33: /* WakeupThread */
        case -0x34: {
            if (a0 >= 1 && a0 < MAX_EE_THREADS) {
                if (g_threads[a0].state == TH_SLEEP) {
                    g_threads[a0].state = TH_READY;
                    if (num > 0) moh_schedule(ctx);
                } else {
                    g_threads[a0].wakeup_cnt++;
                }
            }
            ctx->r[2].s64[0] = 0;
            break;
        }
        case 0x40: { /* CreateSema(ee_sema_t *param): +0=count, +4=max, +8=init */
            int max_c  = a0 ? (int)ee_rd32(ctx, a0 + 4) : 1;
            int init_c = a0 ? (int)ee_rd32(ctx, a0 + 8) : 1;
            int sid = -1;
            for (int i = 1; i < MAX_EE_SEMAS; i++) {
                if (!g_semas[i].in_use) { sid = i; break; }
            }
            if (sid > 0) {
                g_semas[sid].in_use    = 1;
                g_semas[sid].count     = init_c;
                g_semas[sid].max_count = max_c > 0 ? max_c : 1;
            }
            ctx->r[2].s64[0] = sid;
            break;
        }
        case 0x41: /* DeleteSema */
        case 0x49:
            if (a0 >= 1 && a0 < MAX_EE_SEMAS) g_semas[a0].in_use = 0;
            ctx->r[2].s64[0] = 0;
            break;
        case 0x42: /* SignalSema */
        case -0x43: {
            if (getenv("MOH_TRACE_SEMA") && a0 < MAX_EE_SEMAS) {
                static int sig_logs[MAX_EE_SEMAS];
                if (sig_logs[a0]++ < 3)
                    printf("[SEMA] %sSignalSema(%u) tid=%d ra=0x%08X count=%d\n", num < 0 ? "i" : "",
                           a0, g_cur_tid, ctx->r[31].u32[0], g_semas[a0].count);
            }
            if (a0 >= 1 && a0 < MAX_EE_SEMAS && g_semas[a0].in_use) {
                int woke = 0;
                for (int i = 1; i < MAX_EE_THREADS; i++) {
                    if (g_threads[i].state == TH_WAIT_SEMA && g_threads[i].wait_sema == (int)a0) {
                        g_threads[i].state = TH_READY;
                        g_threads[i].wait_sema = 0;
                        woke = 1;
                        break;
                    }
                }
                if (!woke && g_semas[a0].count < g_semas[a0].max_count) {
                    g_semas[a0].count++;
                }
                if (woke && num > 0) moh_schedule(ctx);
            }
            ctx->r[2].s64[0] = (int64_t)(int32_t)a0;
            break;
        }
        case 0x44: { /* WaitSema */
            if (a0 >= 1 && a0 < MAX_EE_SEMAS && g_semas[a0].in_use) {
                if (g_semas[a0].count > 0) {
                    g_semas[a0].count--;
                } else {
                    /* Block. When no thread is ready, moh_schedule delivers interrupts until a
                     * handler signals this semaphore. Never fall through holding nothing: two
                     * threads inside one critical section corrupt the game's lists. */
                    g_threads[g_cur_tid].state = TH_WAIT_SEMA;
                    g_threads[g_cur_tid].wait_sema = (int)a0;
                    moh_schedule(ctx);
                }
            }
            ctx->r[2].s64[0] = (int64_t)(int32_t)a0;
            break;
        }
        case 0x45: /* PollSema */
        case -0x46:
            if (a0 >= 1 && a0 < MAX_EE_SEMAS && g_semas[a0].in_use && g_semas[a0].count > 0) {
                g_semas[a0].count--;
                ctx->r[2].s64[0] = (int64_t)(int32_t)a0;
            } else {
                ctx->r[2].s64[0] = -1;
            }
            break;
        case 0x47: /* ReferSemaStatus(sid, ee_sema_t *info) */
        case -0x48:
            if (a0 >= 1 && a0 < MAX_EE_SEMAS && g_semas[a0].in_use) {
                if (a1) {
                    ee_wr32(ctx, a1 + 0, (uint32_t)g_semas[a0].count);
                    ee_wr32(ctx, a1 + 4, (uint32_t)g_semas[a0].max_count);
                    ee_wr32(ctx, a1 + 8, (uint32_t)g_semas[a0].count);
                    ee_wr32(ctx, a1 + 12, 0u);
                }
                ctx->r[2].s64[0] = (int64_t)(int32_t)a0;
            } else {
                ctx->r[2].s64[0] = -1;
            }
            break;
        case 0x64: /* FlushCache */
            ctx->r[2].s64[0] = 0;
            break;
        case 0x70: /* GsGetIMR */
            ctx->r[2].u64[0] = ctx->gs_imr;
            break;
        case 0x71: /* GsPutIMR */
            ctx->r[2].s64[0] = (int64_t)ctx->gs_imr;
            ctx->gs_imr = ctx->r[4].u64[0];
            break;
        case 0x76: /* SifDmaStat */
        case -0x76:
            ctx->r[2].s64[0] = -1;
            break;
        case 0x77: /* SifSetDma */
        case -0x77:
            ctx->r[2].s64[0] = 1;
            break;
        case 0x79: { /* SifSetReg */
            ctx->sif_regs[a0 & 0x1Fu] = a1;
            ctx->r[2].s64[0] = 1;
            break;
        }
        case 0x7A: { /* SifGetReg */
            uint32_t val = ctx->sif_regs[a0 & 0x1Fu];
            if (a0 == 0x80000000u || a0 == 0x80000003u || a0 == 0x80000004u || a0 == 4u) {
                val |= 0x60000u;
            }
            ctx->r[2].s64[0] = (int64_t)(int32_t)val;
            break;
        }
        case 0x7C: { /* Deci2Call(req, param) */
            if (a0 == 16 && a1) {
                uint32_t p0 = ee_rd32(ctx, a1);
                if (p0 && ee_ptr(ctx, p0)) {
                    printf("[PS2-LOG] %.*s", 256, (const char *)ee_ptr(ctx, p0));
                }
                ctx->r[2].s64[0] = 0;
            } else {
                ctx->r[2].s64[0] = -1;
            }
            break;
        }
        case 0x7F: /* GetMemorySize */
            ctx->r[2].s64[0] = (int64_t)EE_RAM_SIZE;
            break;
        case 0x04: /* Exit */
            moh_write_crash_log("SYSCALL_EXIT", ctx->r[31].u32[0], a0, NULL, 0);
            exit(0);
        case 0x23: /* ExitThread */
        case 0x24: /* ExitDeleteThread */
            if (g_cur_tid == 1) {
                moh_write_crash_log("SYSCALL_EXIT_MAIN_THREAD", ctx->r[31].u32[0], 0, NULL, 0);
                exit(0);
            }
            g_threads[g_cur_tid].state = TH_DORMANT;
            moh_schedule(ctx);
            break;
        default:
            ctx->r[2].s64[0] = 0;
            break;
    }
}

void moh_break(EEContext *ctx, uint32_t pc, uint32_t code) {
    (void)ctx;
    moh_write_crash_log("PS2_BREAK", pc, code, NULL, 0);
    moh_dump_threads();
    exit(3);
}

void hle_InitSys(EEContext *ctx) {
    (void)ctx;
    printf("[HLE] _InitSys (0x004A0208) bypassed (native PC kernel HLE active)\n");
}

/* setjmp/longjmp bridge (see tools/recomp.py SETJMP_FUNCS). Each recompiled `jal setjmp` site
 * takes a host setjmp in its own C frame and registers it here under the guest
 * jmp_buf address; hle_longjmp restores the guest registers as the libc longjmp at 0x00472AAC
 * does, then jumps back to that host frame. */
#define MAX_SETJMP 64
static struct { uint32_t guest_buf; void *host_jb; void *fiber; } g_setjmp[MAX_SETJMP];
static int g_setjmp_next = 0;

void moh_setjmp_register(EEContext *ctx, uint32_t guest_buf, void *host_jb) {
    (void)ctx;
    void *fiber = GetCurrentFiber();
    for (int i = 0; i < MAX_SETJMP; i++) {
        if (g_setjmp[i].guest_buf == guest_buf && g_setjmp[i].fiber == fiber) {
            g_setjmp[i].host_jb = host_jb;
            return;
        }
    }
    g_setjmp[g_setjmp_next].guest_buf = guest_buf;
    g_setjmp[g_setjmp_next].host_jb = host_jb;
    g_setjmp[g_setjmp_next].fiber = fiber;
    g_setjmp_next = (g_setjmp_next + 1) % MAX_SETJMP;
}

void hle_longjmp(EEContext *ctx) {
    uint32_t buf = ctx->r[4].u32[0];
    int32_t val = ctx->r[5].s32[0];
    void *jb = NULL;
    void *fiber = GetCurrentFiber();
    for (int i = 0; i < MAX_SETJMP; i++)
        if (g_setjmp[i].guest_buf == buf && g_setjmp[i].fiber == fiber) { jb = g_setjmp[i].host_jb; break; }
    static int logs = 0;
    if (logs++ < 32) {
        /* Lua 5.0.1 luaD_rawrunprotected keeps its lua_State* 0x200 bytes above the lua_longjmp
         * (buf = &lj.b = lj + 16), so L = [buf + 0x1F0]. The error object is L->top[-1]
         * (TObject = {int tt; Value v}, 8 bytes; tt 4 = string, chars at TString + 16). */
        char msg[160] = "?";
        uint32_t L = ee_rd32(ctx, buf + 0x1F0u);
        if (L >= 0x00100000u && L < 0x02000000u) {
            uint32_t top = ee_rd32(ctx, L + 8u);
            if (top >= 0x00100008u && top < 0x02000000u && ee_rd32(ctx, top - 8u) == 4u) {
                uint32_t ts = ee_rd32(ctx, top - 4u);
                if (ts >= 0x00100000u && ts < 0x02000000u) {
                    int n = 0;
                    for (; n < (int)sizeof(msg) - 1; n++) {
                        char c = (char)ee_rd8(ctx, ts + 16u + (uint32_t)n);
                        if (!c) break;
                        msg[n] = (c >= 32 && c < 127) ? c : '.';
                    }
                    msg[n] = 0;
                }
            }
        }
        printf("[KERNEL] longjmp(buf=0x%08X, val=%d) ra=0x%08X -> %s; Lua error: %s\n", buf, val,
               ctx->r[31].u32[0], jb ? "host frame" : "NO SETJMP FRAME", msg);
    }
    /* Same layout as the guest setjmp at 0x00472A44: sq s0-s7 at 0x00..0x70, sq fp at 0x80,
     * swc1 f20-f31 at 0x90..0xBC, sq sp at 0xC0, sq ra at 0xD0. */
    for (int i = 0; i < 8; i++) ee_lq(ctx, 16 + i, buf + (uint32_t)i * 16u);
    ee_lq(ctx, 30, buf + 0x80u);
    for (int i = 0; i < 12; i++) ctx->f[20 + i].u = ee_rd32(ctx, buf + 0x90u + (uint32_t)i * 4u);
    ee_lq(ctx, 29, buf + 0xC0u);
    ee_lq(ctx, 31, buf + 0xD0u);
    ctx->r[2].s64[0] = val ? val : 1;
    if (jb) longjmp(*(jmp_buf *)jb, 1);
}
