/* Asynchronous GS: the software rasterizer runs on its own host thread.
 *
 * Why: on a PS2 the GS draws while the EE runs on, and the game's frame limiter (0x0012ED38)
 * counts VBLANKs from the end of the frame's render call. With the rasterizer running inside
 * the GIF/VIF1 DMA kick on the game thread, the VBLANKs that pass during the raster are
 * delivered before the limiter takes its snapshot, and the limiter then waits two more VBLANKs:
 * a frame took raster + max(EE work, 33 ms) instead of max(raster, EE work, 33 ms). In the main
 * menu that was 18-19 frames/s with ~18 ms per frame spent spinning in the limiter, in level
 * 1_1 7.3 frames/s with the same spin.
 *
 * Model: everything the GS sees goes through one FIFO in EE program order: GIF packets (PATH1
 * VU1 XGKICK, PATH2 VIF1 DIRECT, PATH3 GIF DMA; the data is copied at kick time, so the game may
 * reuse its buffers at once) and privileged register writes (DISPFB2 takes the presented
 * snapshot, CSR reset). What the EE reads back:
 *   CSR.SIGNAL / CSR.FINISH, SIGLBLID: set by the GS thread when it reaches the SIGNAL / FINISH /
 *     LABEL register write (FINISH after all earlier primitives are drawn). Writing 1 to the CSR
 *     bit clears it at once.
 *   CSR.VSINT / CSR.FIELD: from the guest VBLANK clock (moh_vblank_index), not from the GS.
 *   VRAM (TRXDIR = 1, read by VIF1 DMA with DIR = 0): gs_local_to_host drains the FIFO first.
 * GS interrupts (INTC cause 0) are not raised: the game masks all of them in IMR (0xFF00).
 * The worker thread runs the existing synchronous entry points (gs_gif_feed_sync,
 * gs_gif_feed_packet_sync, gs_priv_wr64_sync) with the game thread's MXCSR (round toward zero,
 * FTZ, DAZ), so the rasterizer output is unchanged. It is the producer of the banded rasterizer
 * threads in gs.c, which take over its rounding mode.
 *
 * Back-pressure: at most MOH_GS_MAX_FLIPS DISPFB2 writes may wait in the FIFO, so the EE runs at
 * most about one frame ahead of the GS (as on hardware, where EAGL waits for the previous
 * frame's DMA before it flips); the FIFO size is a second limit.
 *
 * MOH_GS_ASYNC=0 runs the rasterizer on the game thread as before. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdatomic.h>
#include "gs.h"

/* Synchronous implementations (gs/gs.c). */
void gs_gif_feed_sync(const uint8_t *data, uint32_t qwc);
uint32_t gs_gif_feed_packet_sync(const uint8_t *data, uint32_t max_qwc);
void gs_priv_wr64_sync(uint32_t phys, uint64_t val);
void ee_fpu_set_host_mode(void);

#define GQ_SIZE           (64u << 20)   /* FIFO bytes (power of two) */
#define MOH_GS_MAX_FLIPS  1
enum { GQ_FEED = 1, GQ_PACKET = 2, GQ_PRIV = 3, GQ_WRAP = 4 };
typedef struct { uint32_t type, qwc, phys, pad; uint64_t val, pad2; } GqHdr; /* 32 bytes */

static int g_async = -1;
static int g_log;                     /* MOH_GS_ASYNC_LOG: per-frame worker busy time, EE waits */
static uint8_t *g_q;
/* Monotonic byte positions. One producer (the game thread) advances g_wr, one consumer (the GS
 * thread) advances g_rd; a level frame queues thousands of small packets, so the lock and the
 * condition variables are only used when a side actually sleeps (the sequentially consistent
 * sleeper flags close the race between "nothing to do" and "going to sleep"). */
static _Atomic uint64_t g_wr, g_rd;
static _Atomic int g_flips_pending;
static _Atomic int g_worker_sleeps, g_waiters;
static SRWLOCK g_lock = SRWLOCK_INIT;
static CONDITION_VARIABLE g_cv_data = CONDITION_VARIABLE_INIT;
static CONDITION_VARIABLE g_cv_space = CONDITION_VARIABLE_INIT;
static uint64_t g_wait_us, g_waits;   /* time the game thread blocked on the GS */

static DWORD WINAPI gs_worker(LPVOID p);

static int gs_async_on(void) {
    if (g_async < 0) {
        const char *e = getenv("MOH_GS_ASYNC");
        g_async = e ? atoi(e) != 0 : 1;
        g_log = getenv("MOH_GS_ASYNC_LOG") ? 1 : 0;
        if (g_async) {
            g_q = (uint8_t *)VirtualAlloc(NULL, GQ_SIZE, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
            if (!g_q || !CreateThread(NULL, 0, gs_worker, NULL, 0, NULL)) g_async = 0;
        }
        printf("[GS] rasterizer: %s\n", g_async ? "worker thread (MOH_GS_ASYNC=0 to disable)" : "game thread");
    }
    return g_async;
}

static LARGE_INTEGER qpc(void) { LARGE_INTEGER t; QueryPerformanceCounter(&t); return t; }

static void note_wait(LARGE_INTEGER t0) {
    static LARGE_INTEGER f;
    if (!f.QuadPart) QueryPerformanceFrequency(&f);
    LARGE_INTEGER t1 = qpc();
    g_wait_us += (uint64_t)((t1.QuadPart - t0.QuadPart) * 1000000 / f.QuadPart);
    g_waits++;
}

static int gq_ready(uint64_t need, int flip) {
    if (flip && atomic_load(&g_flips_pending) >= MOH_GS_MAX_FLIPS) return 0;
    return atomic_load_explicit(&g_wr, memory_order_relaxed) + need - atomic_load(&g_rd) <= GQ_SIZE;
}

/* Block the calling thread until the FIFO has drained up to position `target`. */
static void gq_wait_drain(uint64_t target) {
    if (atomic_load(&g_rd) >= target) return;
    AcquireSRWLockExclusive(&g_lock);
    atomic_fetch_add(&g_waiters, 1);
    while (atomic_load(&g_rd) < target) SleepConditionVariableSRW(&g_cv_space, &g_lock, INFINITE, 0);
    atomic_fetch_sub(&g_waiters, 1);
    ReleaseSRWLockExclusive(&g_lock);
}

/* Enqueue one record (header + payload of qwc qwords). Blocks while the FIFO is full, and a flip
 * while MOH_GS_MAX_FLIPS earlier flips are still queued. */
static void gq_push(uint32_t type, const uint8_t *data, uint32_t qwc, uint32_t phys, uint64_t val) {
    uint32_t bytes = ((uint32_t)sizeof(GqHdr) + qwc * 16u + 31u) & ~31u;
    if (qwc > GQ_SIZE / 64u) { /* larger than the FIFO can take: drain, then run it here */
        LARGE_INTEGER t0 = qpc();
        gq_wait_drain(atomic_load(&g_wr));
        note_wait(t0);
        if (type == GQ_PACKET) gs_gif_feed_packet_sync(data, qwc); else gs_gif_feed_sync(data, qwc);
        return;
    }
    uint64_t wr = atomic_load_explicit(&g_wr, memory_order_relaxed);
    uint32_t pos = (uint32_t)(wr & (GQ_SIZE - 1u));
    uint32_t skip = GQ_SIZE - pos < bytes ? GQ_SIZE - pos : 0u; /* the record does not fit before the end */
    int flip = (type == GQ_PRIV && phys == 0x12000090u);
    if (!gq_ready(bytes + skip, flip)) {
        LARGE_INTEGER t0 = qpc();
        AcquireSRWLockExclusive(&g_lock);
        atomic_fetch_add(&g_waiters, 1);
        while (!gq_ready(bytes + skip, flip)) SleepConditionVariableSRW(&g_cv_space, &g_lock, INFINITE, 0);
        atomic_fetch_sub(&g_waiters, 1);
        ReleaseSRWLockExclusive(&g_lock);
        note_wait(t0);
    }
    if (skip) {
        GqHdr *w = (GqHdr *)(g_q + pos);
        w->type = GQ_WRAP;
        w->qwc = skip;
        wr += skip;
    }
    uint8_t *dst = g_q + (uint32_t)(wr & (GQ_SIZE - 1u));
    GqHdr *h = (GqHdr *)dst;
    h->type = type;
    h->qwc = qwc;
    h->phys = phys;
    h->val = val;
    if (qwc) memcpy(dst + sizeof(GqHdr), data, (size_t)qwc * 16u);
    if (flip) atomic_fetch_add(&g_flips_pending, 1);
    atomic_store(&g_wr, wr + bytes); /* publishes the record */
    if (atomic_load(&g_worker_sleeps)) {
        AcquireSRWLockExclusive(&g_lock);
        ReleaseSRWLockExclusive(&g_lock);
        WakeConditionVariable(&g_cv_data);
    }
}

static DWORD WINAPI gs_worker(LPVOID p) {
    (void)p;
    ee_fpu_set_host_mode();
    uint64_t rd = 0;
    LARGE_INTEGER f, busy0, idle_acc = {0}, busy_acc = {0};
    QueryPerformanceFrequency(&f);
    for (;;) {
        LARGE_INTEGER i0 = qpc();
        for (int spin = 0; spin < 500 && atomic_load(&g_wr) == rd; spin++) YieldProcessor();
        if (atomic_load(&g_wr) == rd) {
            AcquireSRWLockExclusive(&g_lock);
            atomic_store(&g_worker_sleeps, 1);
            while (atomic_load(&g_wr) == rd) SleepConditionVariableSRW(&g_cv_data, &g_lock, INFINITE, 0);
            atomic_store(&g_worker_sleeps, 0);
            ReleaseSRWLockExclusive(&g_lock);
        }
        uint64_t end = atomic_load(&g_wr);
        busy0 = qpc();
        idle_acc.QuadPart += busy0.QuadPart - i0.QuadPart;
        while (rd < end) {
            const GqHdr *h = (const GqHdr *)(g_q + (uint32_t)(rd & (GQ_SIZE - 1u)));
            uint32_t bytes = ((uint32_t)sizeof(GqHdr) + h->qwc * 16u + 31u) & ~31u;
            int flip = 0;
            switch (h->type) {
                case GQ_WRAP:   bytes = h->qwc; break;
                case GQ_FEED:   gs_gif_feed_sync((const uint8_t *)(h + 1), h->qwc); break;
                case GQ_PACKET: gs_gif_feed_packet_sync((const uint8_t *)(h + 1), h->qwc); break;
                default:        gs_priv_wr64_sync(h->phys, h->val); flip = (h->phys == 0x12000090u); break;
            }
            rd += bytes;
            if (flip && g_log) {
                LARGE_INTEGER b1 = qpc();
                busy_acc.QuadPart += b1.QuadPart - busy0.QuadPart;
                busy0 = b1;
                printf("[GSQ] flip: worker busy %.1f ms idle %.1f ms t=%lu\n", (double)busy_acc.QuadPart * 1000.0 / (double)f.QuadPart,
                       (double)idle_acc.QuadPart * 1000.0 / (double)f.QuadPart, (unsigned long)GetTickCount());
                busy_acc.QuadPart = idle_acc.QuadPart = 0;
            }
            if (flip) atomic_fetch_sub(&g_flips_pending, 1);
            atomic_store(&g_rd, rd);
            if (atomic_load(&g_waiters)) {
                AcquireSRWLockExclusive(&g_lock);
                ReleaseSRWLockExclusive(&g_lock);
                WakeAllConditionVariable(&g_cv_space);
            }
        }
        LARGE_INTEGER b1 = qpc();
        busy_acc.QuadPart += b1.QuadPart - busy0.QuadPart;
    }
    return 0;
}

void gs_gif_feed(const uint8_t *data, uint32_t qwc) {
    if (!qwc) return;
    if (gs_async_on()) gq_push(GQ_FEED, data, qwc, 0, 0);
    else gs_gif_feed_sync(data, qwc);
}

/* PATH1: callers pass the packet length (vu1_gif_packet_len); the worker stops at EOP. */
uint32_t gs_gif_feed_packet(const uint8_t *data, uint32_t max_qwc) {
    if (!gs_async_on()) return gs_gif_feed_packet_sync(data, max_qwc);
    if (max_qwc) gq_push(GQ_PACKET, data, max_qwc, 0, 0);
    return max_qwc;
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
        if (val & 0x208u) g_vsint_seen = moh_vblank_index();
        if (g_log && (val & 8u)) { extern double moh_vblank_age_ms(void); printf("[VSCLR] age %.3f ms\n", moh_vblank_age_ms()); }
        if (val & 0x203u) InterlockedAnd(&g_gs_events, ~(LONG)((val & 0x200u) ? 3u : (val & 3u)));
        if (!(val & 0x200u)) return;
    } else if (phys == 0x12001080u) {
        InterlockedExchange64(&g_gs_siglblid, (LONG64)val);
        return;
    }
    if (gs_async_on()) gq_push(GQ_PRIV, NULL, 0, phys, val);
    else gs_priv_wr64_sync(phys, val);
}

/* Wait until the GS has processed everything queued so far (screenshots, shutdown). */
void gs_async_sync(void) {
    if (g_async <= 0) return;
    gq_wait_drain(atomic_load(&g_wr));
}

void gs_local_to_host_sync(uint8_t *dst, uint32_t qwc); /* gs/gs.c */
void gs_local_to_host(uint8_t *dst, uint32_t qwc) {
    LARGE_INTEGER t0 = qpc();
    gs_async_sync(); /* the EE thread is the only producer: the worker stays idle until we return */
    note_wait(t0);
    gs_local_to_host_sync(dst, qwc);
}

/* Game-thread time spent waiting for the GS worker (perf script command). */
void gs_async_wait_stats(uint64_t *us, uint64_t *count) {
    if (us) *us = g_wait_us;
    if (count) *count = g_waits;
}
