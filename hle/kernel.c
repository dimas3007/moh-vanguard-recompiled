#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <mmsystem.h>
#include <immintrin.h>
#include "ee_ctx.h"
#include "ee_mem.h"
#include "recomp_decls.h"
#include "moh_clock.h"
#include "moh_config.h"
#include "gs.h"

extern void moh_write_crash_log(const char *reason, uint32_t pc, uint32_t code, void *rip, uint64_t fault_va);

/* EE kernel HLE: threads, semaphores, alarms, INTC/DMAC handlers.
 *
 * Scheduling follows the EE kernel: strict priority (lower number = higher priority), no time
 * slicing. Threads of equal priority form a FIFO ready queue; the running thread stays at its
 * head until it blocks, yields (RotateThreadReadyQueue) or changes priority. A thread that
 * becomes ready goes to the tail of its queue and preempts the running thread only if its
 * priority is strictly higher. Each queue position is a sequence number (rq_seq).
 * Every EE thread runs on its own Windows fiber; tid 1 is the boot thread. */

#define MAX_EE_THREADS 64
#define MAX_EE_SEMAS   256

enum {
    TH_FREE = 0,
    TH_DORMANT,
    TH_READY,     /* ready or running */
    TH_WAIT_SEMA,
    TH_SLEEP
};

/* ee_thread_status_t.status values (ps2sdk kernel.h) */
#define THS_RUN         0x01
#define THS_READY       0x02
#define THS_WAIT        0x04
#define THS_SUSPEND     0x08
#define THS_WAITSUSPEND 0x0C
#define THS_DORMANT     0x10

#define KE_ERROR       (-1)
#define WAIT_RELEASED  (-1) /* WaitSema/SleepThread result after ReleaseWaitThread or DeleteSema */

typedef struct {
    int       state;
    int       tid;
    int       prio;
    int       init_prio;
    uint32_t  entry_pc;
    uint32_t  stack;
    uint32_t  stack_size;
    uint32_t  stack_top;
    uint32_t  gp;
    uint32_t  attr;
    uint32_t  option;
    int       wait_sema;
    int       wakeup_cnt;
    int       suspended;
    int       wait_ret;    /* syscall result when a wait ends */
    int       ei;          /* COP0 Status.EIE, saved per thread */
    int       fiber_used;  /* the fiber has run guest code: StartThread needs a fresh one */
    uint64_t  rq_seq;      /* position in its priority's ready queue */
    uint64_t  wait_seq;    /* position in the semaphore's FIFO wait queue */
    LPVOID    fiber;
    EEContext ctx; /* per-thread registers; shares ram/spr with main ctx */
} MohThread;

typedef struct {
    int in_use;
    int count;
    int max_count;
    int init_count;
    uint32_t attr;
    uint32_t option;
} MohSema;

static MohThread g_threads[MAX_EE_THREADS];
static MohSema   g_semas[MAX_EE_SEMAS];
static int       g_cur_tid = 1;
static EEContext *g_main_ctx = NULL;
static uint64_t  g_seq = 0;
/* Fibers of threads that deleted themselves (ExitDeleteThread). A fiber cannot delete itself;
 * they are freed from another fiber. */
static LPVOID    g_zombie_fibers[MAX_EE_THREADS];

static void moh_schedule(EEContext *cur_ctx);
void moh_fire_intc(EEContext *ctx, uint32_t cause);

static int valid_tid(int tid) { return tid >= 1 && tid < MAX_EE_THREADS && g_threads[tid].state != TH_FREE; }
static int valid_sid(int sid) { return sid >= 1 && sid < MAX_EE_SEMAS && g_semas[sid].in_use; }

static void th_make_ready(MohThread *t) {
    t->state = TH_READY;
    t->wait_sema = 0;
    t->rq_seq = ++g_seq;
}

/* Highest-priority runnable thread; FIFO among equal priorities. */
static int moh_pick_next(void) {
    int best = -1;
    for (int i = 1; i < MAX_EE_THREADS; i++) {
        MohThread *t = &g_threads[i];
        if (t->state != TH_READY || t->suspended || !t->fiber) continue;
        if (best < 0 || t->prio < g_threads[best].prio ||
            (t->prio == g_threads[best].prio && t->rq_seq < g_threads[best].rq_seq)) best = i;
    }
    return best;
}

/* After a thread became ready (or a priority changed): switch if the running thread is no
 * longer the one the kernel would pick. Never inside an interrupt handler: the switch happens
 * when the handler returns (moh_irq_poll). */
static void moh_maybe_preempt(EEContext *ctx) {
    if (ctx->in_intc) return;
    int next = moh_pick_next();
    if (next >= 0 && next != g_cur_tid) moh_schedule(ctx);
}

static void moh_reap_zombies(void) {
    LPVOID cur = GetCurrentFiber();
    for (int i = 0; i < MAX_EE_THREADS; i++) {
        if (g_zombie_fibers[i] && g_zombie_fibers[i] != cur) {
            DeleteFiber(g_zombie_fibers[i]);
            g_zombie_fibers[i] = NULL;
        }
    }
}

static void moh_add_zombie(LPVOID f) {
    for (int i = 0; i < MAX_EE_THREADS; i++) {
        if (!g_zombie_fibers[i]) { g_zombie_fibers[i] = f; return; }
    }
}

/* ---- Interrupt handlers (INTC causes 0..31, DMAC channels 0..15) ----
 * AddIntcHandler(cause, handler, next, arg): next == 0 inserts at the head, -1 at the tail; the
 * syscall returns a handler id for RemoveIntcHandler. Handlers run as handler(cause, arg, epc)
 * in list order; a negative return value stops the chain. Delivery requires the cause (or
 * channel) to be enabled with _EnableIntc / _EnableDmac. */
#define MAX_IRQ_HANDLERS 8
typedef struct { uint32_t func, arg; int id, enabled; } MohIrqHandler;
typedef struct { MohIrqHandler h[MAX_IRQ_HANDLERS]; int n, next_id; } MohIrqChain;
static MohIrqChain g_intc_chain[32];
static MohIrqChain g_dmac_chain[16];
static uint32_t g_intc_mask = 0;
static uint32_t g_dmac_mask = 0;
static uint64_t g_intc_fired[32];
static uint64_t g_pump_vblanks = 0;

static int irq_add(MohIrqChain *c, uint32_t func, int next, uint32_t arg) {
    if (c->n >= MAX_IRQ_HANDLERS) return KE_ERROR;
    MohIrqHandler nh = { func, arg, ++c->next_id, 1 };
    if (next == 0) {
        memmove(&c->h[1], &c->h[0], (size_t)c->n * sizeof(MohIrqHandler));
        c->h[0] = nh;
    } else {
        c->h[c->n] = nh;
    }
    c->n++;
    return nh.id;
}

static int irq_remove(MohIrqChain *c, int id) {
    for (int i = 0; i < c->n; i++) {
        if (c->h[i].id == id) {
            memmove(&c->h[i], &c->h[i + 1], (size_t)(c->n - i - 1) * sizeof(MohIrqHandler));
            c->n--;
            return 0;
        }
    }
    return KE_ERROR;
}

static int irq_set_enabled(MohIrqChain *c, int id, int en) {
    for (int i = 0; i < c->n; i++) {
        if (c->h[i].id == id) { c->h[i].enabled = en; return 0; }
    }
    return KE_ERROR;
}

/* Runs a chain on the current thread's register file; caller sets ctx->in_intc. */
static void irq_run_chain(EEContext *ctx, MohIrqChain *c, uint32_t cause) {
    for (int i = 0; i < c->n; i++) {
        if (!c->h[i].enabled || !c->h[i].func) continue;
        EECpuSave sv;
        EE_CPU_SAVE(ctx, sv);
        ctx->r[4].u64[0] = cause;
        ctx->r[5].u64[0] = c->h[i].arg;
        ctx->r[6].u64[0] = 0; /* epc */
        ctx->r[31].u64[0] = 0;
        moh_dispatch(ctx, c->h[i].func);
        int32_t ret = ctx->r[2].s32[0];
        EE_CPU_RESTORE(ctx, sv);
        if (ret < 0) break;
    }
}

/* Alarms fire from the interrupt pump (idle loop and moh_irq_poll). An alarm that expires
 * before its thread reached SleepThread is not lost: iWakeupThread on a thread that is not
 * asleep increments its wakeup count, and SleepThread consumes it.
 * SetAlarm: the handler runs in interrupt context after `time` HBLANKs (15734 Hz) as
 * handler(alarm_id, time, common). Sony's DelayThread and EA Sound's timer both rely on it:
 * the handler calls iSignalSema/iWakeupThread and often re-arms with iSetAlarm. */
#define MAX_EE_ALARMS 64
typedef struct { int active; LONGLONG due; uint32_t handler; uint32_t common; uint32_t time; } MohAlarm;
static MohAlarm g_alarms[MAX_EE_ALARMS];
static LARGE_INTEGER g_alarm_freq;

static int moh_set_alarm(uint32_t time_hblank, uint32_t handler, uint32_t common) {
    LARGE_INTEGER now;
    g_alarm_freq.QuadPart = moh_clock_freq();
    now.QuadPart = moh_clock_now();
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
    return KE_ERROR;
}

/* MOH_TRACE_SEMA=1 logs the first alarm/semaphore events (getenv is too slow per syscall). */
static int trace_sema(void) {
    static int on = -1;
    if (on < 0) on = getenv("MOH_TRACE_SEMA") ? 1 : 0;
    return on;
}

static int g_in_idle = 0; /* interrupts delivered while no thread runs: iGetThreadId() == 0 */
static int g_in_alarm = 0;
void moh_fire_alarms(EEContext *ctx) {
    if (g_in_alarm || ctx->in_intc || g_alarm_freq.QuadPart == 0) return;
    LARGE_INTEGER now;
    now.QuadPart = moh_clock_now();
    for (int i = 0; i < MAX_EE_ALARMS; i++) {
        if (!g_alarms[i].active || now.QuadPart < g_alarms[i].due) continue;
        g_alarms[i].active = 0; /* one-shot; the handler re-arms if it wants */
        if (trace_sema()) {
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

extern void hle_pad_refresh(EEContext *ctx);

/* Interrupt pump, run on the game thread: from the idle loop (every EE thread blocked) and
 * from moh_irq_poll (loop back-edges of the running thread, 1 ms host timer). Delivers VBLANK
 * start/end at 59.94 Hz, Timer 1 at 100 Hz, due alarms and the IOP's SIF command stream, and
 * refreshes the pad DMA buffers once per VBLANK as PADMAN does. */
static LARGE_INTEGER g_qpf, g_next_vb, g_next_t1;

static void moh_hw_timebase(LARGE_INTEGER *now) {
    now->QuadPart = moh_clock_now();
    if (g_qpf.QuadPart == 0) {
        g_qpf.QuadPart = moh_clock_freq();
        g_next_vb.QuadPart = now->QuadPart;
        g_next_t1.QuadPart = now->QuadPart;
    }
}

/* VBLANK start/end if one is due (59.94 Hz of wall time). */
/* Missed periods are caught up (delivered back to back) after a host stall of up to this many
 * periods; a longer stall drops the backlog. The game measures time in VBLANKs (the frame
 * limiter at 0x0012ED38 returns the VBLANKs elapsed since the last frame as the frame's time
 * step), so dropped VBLANKs slow the game clock down against the wall clock. Stalls of a few
 * hundred ms happen on heavy frames and memory card saves (pump_vb fell to 150..450 per 10 s
 * on the profile save screen with the old 8-period limit). */
#define MOH_VB_CATCHUP_PERIODS 60
static uint64_t g_vb_dropped = 0; /* periods skipped after long stalls */

static LONGLONG g_vb_delivered_at = 0;   /* when the last VBLANK start interrupt was delivered */

/* CSR.VSINT / CSR.FIELD clock: number of vertical syncs the GS has signalled since boot. The GS
 * raises VSINT and swaps FIELD about 3.5 HBLANKs after the VBLANK start interrupt (PCSX2
 * Counters.cpp GSVSync). The game depends on the order: the frame limiter leaves its loop on the
 * VBLANK start interrupt, then the buffer swap (0x003250D0) clears VSINT and waits until it is set
 * again. With both at the same instant the swap waits for the next VBLANK and every frame
 * takes 3 VBLANKs instead of 2. VBLANK interrupts are delivered up to ~1 ms after they are due
 * (host timer), so the delay counts from the delivery; if the EE cannot take the interrupt
 * (disabled, or inside a handler) VSINT follows the due time. */
uint64_t moh_vblank_index(void) {
    static uint64_t last = 0;
    LARGE_INTEGER now;
    moh_hw_timebase(&now);
    LONGLONG period = g_qpf.QuadPart * 1001 / 60000;
    LONGLONG delay = g_qpf.QuadPart * 7 / (2 * 15734);
    LONGLONG late = now.QuadPart - g_next_vb.QuadPart - delay;
    uint64_t n = g_pump_vblanks + g_vb_dropped;
    if (late >= 0) n += 1u + (uint64_t)(late / period);
    else if (n && now.QuadPart - g_vb_delivered_at < delay) n--;
    if (n > last) last = n;
    return last;
}

/* The game clears CSR.VSINT: the VSINT that counts as seen from now on. The limiter's own buffer swap
 * (0x003250D0) clears it and waits for the next one. On the PS2 that is the VSINT 3.5 HBLANKs after
 * the VBLANK the limiter waited for. Here the host can stop the thread for longer than that between
 * the two, or the frame came late and the limiter did not wait: both cost a whole extra VBLANK (every
 * 30th frame). So for this swap the VSINT of the last delivered VBLANK always counts as still to come. */
static int g_limiter_swap;
uint64_t moh_vsint_cleared(void) {
    uint64_t n = moh_vblank_index(), delivered = g_pump_vblanks + g_vb_dropped;
    if (g_limiter_swap == 2) return n - 1u; /* the limiter waited for a tick between two VBLANKs: swap now */
    if (g_limiter_swap && delivered && n >= delivered) n = delivered - 1u;
    g_limiter_swap = 0;
    return n;
}

/* Script commands `vb` and `gameplay`: the script thread names a VBLANK; the game thread stops
 * there and goes on when the script asks for the next one. Input changes and memory dumps in
 * between happen at an exact guest time, so runs with different frame rates can be compared. */
static uint32_t g_gameplay_frames;       /* frames with a player in control (hle_player_input_tick) */
uint32_t g_gameplay_player;              /* that player's guest address */
uint64_t moh_vblanks(uint64_t *dropped) { *dropped = g_vb_dropped; return g_pump_vblanks; }
static uint32_t g_log_player; /* test aid, see hle_log_bullet */
void moh_gameplay_frame(uint32_t player) { g_log_player = player; gs_async_note_input(); g_gameplay_frames++; g_gameplay_player = player; }
static volatile LONG64 g_script_vb = 0;  /* VBLANK to stop at, 0 = none, -1 = first gameplay frame */
static uint64_t g_script_vb_last;
static HANDLE g_script_reached, g_script_go;

static void script_vblank_stop(void) {
    static uint32_t frames0;
    LONG64 t = g_script_vb;
    if (t == 0) { frames0 = g_gameplay_frames; return; }
    if (t < 0 ? g_gameplay_frames == frames0 : g_pump_vblanks < (uint64_t)t) return;
    g_script_vb = 0;
    g_script_vb_last = g_pump_vblanks;
    frames0 = g_gameplay_frames;
    SetEvent(g_script_reached);
    WaitForSingleObject(g_script_go, INFINITE);
}

/* n > 0: run n VBLANKs on from the last stop; n = 0: let go; n < 0: to the first gameplay frame. */
void moh_script_run_vblanks(int n) {
    static int held;
    if (!g_script_reached) {
        g_script_reached = CreateEventA(NULL, FALSE, FALSE, NULL);
        g_script_go = CreateEventA(NULL, FALSE, FALSE, NULL);
    }
    uint64_t from = held ? g_script_vb_last : g_pump_vblanks;
    g_script_vb = n > 0 ? (LONG64)(from + (uint64_t)n) : n;
    if (held) SetEvent(g_script_go);
    held = 0;
    if (n == 0) return;
    WaitForSingleObject(g_script_reached, INFINITE);
    held = 1;
}

static void moh_vblank_due(EEContext *ctx, LARGE_INTEGER now) {
    for (int n = 0; n < 8 && now.QuadPart >= g_next_vb.QuadPart; n++) {
        /* Advance from the due time, not from now: a late delivery (long GS raster or DMA
         * without a back-edge poll) must not stretch the period, or the game's VBLANK-counted
         * frame limiter (2 VBLANKs per menu frame) waits longer than 1/30 s. Polls come only
         * ~30 times a second under load (and not at all during a long GS raster), so missed
         * periods are delivered back to back, at most 8 per poll (the rest at the next polls);
         * a stall longer than MOH_VB_CATCHUP_PERIODS resynchronizes. */
        LONGLONG period = g_qpf.QuadPart * 1001 / 60000;
        g_next_vb.QuadPart += period;
        if (now.QuadPart - g_next_vb.QuadPart > MOH_VB_CATCHUP_PERIODS * period) { /* host stalled */
            g_vb_dropped += (uint64_t)((now.QuadPart - g_next_vb.QuadPart) / period);
            g_next_vb.QuadPart = now.QuadPart + period;
        }
        g_pump_vblanks++;
        g_vb_delivered_at = moh_clock_now();
        script_vblank_stop();
        hle_pad_refresh(ctx);
        moh_fire_intc(ctx, 2u); /* VBLANK_START */
        moh_fire_intc(ctx, 3u); /* VBLANK_END */
    }
}

/* Timer 1 compare interrupt (cause 10) at 100 Hz. The game programs T1 as a 10 ms tick
 * (MODE 0x182: BUSCLK/256 with compare interrupt, period 0x1680 at 0x51068C); its handler
 * (0x00355300) adds one to the timer library's tick counters (0x510A14 / 0x510A18), which
 * GetTicks (0x00356908) and the software alarms (0x00356818) use. Like VBLANK, the period
 * advances from the due time and missed ticks are delivered back to back: re-arming from `now`
 * lost every tick that fell into a poll gap (GS raster), and the timer library ran at 20..75 Hz
 * (KSTAT c10 = 180..760 per 10 s instead of 1000). */
static void moh_t1_due(EEContext *ctx, LARGE_INTEGER now) {
    LONGLONG period = g_qpf.QuadPart / 100;
    for (int n = 0; n < 8 && now.QuadPart >= g_next_t1.QuadPart; n++) {
        g_next_t1.QuadPart += period;
        if (now.QuadPart - g_next_t1.QuadPart > 100 * period) g_next_t1.QuadPart = now.QuadPart + period; /* host stalled */
        moh_fire_intc(ctx, 10u); /* Timer 1 */
    }
}

/* Extra delivery points from hardware polls in runtime/ee_mem.c (GS CSR reads, GIF kicks,
 * T1 COUNT reads): the game spins on these while it waits for VBLANK / the timer, possibly
 * without a loop back-edge poll. They deliver an interrupt only when it is due, so the rates
 * stay at 59.94 Hz / 100 Hz (base fired VBLANK on every such poll: about 3x too many, and
 * Timer 1 twice). what: 1 = VBLANK, 2 = Timer 1. */
void moh_hw_poll(EEContext *ctx, int what) {
    /* Same gate as moh_irq_poll: no handlers inside a DI section or an alarm callback. */
    if (!g_main_ctx || ctx->in_intc || g_in_alarm || !g_moh_ei) return;
    LARGE_INTEGER now;
    moh_hw_timebase(&now);
    if (what == 1) moh_vblank_due(ctx, now);
    else if (what == 2) moh_t1_due(ctx, now);
}

extern int hle_file_reads_pending(void);
extern void hle_file_reads_deliver(EEContext *ctx);

static void moh_deliver_interrupts(EEContext *ctx, int idle) {
    LARGE_INTEGER now;
    moh_hw_timebase(&now);
    g_in_idle = idle;
    moh_vblank_due(ctx, now);
    moh_fire_alarms(ctx);
    {
        extern void hle_sif_pump_iop(EEContext *ctx);
        hle_sif_pump_iop(ctx);
    }
    hle_file_reads_deliver(ctx);
    moh_t1_due(ctx, now);
    /* Overflow interrupts of Timers 0, 2, 3 (causes 9, 11, 12) when MODE has CUE|OVFE. The game
     * counts HBLANKs on T0 and extends the 16-bit count in its overflow handler (0x004E9920);
     * without the interrupt its clock wraps every 4.2 s. A wrap is a count drop across the
     * middle of the range (the pump runs far more often than once per 2 s). Timer 1 is not
     * read here: it is a compare interrupt (moh_t1_due, also polled on T1 COUNT reads). */
    {
        static const uint32_t tbase[3] = { 0x10000000u, 0x10001000u, 0x10001800u };
        static const uint32_t tcause[3] = { 9u, 11u, 12u };
        static uint32_t last_cnt[3];
        for (int i = 0; i < 3; i++) {
            if (!(g_intc_mask & (1u << tcause[i]))) continue;
            uint32_t mode = ee_mmio_rd32(ctx, tbase[i] + 0x10u);
            if ((mode & 0x280u) != 0x280u) continue;
            uint32_t cnt = ee_mmio_rd32(ctx, tbase[i]) & 0xFFFFu;
            if (last_cnt[i] >= 0x8000u && cnt < 0x8000u) moh_fire_intc(ctx, tcause[i]);
            last_cnt[i] = cnt;
        }
    }
    g_in_idle = 0;
}

static void moh_idle_pump(EEContext *ctx) { moh_deliver_interrupts(ctx, 1); }

/* MOH_SYSCALL_STATS: one line every 10 s with the time spent idle (all threads blocked) and
 * the interrupts delivered in that window. */
static unsigned g_self_wakes = 0; /* wakeups of the thread the alarm interrupted, see hle_iWakeupThread */
static uint64_t g_idle_ms = 0, g_idle_us = 0, g_polls = 0;
static volatile LONG64 g_timer_ticks;
static void moh_periodic_stats(void) {
    static uint64_t last_ms, last_idle, last_polls, last_vb, last_ticks, last_fired[32];
    static int enabled = -1;
    if (enabled < 0) enabled = getenv("MOH_SYSCALL_STATS") ? 1 : 0;
    if (!enabled) return;
    uint64_t now = GetTickCount64();
    if (last_ms == 0) { last_ms = now; return; }
    if (now - last_ms < 10000u) return;
    printf("[KSTAT] %llums: idle=%llums ticks=%llu polls=%llu pump_vb=%llu c2=%llu c3=%llu c9=%llu c10=%llu cur_tid=%d t0=0x%04X t1mode=0x%X t1comp=0x%X self_wakes=%u\n",
           (unsigned long long)(now - last_ms), (unsigned long long)(g_idle_ms - last_idle),
           (unsigned long long)((uint64_t)g_timer_ticks - last_ticks), (unsigned long long)(g_polls - last_polls), (unsigned long long)(g_pump_vblanks - last_vb),
           (unsigned long long)(g_intc_fired[2] - last_fired[2]), (unsigned long long)(g_intc_fired[3] - last_fired[3]),
           (unsigned long long)(g_intc_fired[9] - last_fired[9]), (unsigned long long)(g_intc_fired[10] - last_fired[10]),
           g_cur_tid, g_main_ctx ? ee_mmio_rd32(g_main_ctx, 0x10000000u) & 0xFFFFu : 0u,
           g_main_ctx ? ee_mmio_rd32(g_main_ctx, 0x10000810u) : 0u, g_main_ctx ? ee_mmio_rd32(g_main_ctx, 0x10000820u) : 0u, g_self_wakes);
    last_ms = now; last_idle = g_idle_ms; last_polls = g_polls; last_ticks = (uint64_t)g_timer_ticks; last_vb = g_pump_vblanks;
    memcpy(last_fired, g_intc_fired, sizeof(last_fired));
}

volatile int g_moh_irq_pending = 0;

/* Host 1 ms waits. Sleep(1) is only as fine as the system timer resolution, and Windows 11
 * may ignore timeBeginPeriod(1) for a process it considers in the background (no visible
 * window, as in headless --script runs): Sleep(1) then lasts 15.6 ms. The interrupt flag
 * was set only 64 times a second, VBLANKs arrived in 16 ms bursts and the frame limiter
 * needed about 4 VBLANKs per menu frame (15-16 GIF kicks/s instead of 20+). A
 * high-resolution waitable timer (Windows 10 1803+) does not depend on the timer
 * resolution; Sleep(1) stays as the fallback. */
#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif
static HANDLE moh_hr_timer_create(void) {
    return CreateWaitableTimerExW(NULL, NULL, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
}
static void moh_hr_wait_1ms(HANDLE t) {
    LARGE_INTEGER due;
    due.QuadPart = -10000; /* 1 ms, relative, in 100 ns units */
    if (t && SetWaitableTimer(t, &due, 0, NULL, NULL, FALSE)) WaitForSingleObject(t, INFINITE);
    else Sleep(1);
}

/* Ask Windows to honour the timer resolution and not to run the process in EcoQoS. */
static void moh_host_timing_init(void) {
    typedef BOOL (WINAPI *SetProcInfoFn)(HANDLE, int, LPVOID, DWORD);
    struct { ULONG Version, ControlMask, StateMask; } st = { 1u, 0x1u | 0x4u, 0u };
    /* ControlMask: EXECUTION_SPEED (1) | IGNORE_TIMER_RESOLUTION (4); StateMask 0 = off */
    SetProcInfoFn fn = (SetProcInfoFn)(void *)GetProcAddress(GetModuleHandleA("kernel32.dll"), "SetProcessInformation");
    if (fn) fn(GetCurrentProcess(), 4 /* ProcessPowerThrottling */, &st, sizeof(st));
    timeBeginPeriod(1);
}

static DWORD WINAPI moh_irq_timer_thread(LPVOID param) {
    (void)param;
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
    HANDLE t = moh_hr_timer_create();
    if (getenv("MOH_SYSCALL_STATS")) printf("[KERNEL] irq timer: %s\n", t ? "high-resolution waitable timer" : "Sleep(1)");
    for (;;) {
        moh_hr_wait_1ms(t);
        g_moh_irq_pending = 1; /* only a flag: guest memory is touched by the game thread alone */
        g_timer_ticks++;
    }
    return 0;
}

/* Called from recompiled loop back-edges when the timer flag is set. Runs due interrupts on
 * the running thread, then preempts it if a handler readied a higher-priority thread. */
void moh_irq_poll(EEContext *ctx) {
    g_moh_irq_pending = 0;
    if (moh_clock_virtual()) moh_clock_advance(moh_clock_freq() / 20000); /* loops nobody waits in must end too */
    if (!g_main_ctx || ctx->in_intc || g_in_alarm || !g_moh_ei) return;
    g_polls++;
    moh_deliver_interrupts(ctx, 0);
    moh_periodic_stats();
    for (int round = 0; ; round++) {
        moh_maybe_preempt(ctx);
        /* Sound ticks need the EE sound thread to answer each one (hle/iop.c); when polls are
         * sparse, run a few tick/answer rounds here so audio keeps up with the wall clock. */
        extern int iop_tick_due(void);
        extern void hle_sif_pump_iop(EEContext *ctx);
        if (round >= 6 || !iop_tick_due()) break;
        hle_sif_pump_iop(ctx);
    }
}

/* ---- Waiting for the next hardware event ---- */
static HANDLE g_wake_event;
static HANDLE g_wait_timer;

void moh_wake_game_thread(void) { if (g_wake_event) SetEvent(g_wake_event); }

/* Clock ticks until the next VBLANK, VSINT, Timer 1 tick or alarm; 1 ms at most, because the
 * IOP's sound ticks are produced by polling. */
static LONGLONG moh_until_next_event(void) {
    LARGE_INTEGER now;
    moh_hw_timebase(&now);
    LONGLONG d = g_qpf.QuadPart / 1000;
#define NEXT(t) do { LONGLONG _d = (t) - now.QuadPart; if (_d < d) d = _d; } while (0)
    NEXT(g_next_vb.QuadPart);
    NEXT(g_next_t1.QuadPart);
    LONGLONG vsint = g_vb_delivered_at + g_qpf.QuadPart * 7 / (2 * 15734) + 1;
    if (vsint > now.QuadPart) NEXT(vsint);
    for (int i = 0; i < MAX_EE_ALARMS; i++) if (g_alarms[i].active) NEXT(g_alarms[i].due);
#undef NEXT
    return d > 0 ? d : 0;
}

/* Let `ticks` of clock time pass, or less if the GS thread reports an event. The timer is only
 * good to about 0.5 ms, so the last part is a pause loop: it decides how even frames are. */
static void moh_wait_ticks(LONGLONG ticks) {
    if (moh_clock_virtual()) {
        gs_async_sync(); /* the clock jumps: whatever was sent to the GS has to be done by then */
        moh_clock_advance(ticks);
        return;
    }
    if (!g_wait_timer) {
        g_wait_timer = moh_hr_timer_create();
        g_wake_event = CreateEventA(NULL, FALSE, FALSE, NULL);
    }
    LONGLONG us = ticks * 1000000 / g_qpf.QuadPart;
    if (us > 700 && g_wait_timer) {
        LARGE_INTEGER due;
        HANDLE h[2] = { g_wait_timer, g_wake_event };
        due.QuadPart = -(us - 600) * 10;
        if (SetWaitableTimer(g_wait_timer, &due, 0, NULL, NULL, FALSE)) { WaitForMultipleObjects(2, h, FALSE, 5); return; }
    }
    for (int i = 0; i < 64; i++) _mm_pause();
}

/* Recompiled code calls this on every turn of a loop that only waits for memory or a hardware
 * register to change (tools/recomp.py is_spin): the frame limiter, buffer swaps, DMA waits. */
void moh_spin_wait(EEContext *ctx) {
    if (!g_main_ctx || ctx->in_intc || g_in_alarm || !g_moh_ei) {
        if (moh_clock_virtual()) moh_wait_ticks(g_qpf.QuadPart / 10000);
        else _mm_pause();
        return;
    }
    LONGLONG d = moh_until_next_event();
    if (d > 0 && !g_moh_irq_pending) moh_wait_ticks(d);
    if (g_moh_irq_pending || moh_until_next_event() == 0) moh_irq_poll(ctx);
}

/* ---- Frame rate setting: fps = 30 | 60 .. 360 | display (moh.ini, MOH_FPS) ----
 * The frame limiter (0x0012EC68) waits until 0x4EDB34 VBLANKs have passed since the last frame
 * and returns how many did; that number times 0x4EDB14 is the frame's time step (0x4F0458, in
 * 1/60 s), which the whole simulation is scaled by. The game asks for 2 (30 fps).
 * Above 60 the main loop's limiter counts shorter ticks, g_fine_rate of them per VBLANK, and 0x4EDB14
 * is 1 / g_fine_rate. Interrupts, sound and movies stay on the 59.94 Hz VBLANK. */
int g_moh_fps = -1;
static double g_fine_rate = 0.0;      /* ticks per VBLANK, 0 = frames count VBLANKs */
static uint32_t g_frame30;    /* number of the current 1/30 s step ... */
static int g_new_step30 = 1;  /* ... and whether this frame is the first one in it */

/* Frame number. One AI character per frame refreshes its path (frame % characters, 0x001CB104).
 * That is meant for 30 frames a second: keep the pace when there are more. */
void hle_frame_number(EEContext *ctx) {
    uint32_t n = ee_rd32(ctx, 0x004F04CCu);
    if (ctx->r[31].u32[0] == 0x001CB10Cu && g_moh_fps > 30) n = g_new_step30 ? g_frame30 : 0xFFFFFFFFu;
    ctx->r[2].u64[0] = (uint64_t)(int64_t)(int32_t)n;
}

/* Voice request (type $a0, soldier $a1): the function lets a set percentage of the requests of each
 * type through. Several callers repeat a request on every frame while its reason lasts, so more
 * frames would mean more talk. A request that repeats the one of the frame before waits for the next
 * 1/30 s step; new ones are taken at once. */
int hle_voice_request(EEContext *ctx) {
    static struct { uint32_t type, who, frame; } seen[64];
    if (g_moh_fps <= 30) return 0;
    uint32_t type = ctx->r[4].u32[0], who = ctx->r[5].u32[0], frame = ee_rd32(ctx, 0x004F04CCu);
    unsigned h = (type * 31u + (who >> 4) * 7u) & 63u;
    int repeat = seen[h].type == type && seen[h].who == who && frame - seen[h].frame == 1u;
    seen[h].type = type; seen[h].who = who; seen[h].frame = frame;
    if (!repeat || g_new_step30) return 0;
    ctx->r[2].u64[0] = 0; /* 0 and -1 mean busy: the callers that look at it keep the line and ask again */
    return 1;
}

/* Automatic fire: a held trigger starts the next shot when the shot's animation says so, and that is
 * noticed once per frame. At 30 the pause is rounded up to 1/30 s; with more frames a submachine gun
 * fired 10 rounds a second at 30, 12 at 60 and 14 at 180. Look only every 1/30 s after a shot. */
static double g_game_vb, g_game_vb_last; /* game time in 1/60 s, now and one frame ago */
static struct { uint32_t state; double at; } g_shot[16];
/* Weapons fired by a first-person state machine: their pause is timed there. */
static struct { uint32_t weapon, actor; } g_player_weapon[8];
static int player_weapon(EEContext *ctx, uint32_t w) { /* and still in the player's hands: addresses are used again */
    for (unsigned k = 0; k < 8; k++)
        if (g_player_weapon[k].weapon == w && ee_rd32(ctx, g_player_weapon[k].actor + 0x113Cu) == w) return 1;
    return 0;
}
void hle_shot(EEContext *ctx) { /* 0x002EA6D0, 0x002EA7C0: the fire animation of weapon state $a0 starts */
    static unsigned next;
    unsigned i = 0;
    while (i < 16 && g_shot[i].state != ctx->r[4].u32[0]) i++;
    if (i == 16) i = next++ & 15u;
    g_shot[i].state = ctx->r[4].u32[0];
    g_shot[i].at = g_game_vb;
    uint32_t actor = ee_rd32(ctx, ctx->r[4].u32[0] + 0x20u), weapon = ee_rd32(ctx, actor + 0x113Cu);
    if (player_weapon(ctx, weapon)) return;
    static unsigned nw;
    g_player_weapon[nw & 7u].weapon = weapon;
    g_player_weapon[nw++ & 7u].actor = actor;
}
static int between_shots(uint32_t state) {
    if (g_moh_fps <= 30) return 0;
    for (unsigned i = 0; i < 16; i++) {
        double past = g_game_vb - g_shot[i].at, last = g_game_vb_last - g_shot[i].at;
        if (g_shot[i].state == state) return past < 16.0 && floor(past / 2.0 + 0.02) <= floor(last / 2.0 + 0.02);
    }
    return 0;
}
int hle_repeat_fire(EEContext *ctx) { /* 0x002E8C98, 0x002E8D78: the trigger is still held during a shot */
    return between_shots(ctx->r[4].u32[0]);
}
int hle_may_fire(EEContext *ctx) { /* 0x002EA298: the trigger is held, may weapon state $a0 fire? */
    if (!between_shots(ctx->r[4].u32[0])) return 0;
    ctx->r[2].u64[0] = 0;
    return 1;
}

/* Test aid, MOH_SHOT_LOG=1: game time in VBLANKs, weapon, interval, timer, rounds, pitch, recoil left. */
static uint32_t g_log_player;
static float rdf(EEContext *ctx, uint32_t a) { uint32_t u = ee_rd32(ctx, a); float f; memcpy(&f, &u, 4); return f; }
static int shot_log(void) { static int on = -1; if (on < 0) on = getenv("MOH_SHOT_LOG") != NULL; return on; }
static void log_bullet(EEContext *ctx) {
    if (!shot_log()) return;
    uint32_t w = ctx->r[4].u32[0], p = g_log_player;
    printf("[BULLET] vb=%.3f w=%08X int=%d timer=%.3f rounds=%d mine=%d", g_game_vb, w, (int16_t)ee_rd32(ctx, w + 0x1D8u) == 0 ? 0 : (int)(int16_t)(ee_rd32(ctx, w + 0x1D8u) >> 16),
           rdf(ctx, w + 0x280u), (int)(int16_t)(ee_rd32(ctx, w + 0x278u) >> 16), p && ee_rd32(ctx, p + 0x218u) == w);
    if (p) printf(" pitch=%.6f yaw=%.6f back=%.6f kick=%.6f speed=%.6f flags=%08X", rdf(ctx, p + 0x110u), rdf(ctx, p + 0x12Cu), rdf(ctx, p + 0x17Cu), rdf(ctx, p + 0x178u), rdf(ctx, p + 0x174u), ee_rd32(ctx, p + 0x200u));
    printf(" ra=%08X type=%08X bits=%08X\n", ctx->r[31].u32[0], ee_rd32(ctx, w + 0x1ECu), ee_rd32(ctx, w + 0x2E0u));
}
/* Entry hook of 0x001E04C0(player, name hash, rounds): a weapon goes into the player's hands. MOH_GIVE_WEAPON=PlayerKar98 or a hash in hex;
 * MOH_WEAPON_NAMES=<file>: print those of its lines ("hash name") that the level has loaded. */
static uint32_t weapon_known(EEContext *ctx, uint32_t name) {
    EECpuSave sv;
    EE_CPU_SAVE(ctx, sv);
    ctx->r[4].u64[0] = (uint64_t)(int64_t)(int32_t)name;
    moh_dispatch(ctx, 0x001BC4B0u);
    uint32_t v = ctx->r[2].u32[0];
    EE_CPU_RESTORE(ctx, sv);
    return v;
}
static uint32_t name_hash(const char *s) {
    uint32_t v = 0xFFFFFFFFu;
    for (; *s; s++) { v ^= (uint8_t)*s; for (int b = 0; b < 8; b++) v = (v >> 1) ^ (0xEDB88320u & (0u - (v & 1u))); }
    return ~v;
}
void hle_give_weapon(EEContext *ctx) {
    static int listed;
    if (!shot_log()) return;
    const char *names = getenv("MOH_WEAPON_NAMES"), *give = getenv("MOH_GIVE_WEAPON");
    uint32_t old = ctx->r[5].u32[0];
    printf("[GIVE] ra=%08X object=%08X name=%08X a2=%08X owner=%08X\n", ctx->r[31].u32[0], ctx->r[4].u32[0], old, ctx->r[6].u32[0], ctx->r[7].u32[0]);
    if (names && !listed++) {
        FILE *f = fopen(names, "r");
        char line[128], name[100];
        uint32_t h;
        while (f && fgets(line, sizeof(line), f))
            if (sscanf(line, "%x %99s", &h, name) == 2) { uint32_t v = weapon_known(ctx, h); if (v) printf("[KNOWN] %08X %s at %08X\n", h, name, v); }
        if (f) fclose(f);
    }
    if (give && old != name_hash("PlayerFrag") && old != name_hash("PlayerStick") && old != name_hash("MPPlayerFrag") && old != name_hash("MPPlayerStick")) {
        uint32_t h = strlen(give) == 8 && strspn(give, "0123456789ABCDEF") == 8 ? (uint32_t)strtoul(give, NULL, 16) : name_hash(give);
        if (weapon_known(ctx, h)) ctx->r[5].u64[0] = (uint64_t)(int64_t)(int32_t)h;
        else printf("[GIVE] %s is not loaded here\n", give);
    }
}
void hle_log_weapon(EEContext *ctx) { /* weapon $a0 is made from $a1 = { name hash, properties, owner } */
    if (shot_log()) printf("[WEAPON] w=%08X name=%08X owner=%08X ra=%08X sp0=%08X\n", ctx->r[4].u32[0], ee_rd32(ctx, ctx->r[5].u32[0]),
                           ee_rd32(ctx, ctx->r[5].u32[0] + 8u), ctx->r[31].u32[0], ee_rd32(ctx, ctx->r[29].u32[0]));
}
void hle_log_ray(EEContext *ctx) { /* $a4: start, direction of a new bullet */
    if (!shot_log()) return;
    uint32_t r = ctx->r[8].u32[0], p = g_log_player;
    double x = rdf(ctx, r + 16), y = rdf(ctx, r + 20), z = rdf(ctx, r + 24);
    printf("[SPREAD] vb=%.3f now=%.4f\n", g_game_vb, p ? rdf(ctx, p + 0x414u) : 0.0f);
    printf("[RAY] vb=%.3f from=(%.3f,%.3f,%.3f) player=(%.3f,%.3f,%.3f) up=%.5f yaw=%.5f\n", g_game_vb, rdf(ctx, r), rdf(ctx, r + 4), rdf(ctx, r + 8),
           p ? rdf(ctx, p + 0x90u) : 0.0f, p ? rdf(ctx, p + 0x94u) : 0.0f, p ? rdf(ctx, p + 0x98u) : 0.0f, atan2(z, sqrt(x * x + y * y)), atan2(y, x));
}

/* Spread of the player's weapon, 0x001E4BE0($a0 = player, $f12 = VBLANKs of this frame). It is made for steps of
 * 1/30 s: the target jumps for one frame with the kick of a shot, then with the shot itself; it is divided by the
 * step, pulled below the weapon's minimum while aiming, and only the result is limited. With shorter steps the
 * kick won against the pull: an aimed Kar98 spread its shots twice as wide at 180 fps. So it runs in steps of 2
 * VBLANKs here too, at once in the frame of a kick or a shot, and then rests for the time it is ahead. */
static struct Aim { uint32_t player; float ahead, time, turn, pitch; int counted; float up, down; double at; } g_aim[4];
static struct Aim *aim_of(uint32_t player) {
    static unsigned next;
    for (int i = 0; i < 4; i++) if (g_aim[i].player == player) return &g_aim[i];
    struct Aim *a = &g_aim[next++ & 3u];
    memset(a, 0, sizeof(*a));
    a->player = player;
    a->at = -1.0;
    return a;
}
static void wrf(EEContext *ctx, uint32_t a, float f) { uint32_t u; memcpy(&u, &f, 4); ee_wr32(ctx, a, u); }
static uint32_t gun_of(EEContext *ctx, uint32_t player) {
    uint32_t gun = ee_rd32(ctx, player + 0x218u);
    return gun ? ee_rd32(ctx, gun + 0x113Cu) : 0;
}
static int g_inside; /* the guest function itself is wanted, not its hook */
static void call_inside(EEContext *ctx, uint32_t fn, uint32_t a0, float f12, float f13) {
    EECpuSave sv;
    EE_CPU_SAVE(ctx, sv);
    ctx->r[4].u64[0] = (uint64_t)(int64_t)(int32_t)a0;
    ctx->f[12].f = f12;
    ctx->f[13].f = f13;
    g_inside++;
    moh_dispatch(ctx, fn);
    g_inside--;
    EE_CPU_RESTORE(ctx, sv);
}
/* One step of 2 VBLANKs, with the turn of the view since the last one as it would be in such a step. */
static void spread_step(EEContext *ctx, struct Aim *a, float kick) {
    uint32_t p = a->player;
    float step = rdf(ctx, p + 0x10Cu), rate = rdf(ctx, p + 0x128u), frame = rdf(ctx, p + 0x210u);
    wrf(ctx, p + 0x10Cu, (a->time > 0.0f ? a->pitch * 2.0f / a->time : 0.0f) + kick);
    wrf(ctx, p + 0x128u, a->time > 0.0f ? a->turn / a->time : 0.0f);
    wrf(ctx, p + 0x210u, 2.0f);
    call_inside(ctx, 0x001E4BE0u, p, 2.0f, 0.0f);
    wrf(ctx, p + 0x10Cu, step);
    wrf(ctx, p + 0x128u, rate);
    wrf(ctx, p + 0x210u, frame);
    a->time = a->turn = a->pitch = 0.0f;
    a->ahead = a->ahead > 2.0f ? 4.0f : a->ahead + 2.0f;
}
int hle_spread(EEContext *ctx) {
    float dt = ctx->f[12].f;
    if (g_inside || g_moh_fps <= 30) return 0;
    uint32_t p = ctx->r[4].u32[0], weapon = gun_of(ctx, p);
    struct Aim *a = aim_of(p);
    float step = rdf(ctx, p + 0x10Cu), kick = 0.0f;
    if (a->counted && !(rdf(ctx, p + 0x178u) > 0.0f)) { /* the kick is in this frame's pitch step, but in the spread since the shot */
        kick = fminf(a->up, fmaxf(step, 0.0f)); /* less at the limit of the view */
        a->counted = 0;
    }
    a->time += dt;
    a->turn += rdf(ctx, p + 0x128u) * dt;
    a->pitch += step - kick;
    a->ahead -= dt;
    if (!(dt < 2.0f)) {
        a->ahead = a->time = a->turn = a->pitch = 0.0f;
        if (kick == 0.0f) return 0;
        wrf(ctx, p + 0x10Cu, step - kick);
        call_inside(ctx, 0x001E4BE0u, p, dt, 0.0f);
        wrf(ctx, p + 0x10Cu, step);
        return 1;
    }
    if ((weapon && (ee_rd32(ctx, weapon + 0x2E0u) & 8u)) || a->ahead <= -1.99f) spread_step(ctx, a, 0.0f); /* 8: fired in the frame before */
    return 1;
}

/* The kick of a shot. The animation asks for the round up to 1/30 s after the shot has started (Kar98, StG 44), the
 * kick comes at once. At 30 both are in one frame, and the round leaves along the view that is on the screen. With
 * shorter frames every round of a Kar98 left with the view kicked up, 4 degrees high. So the kick waits for the
 * round, at most those 1/30 s. The spread counts it before the round leaves, as at 30. */
static void give_kick(EEContext *ctx, struct Aim *a) {
    a->at = -1.0;
    call_inside(ctx, 0x001DDB10u, a->player, a->up, a->down);
    a->up = rdf(ctx, a->player + 0x178u); /* scaled for the stance; the next pitch update adds it to the view */
    a->counted = 1;
    /* +0x144: the pitch has limits, +0x14C is the upper one: the view goes no further, nor does the spread. */
    float room = ee_rd32(ctx, a->player + 0x144u) ? rdf(ctx, a->player + 0x14Cu) - rdf(ctx, a->player + 0x110u) : a->up;
    spread_step(ctx, a, fminf(a->up, fmaxf(room, 0.0f)));
}
int hle_kick(EEContext *ctx) {
    if (g_inside) return 0;
    uint32_t p = ctx->r[4].u32[0];
    if (shot_log()) printf("[KICK] vb=%.3f p=%08X up=%.6f down=%.6f ra=%08X pitch=%.6f\n", g_game_vb, p, ctx->f[12].f, ctx->f[13].f, ctx->r[31].u32[0], rdf(ctx, p + 0x110u));
    if (g_moh_fps <= 30 || !(g_game_vb - g_game_vb_last < 2.0)) return 0;
    struct Aim *a = aim_of(p);
    a->up = ctx->f[12].f;
    a->down = ctx->f[13].f;
    a->at = g_game_vb;
    return 1;
}
/* The pitch update 0x001DBEB0 of a player starts (hle/input.c). */
void moh_before_pitch(EEContext *ctx, uint32_t player) {
    struct Aim *a = aim_of(player);
    if (a->at < 0.0 || g_game_vb - a->at < 1.9995) return;
    if (g_game_vb - a->at < 10.0) give_kick(ctx, a); /* no round came */
    else a->at = -1.0;                               /* from before a restart or a locked view */
}
/* Weapon $w fires a round now. */
static void kick_for_round(EEContext *ctx, uint32_t w) {
    for (int i = 0; i < 4; i++) if (g_aim[i].player && g_aim[i].at >= 0.0 && gun_of(ctx, g_aim[i].player) == w) give_kick(ctx, &g_aim[i]);
}

/* 0x0019FF28: weapon $a0 fires a round. Two things in the weapon code count on frames of 1/30 s:
 *
 * One shot can be asked for twice, by the animation of the weapon and 1/30 s later by that of the hands (the
 * BAR when aimed). At 30 both come before the weapon's next update and make one round. With shorter frames each
 * made one, and the second went off with the view already kicked up: twice the rounds, half of them high.
 * No weapon can fire twice within one frame of the PS2, so that is the same shot. (g_game_vb is the time at the
 * start of the frame, and the clips start in the frame of the first request: never 2 VBLANKs apart.)
 *
 * A weapon that fires on its own (soldiers, state 0 of the update 0x0019FBB8) waits until its timer
 * +0x280 has run out and fires in the frame after, so the pause was the interval plus one frame: at
 * 180 a submachine gun of the enemy fired 18 rounds a second instead of 12. The timer makes up for
 * the shorter frame; the interval is added to it in the function itself. A soldier with a rifle is told
 * that the weapon is ready and pulls the trigger anew (state 2), which takes 2.7 frames on average. The
 * player's mounted machine gun asks for each round when the timer has run out: one frame. The other
 * weapons of the player are timed by hle_repeat_fire. */
int hle_fire_round(EEContext *ctx) {
    static struct { uint32_t weapon; double at; } last[64];
    static unsigned next;
    uint32_t w = ctx->r[4].u32[0];
    unsigned i = 0;
    while (i < 64 && last[i].weapon != w) i++;
    if (i == 64) { i = next++ & 63u; last[i].weapon = w; last[i].at = -1000.0; }
    double past = g_game_vb - last[i].at, dt = g_game_vb - g_game_vb_last;
    if (g_moh_fps > 30 && past >= 0.0 && past < 1.9995) return 1;
    last[i].at = g_game_vb;
    kick_for_round(ctx, w);
    log_bullet(ctx);
    const uint32_t MOUNTED = 0x8EE65D66u; /* MG 42 */
    double frames = ctx->r[31].u32[0] == 0x0019FCC8u || ee_rd32(ctx, w + 0x1ECu) == MOUNTED ? 1.0 : 2.7;
    if (player_weapon(ctx, w)) frames = 0.0;
    if (g_moh_fps > 30 && dt < 2.0 && frames > 0.0) {
        float t = rdf(ctx, w + 0x280u) + (float)(frames * (2.0 - dt));
        uint32_t u;
        memcpy(&u, &t, 4);
        ee_wr32(ctx, w + 0x280u, u);
    }
    /* npc_fire_rate: submachine guns of soldiers. The MG 42 stays as it is. */
    static float slower = -1.0f;
    if (slower < 0.0f) {
        float rate = moh_cfg_float("npc_fire_rate", 0.75f);
        slower = rate >= 0.3f && rate < 1.0f ? 1.0f / rate - 1.0f : 0.0f;
    }
    int interval = (int16_t)(ee_rd32(ctx, w + 0x1D8u) >> 16); /* 3 for submachine guns, 25 and more for rifles */
    if (slower > 0.0f && ctx->r[31].u32[0] == 0x0019FCC8u && interval < 10 && ee_rd32(ctx, w + 0x1ECu) != MOUNTED)
        wrf(ctx, w + 0x280u, rdf(ctx, w + 0x280u) + ((float)interval + 2.0f) * slower);
    return 0;
}

/* The view goes a tenth of the way to its target per frame. */
static float look_at_part(EEContext *ctx) {
    float dt = rdf(ctx, 0x004F0458u);
    return g_moh_fps > 30 && dt > 0.0f && dt < 2.0f ? 1.0f - powf(0.9f, dt * 0.5f) : 0.1f;
}
void hle_look_at_yaw(EEContext *ctx) { ctx->f[12].f = look_at_part(ctx); }
void hle_look_at_pitch(EEContext *ctx) { ctx->f[0].f = look_at_part(ctx); }

/* Timer start 0x002CC270($a0 = timer, $f12 = VBLANKs). A timer is noticed at the end of a frame, so at 30 an
 * odd time lasts one VBLANK longer. Kept for the clicks of an empty weapon and for
 * areas that do damage again and again (15). */
void hle_start_timer(EEContext *ctx) {
    uint32_t ra = ctx->r[31].u32[0];
    if (g_moh_fps > 30 && (ra == 0x002E9B14u || ra == 0x002E9C10u || ra == 0x002CEC84u)) ctx->f[12].f = 2.0f * ceilf(ctx->f[12].f * 0.5f);
}

/* Clock of the Flash menus and movies: whole VBLANKs of the frame's step ($f20) times 16 ms. That is no
 * time at all for steps shorter than a VBLANK: carry the fraction on. $s1: ms for this frame. */
void hle_menu_clock(EEContext *ctx) {
    static float rest;
    float ms = ctx->f[20].f * (float)(int32_t)ee_rd32(ctx, 0x00630EC0u) + rest;
    int32_t whole = (int32_t)(ms + 0.001f);
    rest = ms - (float)whole;
    ctx->r[17].u64[0] = (uint64_t)(int64_t)whole;
}

/* Player movement for one frame of $f12 VBLANKs. Gravity is added to the velocity first and the
 * position moves by the result, so a jump falls short of the exact curve by half a frame of gravity:
 * at 60 fps it would rise 5 cm (6 %) higher than at 30. Take the difference off the height to go to
 * (0x1B8) once, when the player leaves the ground. The next velocity comes from the way covered, so
 * from there on both frame rates follow the same curve. */
void hle_player_jump(EEContext *ctx) {
    static struct { uint32_t player, flags; } last[4];
    static unsigned next;
    uint32_t p = ctx->r[4].u32[0], flags = ee_rd32(ctx, p + 0x200u), u;
    float dt = ctx->f[12].f, z;
    unsigned i = 0;
    while (i < 4 && last[i].player != p) i++;
    if (i == 4) { i = next++ & 3u; last[i].player = p; last[i].flags = 0; }
    if ((last[i].flags & 4u) && !(flags & (4u | 0x2400u)) && dt < 2.0f) { /* 4: on the ground, 0x2400: no gravity */
        u = ee_rd32(ctx, p + 0x1B8u);
        memcpy(&z, &u, 4);
        z -= 0.5f * 0.0054553f * (2.0f - dt) * dt; /* gravity in m per VBLANK^2 */
        memcpy(&u, &z, 4);
        ee_wr32(ctx, p + 0x1B8u, u);
    }
    last[i].flags = flags;
}

/* Test aid: calls per (function, return address), see MOH_RECOMP_COUNT in tools/recomp.py. */
static struct { uint32_t fn, ra, n; } g_calls[8192];
void moh_count_call(uint32_t fn, uint32_t ra) {
    unsigned h = (fn * 2654435761u ^ ra * 40503u) >> 19 & 8191u;
    while (g_calls[h].n && (g_calls[h].fn != fn || g_calls[h].ra != ra)) h = (h + 1u) & 8191u;
    g_calls[h].fn = fn; g_calls[h].ra = ra; g_calls[h].n++;
}
void moh_dump_calls(const char *path) {
    FILE *f = fopen(path, "w");
    for (int i = 0; f && i < 8192; i++) if (g_calls[i].n) fprintf(f, "%08X %08X %u\n", g_calls[i].fn, g_calls[i].ra, g_calls[i].n);
    if (f) fclose(f);
    memset(g_calls, 0, sizeof(g_calls));
}

#define LAST_FRAME_VB 0x004EDAE0u /* VBLANK count at the end of the limiter */
#define VB_COUNT      0x004EDB10u
#define DT_SCALE      0x004EDB14u

static LONGLONG fine_ticks(void) {
    return (LONGLONG)((double)moh_clock_now() * 60000.0 / 1001.0 * g_fine_rate / (double)g_qpf.QuadPart);
}

/* Main loop: wait for the next tick here and set the VBLANK count of the last frame so that the limiter
 * finds the ticks passed since then and does not wait itself. */
static void fine_limiter(EEContext *ctx) {
    static LONGLONG done;      /* ticks the game has been given so far */
    static uint32_t base;      /* count written at the last frame */
    float scale = (float)(1.0 / g_fine_rate);
    uint32_t bits;
    memcpy(&bits, &scale, 4);
    ee_wr32(ctx, DT_SCALE, bits);
    if (!g_qpf.QuadPart) return;
    int32_t given = (int32_t)(ee_rd32(ctx, LAST_FRAME_VB) - base); /* a VBLANK in between may have added one */
    LONGLONG now = fine_ticks(), most = (LONGLONG)(MOH_VB_CATCHUP_PERIODS * g_fine_rate);
    done += given;
    if (given <= 0 || given > most + 60 || now - done > most || now < done - 60) done = now - 1; /* after a load or a long stall */
    while ((now = fine_ticks()) <= done) {
        LONGLONG due = (LONGLONG)((double)(done + 1) * (double)g_qpf.QuadPart * 1001.0 / 60000.0 / g_fine_rate) + 1 - moh_clock_now();
        LONGLONG next = moh_until_next_event();
        if (due > 0) moh_wait_ticks(due < next ? due : next);
        if (g_moh_irq_pending || moh_until_next_event() == 0) moh_irq_poll(ctx);
    }
    base = ee_rd32(ctx, VB_COUNT) - (uint32_t)(now - done);
    ee_wr32(ctx, LAST_FRAME_VB, base);
    g_limiter_swap = 2;
}

/* Entry hook of the buffer swap 0x003250D0($a0 = display state): it waits until the VBLANK handler has
 * counted +0x12C up to the swap interval at +0x130. The limiter has already waited for the tick. */
void hle_buffer_swap(EEContext *ctx) {
    uint32_t s = ctx->r[4].u32[0];
    if (g_limiter_swap == 2) ee_wr32(ctx, s + 0x12Cu, ee_rd32(ctx, s + 0x130u));
}

/* fps = display: refresh rate of the main screen. */
static int display_rate(void) {
    DEVMODEA m;
    memset(&m, 0, sizeof(m));
    m.dmSize = sizeof(m);
    return EnumDisplaySettingsA(NULL, ENUM_CURRENT_SETTINGS, &m) && m.dmDisplayFrequency > 1 ? (int)m.dmDisplayFrequency : 60;
}

void hle_frame_limiter(EEContext *ctx) {
    g_limiter_swap = 1;
    static float steps;
    float dt = 0;
    uint32_t dt_bits = ee_rd32(ctx, 0x004F0458u);
    int fps = g_moh_fps;
    memcpy(&dt, &dt_bits, 4);
    steps += dt; /* in 1/60 s */
    g_game_vb_last = g_game_vb;
    g_game_vb += dt;
    g_new_step30 = steps >= 1.99f;
    if (g_new_step30) {
        g_frame30++;
        steps = steps < 4.0f ? steps - 2.0f : 0.0f;
        if (steps < 0) steps = 0;
    }
    if (fps < 0) {
        const char *v = moh_cfg_str("fps", "display");
        fps = !_stricmp(v, "display") ? display_rate() : atoi(v);
        fps = fps == 30 ? 30 : fps < 60 ? 60 : fps > 360 ? 360 : fps;
        if (fps > 61) g_fine_rate = fps * 1.001 / 60.0;
        g_moh_fps = fps;
        printf("[KERNEL] frame rate: %d\n", fps);
    }
    uint32_t want = ee_rd32(ctx, 0x004EDB34u);
    if (want == (fps == 30 ? 1u : 2u)) ee_wr32(ctx, 0x004EDB34u, fps == 30 ? 2u : 1u);
    if (g_fine_rate > 0.0 && ctx->r[31].u32[0] == 0x0027E91Cu) fine_limiter(ctx);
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
    /* Returning from the entry function is ExitThread. This fiber never resumes: StartThread
     * gives the thread a new fiber. */
    t->state = TH_DORMANT;
    for (;;) moh_schedule(&t->ctx);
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
        best = moh_pick_next();
        if (best >= 0) break;

        /* Nothing ready: deliver interrupts until a handler (or an alarm) wakes a thread. */
        int cur_state = g_threads[g_cur_tid].state;
        int cur_blocked = (cur_state == TH_WAIT_SEMA || cur_state == TH_SLEEP);
        if (!cur_ctx->stop_requested) {
            if (idle_since == 0 || hle_file_reads_pending()) idle_since = now;
            if (!cur_blocked || now - idle_since < 2000u) {
                LARGE_INTEGER t0, t1;
                moh_idle_pump(cur_ctx);
                if (moh_pick_next() >= 0) continue;
                QueryPerformanceCounter(&t0);
                moh_wait_ticks(moh_until_next_event());
                QueryPerformanceCounter(&t1);
                g_idle_us += (uint64_t)((t1.QuadPart - t0.QuadPart) * 1000000 / (g_qpf.QuadPart ? g_qpf.QuadPart : 1));
                g_idle_ms = g_idle_us / 1000u;
                moh_periodic_stats();
                continue;
            }
        } else if (!cur_blocked) {
            Sleep(10);
            continue;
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
        }
        g_threads[g_cur_tid].suspended = 0;
        th_make_ready(&g_threads[g_cur_tid]);
        return;
    }
    if (best == g_cur_tid) {
        return;
    }
    int prev = g_cur_tid;
    g_threads[prev].ei = g_moh_ei;
    g_cur_tid = best;
    g_moh_ei = g_threads[best].ei;
    /* Share global kernel state across fibers */
    g_threads[best].ctx.heap_end = g_threads[prev].ctx.heap_end;
    g_threads[best].ctx.gs_imr   = g_threads[prev].ctx.gs_imr;
    g_threads[best].fiber_used = 1;

    SwitchToFiber(g_threads[best].fiber);

    /* Returned back to prev fiber */
    moh_reap_zombies();
    if (prev == 1 && cur_ctx == g_main_ctx) {
        *g_main_ctx = g_threads[1].ctx;
    }
}

static uint32_t th_status(int tid) {
    MohThread *t = &g_threads[tid];
    switch (t->state) {
        case TH_DORMANT: return THS_DORMANT;
        case TH_READY:
            if (t->suspended) return THS_SUSPEND;
            return (tid == g_cur_tid && !g_in_idle) ? THS_RUN : THS_READY;
        case TH_WAIT_SEMA:
        case TH_SLEEP:
            return t->suspended ? THS_WAITSUSPEND : THS_WAIT;
        default: return 0;
    }
}

/* Wake a thread out of SleepThread / WaitSema with the given syscall result. */
static void th_end_wait(MohThread *t, int ret) {
    t->wait_ret = ret;
    th_make_ready(t);
}

void moh_dump_syscall_stats(void);
void moh_dump_threads(void) {
    moh_dump_syscall_stats();
    printf("[THREADS] cur_tid=%d\n", g_cur_tid);
    for (int i = 1; i < MAX_EE_THREADS; i++) {
        if (g_threads[i].state != TH_FREE) {
            printf("  tid=%d state=%d prio=%d entry=0x%08X ra=0x%08X sp=0x%08X wait_sema=%d wakeups=%d susp=%d\n",
                   i, g_threads[i].state, g_threads[i].prio, g_threads[i].entry_pc,
                   g_threads[i].ctx.r[31].u32[0], g_threads[i].ctx.r[29].u32[0],
                   g_threads[i].wait_sema, g_threads[i].wakeup_cnt, g_threads[i].suspended);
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

static int sema_signal(int sid) {
    if (!valid_sid(sid)) return KE_ERROR;
    int w = -1;
    for (int i = 1; i < MAX_EE_THREADS; i++) {
        if (g_threads[i].state == TH_WAIT_SEMA && g_threads[i].wait_sema == sid &&
            (w < 0 || g_threads[i].wait_seq < g_threads[w].wait_seq)) w = i;
    }
    if (w >= 0) th_end_wait(&g_threads[w], sid);
    else if (g_semas[sid].count < g_semas[sid].max_count) g_semas[sid].count++;
    return sid;
}

/* SignalSema from HLE code outside the syscall path (SIF RPC completion). */
void moh_signal_sema(EEContext *ctx, int sid) {
    (void)ctx;
    sema_signal(sid);
}

/* INTC delivery. Interrupts raised while a handler runs are dropped (the MMIO paths that raise
 * VBLANK on register polls would otherwise re-enter the handler that polls). */
void moh_fire_intc(EEContext *ctx, uint32_t cause) {
    if (cause >= 32 || ctx->in_intc || !(g_intc_mask & (1u << cause)) || g_intc_chain[cause].n == 0) return;
    g_intc_fired[cause]++;
    ctx->in_intc = 1;
    irq_run_chain(ctx, &g_intc_chain[cause], cause);
    ctx->in_intc = 0;
}

void moh_fire_dmac(EEContext *ctx, uint32_t channel) {
    if (channel >= 16 || g_dmac_chain[channel].n == 0 || !(g_dmac_mask & (1u << channel))) return;
    if (ctx->in_intc) {
        ctx->dmac_pending |= (1u << channel);
        return;
    }
    ctx->in_intc = 1;
    uint32_t pending = (1u << channel);
    int guard = 0;
    while (pending && guard++ < 64) {
        for (uint32_t ch = 0; ch < 16; ch++) {
            if ((pending & (1u << ch))) {
                pending &= ~(1u << ch);
                if (g_dmac_mask & (1u << ch)) irq_run_chain(ctx, &g_dmac_chain[ch], ch);
            }
        }
        pending |= ctx->dmac_pending;
        ctx->dmac_pending = 0;
    }
    ctx->in_intc = 0;
}

/* Syscall statistics: MOH_SYSCALL_STATS=1 counts every syscall number (with the first caller's
 * $ra); the table is printed by moh_dump_threads (script command "state"). */
static uint32_t g_sc_count[512];
static uint32_t g_sc_first_ra[512];
static int g_sc_stats = -1;

void moh_dump_syscall_stats(void) {
    if (g_sc_stats <= 0) return;
    {
        extern void hle_sif_dump_rpc_stats(void);
        hle_sif_dump_rpc_stats();
    }
    printf("[SYSCALL-STATS] num count first_ra\n");
    for (int i = 0; i < 512; i++) {
        if (g_sc_count[i]) printf("[SYSCALL-STATS] %4d (%s0x%02X) %u ra=0x%08X\n", i - 256, i < 256 ? "-" : "",
                                  (unsigned)(i < 256 ? 256 - i : i - 256), g_sc_count[i], g_sc_first_ra[i]);
    }
    printf("[INTC-STATS] mask=0x%08X dmac_mask=0x%04X pump_vblanks=%llu fired:", g_intc_mask, g_dmac_mask,
           (unsigned long long)g_pump_vblanks);
    for (int c = 0; c < 32; c++)
        if (g_intc_fired[c]) printf(" c%d=%llu", c, (unsigned long long)g_intc_fired[c]);
    printf("\n");
    if (g_main_ctx) {
        printf("[TIMER-STATS] T0 mode=0x%X comp=0x%X  T1 mode=0x%X comp=0x%X  t1_step(0x51068C)=%u\n",
               ee_mmio_rd32(g_main_ctx, 0x10000010u), ee_mmio_rd32(g_main_ctx, 0x10000020u),
               ee_mmio_rd32(g_main_ctx, 0x10000810u), ee_mmio_rd32(g_main_ctx, 0x10000820u),
               (unsigned)ee_rd16(g_main_ctx, 0x0051068Cu));
    }
}

static int resolve_tid(int a0) { return a0 == 0 ? g_cur_tid : a0; }

/* (Re)initialise a thread's registers for StartThread / CreateThread. */
static void th_init_ctx(MohThread *t, EEContext *src, uint32_t arg) {
    t->ctx = *src; /* guest memory pointers and shared HLE state */
    memset(t->ctx.r, 0, sizeof(t->ctx.r));
    t->ctx.in_intc = 0;
    t->ctx.dmac_pending = 0;
    t->ctx.r[4].u64[0] = arg;
    t->ctx.r[28].u64[0] = t->gp;
    t->ctx.r[29].u64[0] = t->stack_top;
}

void moh_syscall(EEContext *ctx, uint32_t pc) {
    int32_t num = (int32_t)ctx->r[3].s32[0]; /* $v1 */
    uint32_t a0 = ctx->r[4].u32[0];
    uint32_t a1 = ctx->r[5].u32[0];
    uint32_t a2 = ctx->r[6].u32[0];
    uint32_t a3 = ctx->r[7].u32[0];
    (void)pc;
    ctx->syscall_count++;
    if (moh_clock_virtual()) { /* polling loops with a system call in them */
        LONGLONG now = moh_clock_now();
        if (now >= g_next_vb.QuadPart || now >= g_next_t1.QuadPart) g_moh_irq_pending = 1;
    }
    if (g_sc_stats < 0) g_sc_stats = getenv("MOH_SYSCALL_STATS") ? 1 : 0;
    if (g_sc_stats && num >= -256 && num < 256) {
        if (!g_sc_count[num + 256]++) g_sc_first_ra[num + 256] = ctx->r[31].u32[0];
    }
    /* Negative numbers are the interrupt-context ("i") entries of the same table: same
     * operation, but the kernel never switches threads inside them. */
    int isr = (num < 0) || ctx->in_intc;
    int n = num < 0 ? -num : num;
    int64_t ret = 0;

    switch (n) {
        case 0x02: /* SetGsCrt(interlace, mode, ffmd) */
            printf("[GS] SetGsCrt(interlace=%u, mode=%u, ffmd=%u)\n", a0, a1, a2);
            break;
        case 0x04: /* Exit */
            moh_write_crash_log("SYSCALL_EXIT", ctx->r[31].u32[0], a0, NULL, 0);
            exit(0);

        /* ---- interrupts ---- */
        case 0x10: /* AddIntcHandler(cause, handler, next, arg) */
            ret = (a0 < 32) ? irq_add(&g_intc_chain[a0], a1, (int32_t)a2, a3) : KE_ERROR;
            printf("[KERNEL] AddIntcHandler(cause=%u, handler=0x%08X, next=%d, arg=0x%08X) -> %d\n",
                   a0, a1, (int32_t)a2, a3, (int)ret);
            break;
        case 0x11: /* RemoveIntcHandler(cause, id) */
            ret = (a0 < 32) ? irq_remove(&g_intc_chain[a0], (int32_t)a1) : KE_ERROR;
            printf("[KERNEL] RemoveIntcHandler(cause=%u, id=%d) -> %d\n", a0, (int32_t)a1, (int)ret);
            break;
        case 0x12: /* AddDmacHandler(channel, handler, next, arg) */
            ret = (a0 < 16) ? irq_add(&g_dmac_chain[a0], a1, (int32_t)a2, a3) : KE_ERROR;
            printf("[KERNEL] AddDmacHandler(channel=%u, handler=0x%08X, next=%d, arg=0x%08X) -> %d\n",
                   a0, a1, (int32_t)a2, a3, (int)ret);
            break;
        case 0x13: /* RemoveDmacHandler(channel, id) */
            ret = (a0 < 16) ? irq_remove(&g_dmac_chain[a0], (int32_t)a1) : KE_ERROR;
            printf("[KERNEL] RemoveDmacHandler(channel=%u, id=%d) -> %d\n", a0, (int32_t)a1, (int)ret);
            break;
        case 0x14: /* _EnableIntc(cause): 1 if it was disabled, 0 if already enabled */
        case 0x1A: /* _iEnableIntc */
        case 0x15: /* _DisableIntc: 1 if it was enabled */
        case 0x1B: /* _iDisableIntc */
        case 0x16: /* _EnableDmac */
        case 0x1C: /* _iEnableDmac */
        case 0x17: /* _DisableDmac */
        case 0x1D: { /* _iDisableDmac */
            int dmac = (n == 0x16 || n == 0x17 || n == 0x1C || n == 0x1D);
            int enable = (n == 0x14 || n == 0x1A || n == 0x16 || n == 0x1C);
            uint32_t *mask = dmac ? &g_dmac_mask : &g_intc_mask;
            if (a0 >= (dmac ? 16u : 32u)) { ret = 0; break; }
            uint32_t bit = 1u << a0;
            int was = (*mask & bit) != 0;
            if (enable) *mask |= bit; else *mask &= ~bit;
            ret = enable ? !was : was;
            printf("[KERNEL] %s%s(%u) ra=0x%08X\n", enable ? "_Enable" : "_Disable", dmac ? "Dmac" : "Intc",
                   a0, ctx->r[31].u32[0]);
            break;
        }
        case 0x5C: /* EnableIntcHandler(cause, id) */
        case 0x5D: /* DisableIntcHandler */
            ret = (a0 < 32) ? irq_set_enabled(&g_intc_chain[a0], (int32_t)a1, n == 0x5C) : KE_ERROR;
            break;
        case 0x5E: /* EnableDmacHandler(channel, id) */
        case 0x5F: /* DisableDmacHandler */
            ret = (a0 < 16) ? irq_set_enabled(&g_dmac_chain[a0], (int32_t)a1, n == 0x5E) : KE_ERROR;
            break;

        /* ---- alarms ---- */
        case 0xFC: /* SetAlarm(time_hblanks, handler, common) */
        case 0xFD: /* iSetAlarm */
            ret = moh_set_alarm(a0, a1, a2);
            if (trace_sema()) {
                static int set_logs = 0;
                if (set_logs++ < 10) printf("[ALARM] set(%d) time=%u handler=0x%08X common=0x%08X -> %d in_intc=%d\n",
                                            num, a0, a1, a2, (int)ret, ctx->in_intc);
            }
            break;
        case 0xFE: /* ReleaseAlarm(id) */
        case 0xFF: /* iReleaseAlarm */
            if (a0 < MAX_EE_ALARMS && g_alarms[a0].active) { g_alarms[a0].active = 0; ret = (int64_t)a0; }
            else ret = KE_ERROR;
            break;

        /* ---- threads ---- */
        case 0x3C: { /* SetupThread(gp, stack, stack_size, args, root_func) */
            g_main_ctx = ctx;
            memset(g_threads, 0, sizeof(g_threads));
            memset(g_semas, 0, sizeof(g_semas));
            g_threads[1].tid   = 1;
            g_threads[1].prio  = 64;
            g_threads[1].init_prio = 64;
            th_make_ready(&g_threads[1]);
            g_threads[1].fiber = ConvertThreadToFiber(NULL);
            g_threads[1].fiber_used = 1;
            g_threads[1].ctx   = *ctx;
            g_cur_tid = 1;
            {
                static int irq_timer_started = 0;
                if (!irq_timer_started) {
                    irq_timer_started = 1;
                    moh_host_timing_init();
                    CreateThread(NULL, 0, moh_irq_timer_thread, NULL, 0, NULL);
                }
            }

            uint32_t stack = a1;
            uint32_t stack_size = a2;
            uint32_t sp = (stack == 0xFFFFFFFFu || stack == 0) ? (EE_RAM_SIZE - 0x1000u) : (stack + stack_size);
            g_threads[1].stack = sp - stack_size;
            g_threads[1].stack_size = stack_size;
            g_threads[1].stack_top = sp;
            g_threads[1].gp = a0;
            ret = (int64_t)(int32_t)sp;
            break;
        }
        case 0x3D: { /* SetupHeap */
            uint32_t heap_start = a0, heap_size = a1;
            ctx->heap_end = (heap_size == 0xFFFFFFFFu) ? (EE_RAM_SIZE - 0x200000u) : (heap_start + heap_size);
            ret = (int64_t)(int32_t)ctx->heap_end;
            break;
        }
        case 0x3E: /* EndOfHeap */
            ret = (int64_t)(int32_t)ctx->heap_end;
            break;
        case 0x20: { /* CreateThread(ee_thread_t *param) */
            /* ee_thread_t: status, func, stack, stack_size, gp_reg, initial_priority, current_priority, attr, option */
            if (!a0) { ret = KE_ERROR; break; }
            uint32_t func  = ee_rd32(ctx, a0 + 4);
            uint32_t stack = ee_rd32(ctx, a0 + 8);
            uint32_t stksz = ee_rd32(ctx, a0 + 12);
            uint32_t gp    = ee_rd32(ctx, a0 + 16);
            int      prio  = (int)ee_rd32(ctx, a0 + 20);
            if (prio < 0 || prio >= 128) { ret = KE_ERROR; break; }
            int tid = -1;
            for (int i = 2; i < MAX_EE_THREADS; i++) {
                if (g_threads[i].state == TH_FREE) { tid = i; break; }
            }
            if (tid < 0) { ret = KE_ERROR; break; }
            moh_reap_zombies();
            MohThread *t = &g_threads[tid];
            memset(t, 0, sizeof(*t));
            t->state      = TH_DORMANT;
            t->tid        = tid;
            t->prio       = prio;
            t->init_prio  = prio;
            t->entry_pc   = func;
            t->stack      = stack;
            t->stack_size = stksz;
            t->stack_top  = (stack + stksz) & ~15u;
            t->gp         = gp;
            t->attr       = ee_rd32(ctx, a0 + 28);
            t->option     = ee_rd32(ctx, a0 + 32);
            t->ei         = 1;
            th_init_ctx(t, ctx, 0);
            t->fiber = CreateFiber(1024 * 1024, moh_fiber_entry, t);
            printf("[KERNEL] CreateThread(func=0x%08X, sp=0x%08X, prio=%d) -> tid=%d\n", func, t->stack_top, prio, tid);
            ret = tid;
            break;
        }
        case 0x21: { /* DeleteThread(tid): only a dormant thread other than the caller */
            int tid = (int)a0;
            if (!valid_tid(tid) || tid == g_cur_tid || g_threads[tid].state != TH_DORMANT) { ret = KE_ERROR; break; }
            if (g_threads[tid].fiber) DeleteFiber(g_threads[tid].fiber);
            g_threads[tid].fiber = NULL;
            g_threads[tid].state = TH_FREE;
            ret = tid;
            break;
        }
        case 0x22: { /* StartThread(tid, arg) */
            int tid = (int)a0;
            printf("[KERNEL] StartThread(tid=%u, arg=0x%08X)\n", a0, a1);
            if (!valid_tid(tid) || g_threads[tid].state != TH_DORMANT) { ret = KE_ERROR; break; }
            MohThread *t = &g_threads[tid];
            if (t->fiber_used) { /* restart after ExitThread / TerminateThread: fresh fiber */
                if (t->fiber && t->fiber != GetCurrentFiber()) DeleteFiber(t->fiber);
                t->fiber = CreateFiber(1024 * 1024, moh_fiber_entry, t);
                t->fiber_used = 0;
            }
            t->prio = t->init_prio;
            t->wakeup_cnt = 0;
            t->suspended = 0;
            t->ei = 1;
            th_init_ctx(t, ctx, a1);
            th_make_ready(t);
            ret = tid;
            if (!isr) moh_maybe_preempt(ctx);
            break;
        }
        case 0x23: /* ExitThread */
        case 0x24: /* ExitDeleteThread */
            if (g_cur_tid == 1) {
                moh_write_crash_log("SYSCALL_EXIT_MAIN_THREAD", ctx->r[31].u32[0], 0, NULL, 0);
                exit(0);
            }
            if (n == 0x24) {
                g_threads[g_cur_tid].state = TH_FREE;
                moh_add_zombie(g_threads[g_cur_tid].fiber);
                g_threads[g_cur_tid].fiber = NULL;
            } else {
                g_threads[g_cur_tid].state = TH_DORMANT;
            }
            for (;;) moh_schedule(ctx); /* never resumes */
        case 0x25: /* TerminateThread(tid) */
        case 0x26: { /* iTerminateThread */
            int tid = (int)a0;
            if (!valid_tid(tid) || tid == g_cur_tid || g_threads[tid].state == TH_DORMANT) { ret = KE_ERROR; break; }
            g_threads[tid].state = TH_DORMANT;
            g_threads[tid].wait_sema = 0;
            g_threads[tid].suspended = 0;
            ret = tid;
            break;
        }
        case 0x29: /* ChangeThreadPriority(tid, prio) -> old priority */
        case 0x2A: { /* iChangeThreadPriority */
            int tid = resolve_tid((int)a0);
            if (!valid_tid(tid) || (int32_t)a1 < 0 || (int32_t)a1 >= 128) { ret = KE_ERROR; break; }
            MohThread *t = &g_threads[tid];
            ret = t->prio;
            t->prio = (int)a1;
            if (t->state == TH_READY) t->rq_seq = ++g_seq; /* tail of the new priority's queue */
            if (!isr) moh_maybe_preempt(ctx);
            break;
        }
        case 0x2B: /* RotateThreadReadyQueue(prio) */
        case 0x2C: { /* iRotateThreadReadyQueue */
            int prio = (int)a0;
            if (prio < 0 || prio >= 128) { ret = KE_ERROR; break; }
            int head = -1;
            for (int i = 1; i < MAX_EE_THREADS; i++) {
                MohThread *t = &g_threads[i];
                if (t->state == TH_READY && !t->suspended && t->fiber && t->prio == prio &&
                    (head < 0 || t->rq_seq < g_threads[head].rq_seq)) head = i;
            }
            if (head >= 0) g_threads[head].rq_seq = ++g_seq;
            ret = prio;
            if (!isr) moh_maybe_preempt(ctx);
            break;
        }
        case 0x2D: /* ReleaseWaitThread(tid) */
        case 0x2E: { /* iReleaseWaitThread */
            int tid = (int)a0;
            if (!valid_tid(tid) || tid == g_cur_tid ||
                (g_threads[tid].state != TH_WAIT_SEMA && g_threads[tid].state != TH_SLEEP)) { ret = KE_ERROR; break; }
            th_end_wait(&g_threads[tid], WAIT_RELEASED);
            ret = tid;
            if (!isr) moh_maybe_preempt(ctx);
            break;
        }
        case 0x2F: /* GetThreadId */
            ret = g_in_idle ? 0 : g_cur_tid;
            break;
        case 0x30: /* ReferThreadStatus(tid, ee_thread_status_t *info) */
        case 0x31: { /* iReferThreadStatus */
            int tid = resolve_tid((int)a0);
            if (!valid_tid(tid)) { ret = KE_ERROR; break; }
            MohThread *t = &g_threads[tid];
            uint32_t st = th_status(tid);
            if (a1) {
                /* status, func, stack, stack_size, gp_reg, initial_priority, current_priority,
                 * attr, option, waitType, waitId, wakeupCount */
                ee_wr32(ctx, a1 + 0, st);
                ee_wr32(ctx, a1 + 4, t->entry_pc);
                ee_wr32(ctx, a1 + 8, t->stack);
                ee_wr32(ctx, a1 + 12, t->stack_size);
                ee_wr32(ctx, a1 + 16, t->gp);
                ee_wr32(ctx, a1 + 20, (uint32_t)t->init_prio);
                ee_wr32(ctx, a1 + 24, (uint32_t)t->prio);
                ee_wr32(ctx, a1 + 28, t->attr);
                ee_wr32(ctx, a1 + 32, t->option);
                ee_wr32(ctx, a1 + 36, t->state == TH_SLEEP ? 1u : t->state == TH_WAIT_SEMA ? 2u : 0u);
                ee_wr32(ctx, a1 + 40, t->state == TH_WAIT_SEMA ? (uint32_t)t->wait_sema : 0u);
                ee_wr32(ctx, a1 + 44, (uint32_t)t->wakeup_cnt);
            }
            ret = st;
            break;
        }
        case 0x32: { /* SleepThread */
            MohThread *t = &g_threads[g_cur_tid];
            if (t->wakeup_cnt > 0) {
                t->wakeup_cnt--;
                ret = g_cur_tid;
            } else if (isr) {
                ret = KE_ERROR;
            } else {
                t->state = TH_SLEEP;
                t->wait_ret = g_cur_tid;
                moh_schedule(ctx);
                ret = t->wait_ret;
            }
            break;
        }
        case 0x33: /* WakeupThread(tid) */
        case 0x34: { /* iWakeupThread */
            int tid = (int)a0;
            if (!valid_tid(tid) || g_threads[tid].state == TH_DORMANT || (num > 0 && tid == g_cur_tid && !g_in_idle)) {
                ret = KE_ERROR; break;
            }
            MohThread *t = &g_threads[tid];
            if (t->state == TH_SLEEP) {
                th_end_wait(t, tid);
                if (!isr) moh_maybe_preempt(ctx);
            } else {
                t->wakeup_cnt++;
            }
            ret = tid;
            break;
        }
        case 0x35: /* CancelWakeupThread(tid) -> pending wakeup count */
        case 0x36: { /* iCancelWakeupThread */
            int tid = resolve_tid((int)a0);
            if (!valid_tid(tid)) { ret = KE_ERROR; break; }
            ret = g_threads[tid].wakeup_cnt;
            g_threads[tid].wakeup_cnt = 0;
            break;
        }
        case 0x37: /* SuspendThread(tid) */
        case 0x38: { /* iSuspendThread */
            int tid = (int)a0;
            if (!valid_tid(tid) || tid == g_cur_tid || g_threads[tid].state == TH_DORMANT) { ret = KE_ERROR; break; }
            g_threads[tid].suspended = 1;
            ret = tid;
            break;
        }
        case 0x39: /* ResumeThread(tid) */
        case 0x3A: { /* iResumeThread */
            int tid = (int)a0;
            if (!valid_tid(tid) || !g_threads[tid].suspended) { ret = KE_ERROR; break; }
            g_threads[tid].suspended = 0;
            if (g_threads[tid].state == TH_READY) g_threads[tid].rq_seq = ++g_seq;
            ret = tid;
            if (!isr) moh_maybe_preempt(ctx);
            break;
        }

        /* ---- semaphores ---- */
        case 0x40: { /* CreateSema(ee_sema_t *): count, max_count, init_count, wait_threads, attr, option */
            if (!a0) { ret = KE_ERROR; break; }
            int max_c  = (int)ee_rd32(ctx, a0 + 4);
            int init_c = (int)ee_rd32(ctx, a0 + 8);
            if (init_c < 0) { ret = KE_ERROR; break; }
            int sid = -1;
            for (int i = 1; i < MAX_EE_SEMAS; i++) {
                if (!g_semas[i].in_use) { sid = i; break; }
            }
            if (sid > 0) {
                g_semas[sid].in_use     = 1;
                g_semas[sid].count      = init_c;
                g_semas[sid].max_count  = max_c > 0 ? max_c : 1;
                g_semas[sid].init_count = init_c;
                g_semas[sid].attr       = ee_rd32(ctx, a0 + 16);
                g_semas[sid].option     = ee_rd32(ctx, a0 + 20);
            }
            ret = sid;
            break;
        }
        case 0x41: /* DeleteSema(sid): waiting threads wake with an error */
        case 0x49: { /* iDeleteSema */
            int sid = (int)a0;
            if (!valid_sid(sid)) { ret = KE_ERROR; break; }
            int woke = 0;
            for (int i = 1; i < MAX_EE_THREADS; i++) {
                if (g_threads[i].state == TH_WAIT_SEMA && g_threads[i].wait_sema == sid) {
                    th_end_wait(&g_threads[i], WAIT_RELEASED);
                    woke = 1;
                }
            }
            g_semas[sid].in_use = 0;
            ret = sid;
            if (woke && !isr) moh_maybe_preempt(ctx);
            break;
        }
        case 0x42: /* SignalSema(sid) */
        case 0x43: { /* iSignalSema */
            if (trace_sema() && a0 < MAX_EE_SEMAS) {
                static int sig_logs[MAX_EE_SEMAS];
                if (sig_logs[a0]++ < 3)
                    printf("[SEMA] %sSignalSema(%u) tid=%d ra=0x%08X count=%d\n", num < 0 ? "i" : "",
                           a0, g_cur_tid, ctx->r[31].u32[0], g_semas[a0].count);
            }
            ret = sema_signal((int)a0);
            if (ret >= 0 && !isr) moh_maybe_preempt(ctx);
            break;
        }
        case 0x44: { /* WaitSema(sid) */
            int sid = (int)a0;
            if (!valid_sid(sid)) { ret = KE_ERROR; break; }
            if (g_semas[sid].count > 0) {
                g_semas[sid].count--;
                ret = sid;
            } else if (isr) {
                ret = KE_ERROR;
            } else {
                /* Block. When no thread is ready, moh_schedule delivers interrupts until a
                 * handler signals this semaphore. Never fall through holding nothing: two
                 * threads inside one critical section corrupt the game's lists. */
                MohThread *t = &g_threads[g_cur_tid];
                t->state = TH_WAIT_SEMA;
                t->wait_sema = sid;
                t->wait_seq = ++g_seq;
                t->wait_ret = sid;
                moh_schedule(ctx);
                ret = t->wait_ret;
            }
            break;
        }
        case 0x45: /* PollSema(sid) */
        case 0x46: /* iPollSema */
            if (valid_sid((int)a0) && g_semas[a0].count > 0) {
                g_semas[a0].count--;
                ret = (int64_t)(int32_t)a0;
            } else {
                ret = KE_ERROR;
            }
            break;
        case 0x47: /* ReferSemaStatus(sid, ee_sema_t *info) */
        case 0x48: /* iReferSemaStatus */
            if (valid_sid((int)a0)) {
                if (a1) {
                    int waiters = 0;
                    for (int i = 1; i < MAX_EE_THREADS; i++)
                        if (g_threads[i].state == TH_WAIT_SEMA && g_threads[i].wait_sema == (int)a0) waiters++;
                    ee_wr32(ctx, a1 + 0, (uint32_t)g_semas[a0].count);
                    ee_wr32(ctx, a1 + 4, (uint32_t)g_semas[a0].max_count);
                    ee_wr32(ctx, a1 + 8, (uint32_t)g_semas[a0].init_count);
                    ee_wr32(ctx, a1 + 12, (uint32_t)waiters);
                    ee_wr32(ctx, a1 + 16, g_semas[a0].attr);
                    ee_wr32(ctx, a1 + 20, g_semas[a0].option);
                }
                ret = (int64_t)(int32_t)a0;
            } else {
                ret = KE_ERROR;
            }
            break;

        /* ---- misc ---- */
        case 0x64: /* FlushCache */
        case 0x68: /* iFlushCache */
            break;
        case 0x70: /* GsGetIMR */
            ctx->r[2].u64[0] = ctx->gs_imr;
            return;
        case 0x71: /* GsPutIMR */
            ret = (int64_t)ctx->gs_imr;
            ctx->gs_imr = ctx->r[4].u64[0];
            break;
        case 0x6B: /* sceSifStopDma */
            break;
        case 0x73: /* SetVSyncFlag(flag_ptr, csr_ptr) */
            break;
        case 0x76: /* sceSifDmaStat(id): < 0 = transfer finished (HLE transfers complete at once) */
            ret = -1;
            break;
        case 0x77: { /* sceSifSetDma(desc, count) -> transfer id, 0 if the queue is full */
            extern void iop_ee_set_dma(EEContext *ctx, uint32_t list, uint32_t count);
            iop_ee_set_dma(ctx, a0, a1); /* EE -> IOP RAM (hle/iop.c) */
            ret = 1;
            break;
        }
        case 0x78: /* sceSifSetDChain */
            break;
        case 0x79: { /* SifSetReg */
            ctx->sif_regs[a0 & 0x1Fu] = a1;
            ret = 1;
            break;
        }
        case 0x7A: { /* SifGetReg */
            uint32_t val = ctx->sif_regs[a0 & 0x1Fu];
            if (a0 == 0x80000000u || a0 == 0x80000003u || a0 == 0x80000004u || a0 == 4u) {
                val |= 0x60000u;
            }
            ret = (int64_t)(int32_t)val;
            break;
        }
        case 0x7C: { /* Deci2Call(req, param) */
            if (a0 == 16 && a1) {
                uint32_t p0 = ee_rd32(ctx, a1);
                if (p0 && ee_ptr(ctx, p0)) {
                    printf("[PS2-LOG] %.*s", 256, (const char *)ee_ptr(ctx, p0));
                }
                ret = 0;
            } else {
                ret = KE_ERROR;
            }
            break;
        }
        case 0x7F: /* GetMemorySize */
            ret = (int64_t)EE_RAM_SIZE;
            break;
        default: {
            static uint8_t warned[512];
            if (num >= -256 && num < 256 && !warned[num + 256]++) {
                printf("[KERNEL] unimplemented syscall %d (0x%X) ra=0x%08X a0=0x%08X a1=0x%08X -> 0\n",
                       num, (unsigned)n, ctx->r[31].u32[0], a0, a1);
            }
            break;
        }
    }
    ctx->r[2].s64[0] = ret;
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

/* libkernel's iWakeupThread (0x0049BF18) and iRotateThreadReadyQueue (0x0049BFB0). The PS2 kernel
 * refuses iWakeupThread on the interrupted thread, so libkernel passes that case to a helper
 * thread created by _InitSys. _InitSys is bypassed here, and without the helper the wrapper
 * returned -1: when the alarm of THREAD_yieldticks (0x00355860) expired between its SetAlarm and
 * SleepThread, the wakeup was lost and the thread slept forever. moh_syscall counts a wakeup of
 * the running thread, so the raw system calls do what the helper would. */
void hle_iWakeupThread(EEContext *ctx) {
    if ((int)ctx->r[4].u32[0] == g_cur_tid && !g_in_idle) g_self_wakes++;
    ctx->r[3].s64[0] = -0x34;
    moh_syscall(ctx, 0x0049BF18u);
}
void hle_iRotateThreadReadyQueue(EEContext *ctx) {
    ctx->r[3].s64[0] = -0x2C;
    moh_syscall(ctx, 0x0049BFB0u);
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
    /* The guest stack grows down: entries of this fiber whose jmp_buf lies below the new one
     * belong to frames that have returned. Drop them, so a long-lived outer frame (the top-level
     * Lua pcall) is not pushed out of the ring by dead ones. */
    for (int i = 0; i < MAX_SETJMP; i++)
        if (g_setjmp[i].fiber == fiber && g_setjmp[i].guest_buf < guest_buf) g_setjmp[i].guest_buf = 0, g_setjmp[i].fiber = NULL;
    for (int i = 0; i < MAX_SETJMP; i++) {
        if (!g_setjmp[i].fiber) { g_setjmp_next = i; break; }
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
    /* No host frame: returning would resume luaD_throw with the guest registers already restored. */
    fprintf(stderr, "FATAL: guest longjmp(buf=0x%08X) without a registered setjmp frame (ra=0x%08X)\n",
            buf, ctx->r[31].u32[0]);
    moh_write_crash_log("LONGJMP_NO_FRAME", ctx->r[31].u32[0], buf, NULL, 0);
    exit(2);
}
