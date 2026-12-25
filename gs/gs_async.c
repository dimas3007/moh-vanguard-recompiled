/* Asynchronous VU1 and GS: VIF1 + VU1 and the software rasterizer run on their own host threads.
 *
 * Why: on a PS2 the VU1 and the GS work while the EE runs on, and the game's frame limiter
 * (0x0012ED38) counts VBLANKs from the end of the frame's render call. With both running inside
 * the GIF/VIF1 DMA kick on the game thread, the VBLANKs that pass meanwhile are delivered
 * before the limiter takes its snapshot, and the limiter then waits two more VBLANKs: a frame
 * took VU1 + raster + max(EE work, 33 ms) instead of max(EE, VU1, raster, 33 ms).
 *
 * Model: a pipeline of two FIFOs in EE program order.
 *   EE thread  -> VU1 thread: complete VIF1 commands (PATH1 + PATH2), GIF DMA data (PATH3) and
 *                             privileged register writes; the data is copied at kick time, so the
 *                             game may reuse its buffers at once.
 *   VU1 thread -> GS thread:  the GIF packets VU1 (XGKICK) and DIRECT produce, with the PATH3 data
 *                             and register writes (DISPFB2 takes the presented snapshot)
 *                             in their places between them.
 * VIF1 command decoding (register values, i-bit interrupts and the PATH3 uploads their handler
 * starts) stays on the EE thread: see gs/vif1.c. What the EE reads back:
 *   CSR.SIGNAL / CSR.FINISH, SIGLBLID: set by the GS thread when it reaches the SIGNAL / FINISH /
 *     LABEL register write (FINISH after all earlier primitives are drawn). Writing 1 to the CSR
 *     bit clears it at once.
 *   CSR.VSINT / CSR.FIELD: from the guest VBLANK clock (moh_vblank_index), not from the GS.
 *   VRAM (TRXDIR = 1, read by VIF1 DMA with DIR = 0): gs_local_to_host drains both FIFOs first.
 *   VU1 code/data at 0x11008000: vu1_async_sync drains the VU1 FIFO first.
 * GS interrupts (INTC cause 0) are not raised: the game masks all of them in IMR (0xFF00).
 *
 * Both threads run the synchronous entry points with the game thread's MXCSR (round toward zero,
 * FTZ, DAZ), so the output is unchanged. The GS thread is the producer of the banded rasterizer
 * threads in gs.c, which take over its rounding mode.
 *
 * Back-pressure: at most MOH_GS_MAX_FLIPS DISPFB2 writes may be on their way to the GS, so the
 * EE runs at most about one frame ahead (as on hardware, where EAGL waits for the previous
 * frame's DMA before it flips); the FIFO size is a second limit.
 *
 * MOH_GS_ASYNC=0 runs everything on the game thread, MOH_VU1_ASYNC=0 only VIF1/VU1.
 * MOH_GS_ASYNC_LOG=1 prints the busy and CPU time of both threads for every flip. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdatomic.h>
#include <x86intrin.h>
#include "gs.h"

void gs_gif_feed_sync(const uint8_t *data, uint32_t qwc);                      /* gs/gs.c */
uint32_t gs_gif_feed_packet_sync(const uint8_t *data, uint32_t max_qwc);
void gs_priv_wr64_sync(uint32_t phys, uint64_t val);
void gs_local_to_host_sync(uint8_t *dst, uint32_t qwc);
void vif1_run_back(const uint32_t *words, uint32_t count);                     /* gs/vif1.c */
void ee_fpu_set_host_mode(void);

#define GQ_SIZE           (32u << 20)   /* bytes per FIFO (power of two) */
#define GQ_WAKE_BYTES     (64u << 10)
#define GQ_MAX_QWC        (GQ_SIZE / 64u)
enum { GQ_WRAP, GQ_FEED, GQ_PACKET, GQ_PRIV, GQ_VIF };
typedef struct { uint32_t type, qwc, phys, words; uint64_t val, pad; } GqHdr; /* 32 bytes */

/* Single-producer single-consumer FIFO. Positions are monotonic byte counts. A level frame queues
 * thousands of small packets, so the lock and the condition variables are only used when a side
 * sleeps; the sequentially consistent sleeper counts close the race between "nothing to do" and
 * "going to sleep". */
typedef struct {
    uint8_t *buf;
    _Atomic uint64_t wr;              /* producer */
    char pad1[56];
    _Atomic uint64_t rd;              /* consumer */
    char pad2[56];
    _Atomic int consumer_sleeps, waiters;
    SRWLOCK lock;
    CONDITION_VARIABLE cv_data, cv_space;
    HANDLE thread;
} Fifo;
static Fifo g_vuq = { .lock = SRWLOCK_INIT, .cv_data = CONDITION_VARIABLE_INIT, .cv_space = CONDITION_VARIABLE_INIT };
static Fifo g_gsq = { .lock = SRWLOCK_INIT, .cv_data = CONDITION_VARIABLE_INIT, .cv_space = CONDITION_VARIABLE_INIT };

static int g_async = -1, g_vu_async = 0;
static int g_log;
static int g_max_flips = 1;           /* MOH_GS_MAX_FLIPS, 1..4 */
static _Atomic int g_flips;           /* DISPFB2 writes issued by the EE and not yet done by the GS */
static uint64_t g_wait_us, g_waits;   /* time the game thread blocked on the FIFOs */
static LONGLONG g_qpf;
static _Thread_local int t_vu_thread; /* 1 on the VU1 thread */

static LONGLONG qpc(void) { LARGE_INTEGER t; QueryPerformanceCounter(&t); return t.QuadPart; }

static void note_wait(LONGLONG t0) {
    g_wait_us += (uint64_t)((qpc() - t0) * 1000000 / g_qpf);
    g_waits++;
}

/* Frame pacing: the time between finished frames and from reading the input to the finished frame. */
static LONGLONG g_input_time, g_flip_input[8];
static uint32_t g_flip_issued, g_flip_done;
static float g_pace_ms[4096], g_lat_ms[4096];
static _Atomic uint32_t g_pace_n;

void gs_async_note_input(void) { g_input_time = qpc(); }

static void note_flip_done(void) {
    static LONGLONG last;
    LONGLONG now = qpc(), in = g_flip_input[g_flip_done++ & 7u];
    uint32_t n = atomic_load(&g_pace_n);
    if (last && n < 4096u) {
        g_pace_ms[n] = (float)((double)(now - last) * 1000.0 / (double)g_qpf);
        g_lat_ms[n] = in ? (float)((double)(now - in) * 1000.0 / (double)g_qpf) : 0.0f;
        atomic_store(&g_pace_n, n + 1u);
    }
    last = now;
}

static int cmp_float(const void *a, const void *b) {
    float x = *(const float *)a, y = *(const float *)b;
    return (x > y) - (x < y);
}

/* Print the percentiles since the last call and start over. */
void gs_async_pace_report(void) {
    static float t[2][4096];
    uint32_t n = atomic_load(&g_pace_n);
    memcpy(t[0], g_pace_ms, n * sizeof(float));
    memcpy(t[1], g_lat_ms, n * sizeof(float));
    atomic_store(&g_pace_n, 0);
    if (!n) return;
    for (int k = 0; k < 2; k++) {
        qsort(t[k], n, sizeof(float), cmp_float);
        printf("[PERF] %s ms: p5 %.1f  p50 %.1f  p95 %.1f  p99 %.1f  max %.1f (%u frames)\n", k ? "input to finished frame" : "frame interval",
               t[k][n / 20], t[k][n / 2], t[k][n * 19u / 20], t[k][n * 99u / 100], t[k][n - 1], n);
    }
}

static void fifo_notify_waiters(Fifo *q) {
    if (!atomic_load(&q->waiters)) return;
    AcquireSRWLockExclusive(&q->lock);
    ReleaseSRWLockExclusive(&q->lock);
    WakeAllConditionVariable(&q->cv_space);
}

static void fifo_wake_consumer(Fifo *q) {
    if (!atomic_load(&q->consumer_sleeps)) return;
    AcquireSRWLockExclusive(&q->lock);
    ReleaseSRWLockExclusive(&q->lock);
    WakeConditionVariable(&q->cv_data);
}

/* Block the calling thread until the consumer has passed position `target`. */
static void fifo_wait_drain(Fifo *q, uint64_t target) {
    if (atomic_load(&q->rd) >= target) return;
    fifo_wake_consumer(q);
    AcquireSRWLockExclusive(&q->lock);
    atomic_fetch_add(&q->waiters, 1);
    while (atomic_load(&q->rd) < target) SleepConditionVariableSRW(&q->cv_space, &q->lock, INFINITE, 0);
    atomic_fetch_sub(&q->waiters, 1);
    ReleaseSRWLockExclusive(&q->lock);
}

/* Append one record (header + payload); blocks while the FIFO is full. qwc <= GQ_MAX_QWC. */
static void fifo_push(Fifo *q, uint32_t type, const void *data, uint32_t qwc, uint32_t phys, uint32_t words, uint64_t val) {
    uint32_t bytes = ((uint32_t)sizeof(GqHdr) + qwc * 16u + 31u) & ~31u;
    uint64_t wr = atomic_load_explicit(&q->wr, memory_order_relaxed);
    uint32_t pos = (uint32_t)(wr & (GQ_SIZE - 1u));
    uint32_t skip = GQ_SIZE - pos < bytes ? GQ_SIZE - pos : 0u; /* the record does not fit before the end */
    if (wr + skip + bytes - atomic_load(&q->rd) > GQ_SIZE) {
        LONGLONG t0 = qpc();
        fifo_wait_drain(q, wr + skip + bytes - GQ_SIZE);
        if (!t_vu_thread) note_wait(t0);
    }
    if (skip) {
        GqHdr *w = (GqHdr *)(q->buf + pos);
        w->type = GQ_WRAP;
        w->qwc = skip;
        wr += skip;
    }
    GqHdr *h = (GqHdr *)(q->buf + (uint32_t)(wr & (GQ_SIZE - 1u)));
    h->type = type;
    h->qwc = qwc;
    h->phys = phys;
    h->words = words;
    h->val = val;
    if (qwc) memcpy(h + 1, data, (size_t)qwc * 16u);
    atomic_store(&q->wr, wr + bytes); /* publishes the record */
    /* The VU1 thread emits thousands of small packets per frame, slower than the GS draws them. A
     * sleeping GS thread is only woken for GQ_WAKE_BYTES of them (or a register write), otherwise
     * it would wake, or spin, once per packet. The VU1 thread wakes it before it goes idle. */
    if (!t_vu_thread || type == GQ_PRIV || wr + bytes - atomic_load(&q->rd) >= GQ_WAKE_BYTES) fifo_wake_consumer(q);
}

static void gs_consume(const GqHdr *h) {
    switch (h->type) {
        case GQ_FEED:   gs_gif_feed_sync((const uint8_t *)(h + 1), h->qwc); break;
        case GQ_PACKET: gs_gif_feed_packet_sync((const uint8_t *)(h + 1), h->qwc); break;
        default:
            gs_priv_wr64_sync(h->phys, h->val);
            if (h->phys == 0x12000090u) {
                note_flip_done();
                atomic_fetch_sub(&g_flips, 1);
                fifo_notify_waiters(&g_gsq);
            }
            break;
    }
}

static void vu_consume(const GqHdr *h) {
    if (h->type == GQ_VIF) vif1_run_back((const uint32_t *)(h + 1), h->words);
    else fifo_push(&g_gsq, h->type, h + 1, h->qwc, h->phys, 0, h->val);
}

static DWORD WINAPI fifo_thread(LPVOID param) {
    Fifo *q = (Fifo *)param;
    int vu = (q == &g_vuq);
    void (*consume)(const GqHdr *) = vu ? vu_consume : gs_consume;
    uint64_t rd = 0;
    LONGLONG busy = 0, idle = 0, t0 = qpc(), start = t0;
    ULONG64 cyc0 = 0, tsc0 = __rdtsc();
    t_vu_thread = vu;
    ee_fpu_set_host_mode();
    for (;;) {
        if (vu && atomic_load(&q->wr) == rd) fifo_wake_consumer(&g_gsq);
        for (int spin = 0; spin < 200 && atomic_load(&q->wr) == rd; spin++) YieldProcessor();
        if (atomic_load(&q->wr) == rd) {
            AcquireSRWLockExclusive(&q->lock);
            atomic_store(&q->consumer_sleeps, 1);
            while (atomic_load(&q->wr) == rd) SleepConditionVariableSRW(&q->cv_data, &q->lock, INFINITE, 0);
            atomic_store(&q->consumer_sleeps, 0);
            ReleaseSRWLockExclusive(&q->lock);
        }
        LONGLONG t1 = qpc();
        idle += t1 - t0;
        for (uint64_t end = atomic_load(&q->wr); rd < end; ) {
            const GqHdr *h = (const GqHdr *)(q->buf + (uint32_t)(rd & (GQ_SIZE - 1u)));
            if (h->type == GQ_WRAP) {
                rd += h->qwc;
            } else {
                int flip = (h->type == GQ_PRIV && h->phys == 0x12000090u);
                consume(h);
                rd += ((uint32_t)sizeof(GqHdr) + h->qwc * 16u + 31u) & ~31u;
                if (flip && g_log) {
                    t0 = qpc();
                    busy += t0 - t1;
                    t1 = t0;
                    ULONG64 cyc = 0; /* time on a CPU: not inflated by other processes */
                    QueryThreadCycleTime(GetCurrentThread(), &cyc);
                    double per_ms = (double)(__rdtsc() - tsc0) * (double)g_qpf / ((double)(t0 - start + 1) * 1000.0);
                    printf("[GSQ] %s flip: busy %.1f ms idle %.1f ms cpu %.1f ms t=%.1f\n", vu ? "VU" : "GS", (double)busy * 1000.0 / (double)g_qpf,
                           (double)idle * 1000.0 / (double)g_qpf, (double)(cyc - cyc0) / per_ms, (double)t0 * 1000.0 / (double)g_qpf);
                    cyc0 = cyc;
                    busy = idle = 0;
                }
            }
            atomic_store(&q->rd, rd);
            fifo_notify_waiters(q);
        }
        t0 = qpc();
        busy += t0 - t1;
    }
    return 0;
}

static int fifo_start(Fifo *q) {
    q->buf = (uint8_t *)VirtualAlloc(NULL, GQ_SIZE, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    HANDLE h = q->buf ? CreateThread(NULL, 0, fifo_thread, q, 0, NULL) : NULL;
    q->thread = h; /* kept open for gs_async_cpu_ms */
    return h != NULL;
}

/* First use is on the game thread (boot code), before either worker exists. */
static int gs_async_on(void) {
    if (g_async < 0) {
        const char *e = getenv("MOH_GS_ASYNC"), *v = getenv("MOH_VU1_ASYNC");
        LARGE_INTEGER f;
        QueryPerformanceFrequency(&f);
        g_qpf = f.QuadPart;
        g_log = getenv("MOH_GS_ASYNC_LOG") ? 1 : 0;
        const char *m = getenv("MOH_GS_MAX_FLIPS");
        if (m && atoi(m) >= 1 && atoi(m) <= 4) g_max_flips = atoi(m);
        g_async = (!e || atoi(e) != 0) && fifo_start(&g_gsq);
        g_vu_async = g_async && (!v || atoi(v) != 0) && fifo_start(&g_vuq);
        printf("[GS] rasterizer on the %s, VU1 on the %s\n", g_async ? "GS thread" : "game thread", g_vu_async ? "VU1 thread" : "game thread");
    }
    return g_async;
}

/* Queue GIF data or a register write in program order. On the VU1 thread the next stage is the GS;
 * on the EE it is the VU1 thread, if there is one. */
static void ee_push(uint32_t type, const uint8_t *data, uint32_t qwc, uint32_t phys, uint64_t val) {
    Fifo *q = (g_vu_async && !t_vu_thread) ? &g_vuq : &g_gsq;
    if (type == GQ_PRIV && phys == 0x12000090u) {
        if (atomic_load(&g_flips) >= g_max_flips) {
            LONGLONG t0 = qpc();
            AcquireSRWLockExclusive(&g_gsq.lock);
            atomic_fetch_add(&g_gsq.waiters, 1);
            while (atomic_load(&g_flips) >= g_max_flips) SleepConditionVariableSRW(&g_gsq.cv_space, &g_gsq.lock, INFINITE, 0);
            atomic_fetch_sub(&g_gsq.waiters, 1);
            ReleaseSRWLockExclusive(&g_gsq.lock);
            note_wait(t0);
        }
        atomic_fetch_add(&g_flips, 1);
        g_flip_input[g_flip_issued++ & 7u] = g_input_time;
    }
    fifo_push(q, type, data, qwc, phys, 0, val);
}

void gs_gif_feed(const uint8_t *data, uint32_t qwc) {
    if (!qwc) return;
    if (!gs_async_on()) { gs_gif_feed_sync(data, qwc); return; }
    if (qwc > GQ_MAX_QWC) { /* 8 MB in one transfer (GS memory is 4 MB): drain, then run it here */
        if (t_vu_thread) fifo_wait_drain(&g_gsq, atomic_load(&g_gsq.wr));
        else gs_async_sync();
        gs_gif_feed_sync(data, qwc);
        return;
    }
    ee_push(GQ_FEED, data, qwc, 0, 0);
}

/* PATH1: callers pass the packet length (vu1_gif_packet_len, at most 1024); the GS stops at EOP. */
uint32_t gs_gif_feed_packet(const uint8_t *data, uint32_t max_qwc) {
    if (!gs_async_on()) return gs_gif_feed_packet_sync(data, max_qwc);
    if (max_qwc) ee_push(GQ_PACKET, data, max_qwc, 0, 0);
    return max_qwc;
}

/* ---- VIF1 / VU1 thread ---- */
int vu1_async_on(void) { gs_async_on(); return g_vu_async; }

void vu1_async_vif(const uint32_t *words, uint32_t count) {
    if (count > GQ_MAX_QWC * 4u) { /* cannot be queued: drain, then run it here (its GIF output is queued as usual) */
        vu1_async_sync();
        vif1_run_back(words, count);
        return;
    }
    if (count) fifo_push(&g_vuq, GQ_VIF, words, (count + 3u) / 4u, 0, count, 0);
}

void vu1_async_sync(void) {
    if (g_vu_async && !t_vu_thread) fifo_wait_drain(&g_vuq, atomic_load(&g_vuq.wr));
}

/* ---- Privileged registers, EE side ---- */
extern volatile LONG   g_gs_events;      /* gs/gs.c */
extern volatile LONG64 g_gs_siglblid;
static uint64_t g_vsint_seen;            /* VBLANK index when the game last cleared CSR.VSINT */

uint64_t gs_priv_rd64(uint32_t phys) {
    if (phys == 0x12001000u) { /* CSR: REV 0x1B, ID 0x55, FIFO empty, FIELD, VSINT, FINISH, SIGNAL */
        uint64_t vb = moh_vblank_index();
        return 0x551B4000ull | ((vb & 1u) << 13) | (vb != g_vsint_seen ? 8u : 0u) | (uint32_t)(g_gs_events & 3);
    }
    if (phys == 0x12001080u) return (uint64_t)g_gs_siglblid;
    return 0;
}

void gs_priv_wr64(uint32_t phys, uint64_t val) {
    if (phys == 0x12001000u) { /* CSR: event bits are cleared by writing 1; only RESET reaches the GS */
        if (val & 0x208u) g_vsint_seen = moh_vsint_cleared();
        if (val & 0x203u) InterlockedAnd(&g_gs_events, ~(LONG)((val & 0x200u) ? 3u : (val & 3u)));
        if (!(val & 0x200u)) return;
    } else if (phys == 0x12001080u) {
        InterlockedExchange64(&g_gs_siglblid, (LONG64)val);
        return;
    }
    if (gs_async_on()) ee_push(GQ_PRIV, NULL, 0, phys, val);
    else gs_priv_wr64_sync(phys, val);
}

/* Wait until the GS has processed everything queued so far (screenshots, read-back). */
void gs_async_sync(void) {
    if (g_async <= 0) return;
    vu1_async_sync();
    fifo_wait_drain(&g_gsq, atomic_load(&g_gsq.wr));
}

void gs_local_to_host(uint8_t *dst, uint32_t qwc) {
    if (gs_async_on()) {
        LONGLONG t0 = qpc();
        gs_async_sync(); /* the EE thread is the only source: both workers stay idle until we return */
        note_wait(t0);
    }
    gs_local_to_host_sync(dst, qwc);
}

/* Game-thread time spent waiting for the VU1/GS threads (perf script command). */
void gs_async_wait_stats(uint64_t *us, uint64_t *count) {
    if (us) *us = g_wait_us;
    if (count) *count = g_waits;
}

static double thread_ms(HANDLE h) {
    FILETIME c, e, k, u;
    if (!h || !GetThreadTimes(h, &c, &e, &k, &u)) return 0.0;
    return (double)((((uint64_t)k.dwHighDateTime << 32) | k.dwLowDateTime) + (((uint64_t)u.dwHighDateTime << 32) | u.dwLowDateTime)) / 10000.0;
}
void gs_async_cpu_ms(double *gs_ms, double *vu_ms) {
    if (gs_ms) *gs_ms = thread_ms(g_gsq.thread);
    if (vu_ms) *vu_ms = thread_ms(g_vuq.thread);
}
