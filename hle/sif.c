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
#include "recomp_decls.h"
#include "iop.h"
#include "moh_clock.h"
#include "spu2.h"
#include "ipu.h"

extern void moh_signal_sema(EEContext *ctx, int sid);

MohFpsInput g_moh_fps_input = { 0.0f, 0.0f, 0.0022f, 0.0011f, 0, 0, 0.0f, 0.0f, 0.0f, 0.0f };

/* Tracked DualShock 2 DMA buffers registered via PADMAN PAD_OPEN (up to 2 ports) */
static uint32_t g_pad_dma_buf[2] = { 0, 0 };

/* DualShock 2 stick byte: 0x00 = left/up, 0x80 = centre, 0xFF = right/down. */
static inline uint8_t clamp_stick(float v) {
    int iv = (int)((v + 1.0f) * 127.5f + 0.5f); /* -1 -> 0, 0 -> 128, 1 -> 255 */
    if (iv < 0) iv = 0;
    if (iv > 255) iv = 255;
    return (uint8_t)iv;
}

/* Called at 100 Hz from kernel tick thread to inject live PC Keyboard + Mouse FPS controls
 * into DualShock 2 PADMAN DMA buffers (both double-buffered 128-byte slots). */
void hle_pad_refresh(EEContext *ctx) {
    MohPadState st;
    moh_input_merge(&st);
    uint16_t raw_btns = st.buttons;
    uint16_t btns = (uint16_t)(~raw_btns);
    uint8_t  lx_b = clamp_stick(st.lx);
    uint8_t  ly_b = clamp_stick(st.ly);
    uint8_t  rx_b = clamp_stick(st.rx);
    uint8_t  ry_b = clamp_stick(st.ry);

    for (int port = 0; port < 2; port++) {
        uint32_t addr = g_pad_dma_buf[port];
        if (!addr) {
            /* Sony SDK 2.8.0 libpad PadState[port][0].pad_dma_buf @ 0x00665850 + port*112 + 0 */
            uint32_t tbl_buf = ee_rd32(ctx, 0x00665850u + (uint32_t)port * 112u + 0u);
            if (tbl_buf >= 0x00100000u && tbl_buf < EE_RAM_SIZE) {
                addr = tbl_buf;
                g_pad_dma_buf[port] = addr;
                printf("      [PADMAN] Discovered PadState[%d][0] DMA buf @ 0x%08X\n", port, addr);
            }
        }
        if (!addr) continue;
        uint8_t *base = ee_ptr(ctx, addr);
        if (!base) continue;
        /* PS2 PADMAN uses two 128-byte slots (0 and 128) */
        for (int slot = 0; slot < 2; slot++) {
            uint8_t *pb = base + slot * 128;
            pb[0] = 0x00; /* ok */
            pb[1] = 0x79; /* DualShock 2 analog + pressure mode */
            if (port == 0) {
                uint16_t raw_b = raw_btns;
                pb[2] = (uint8_t)(btns & 0xFFu);
                pb[3] = (uint8_t)(btns >> 8);
                pb[4] = rx_b;
                pb[5] = ry_b;
                pb[6] = lx_b;
                pb[7] = ly_b;
                /* DualShock 2 analog pressure bytes (mode 0x79) */
                pb[8]  = (raw_b & (1u << 5))  ? 0xFFu : 0x00u; /* D-pad Right */
                pb[9]  = (raw_b & (1u << 7))  ? 0xFFu : 0x00u; /* D-pad Left */
                pb[10] = (raw_b & (1u << 4))  ? 0xFFu : 0x00u; /* D-pad Up */
                pb[11] = (raw_b & (1u << 6))  ? 0xFFu : 0x00u; /* D-pad Down */
                pb[12] = (raw_b & (1u << 12)) ? 0xFFu : 0x00u; /* Triangle */
                pb[13] = (raw_b & (1u << 13)) ? 0xFFu : 0x00u; /* Circle */
                pb[14] = (raw_b & (1u << 14)) ? 0xFFu : 0x00u; /* Cross */
                pb[15] = (raw_b & (1u << 15)) ? 0xFFu : 0x00u; /* Square */
                pb[16] = (raw_b & (1u << 10)) ? 0xFFu : 0x00u; /* L1 */
                pb[17] = (raw_b & (1u << 11)) ? 0xFFu : 0x00u; /* R1 */
                pb[18] = (raw_b & (1u << 8))  ? 0xFFu : 0x00u; /* L2 */
                pb[19] = (raw_b & (1u << 9))  ? 0xFFu : 0x00u; /* R2 */
            } else {
                pb[2] = 0xFF; pb[3] = 0xFF;
                pb[4] = 0x80; pb[5] = 0x80;
                pb[6] = 0x80; pb[7] = 0x80;
                memset(pb + 8, 0, 12);
            }
            /* Sony SDK 2.8.0 pad_dma_buf exact layout (verified from scePadRead/InfoMode/GetState):
             * +80: modeTable[0]=4 (Digital), modeTable[1]=7 (DualShock 2)
             * +88: frame counter (compared by get_pad_dma_buf to pick newest slot)
             * +96: length=32, +100: modeConfig=0, +101: modeCurId=0x79 (>>4 = 7),
             * +104: modeTableLen=2, +105: modeCurOffs=1,
             * +112: state=6 (STABLE), +113: reqState=0 (COMPLETE), +114: ok=1
             */
            static uint32_t s_pad_frame = 1;
            uint16_t mt0 = 4u, mt1 = 7u;
            uint32_t len = 32u;
            uint32_t fr  = s_pad_frame++;
            memcpy(pb + 80, &mt0, 2);
            memcpy(pb + 82, &mt1, 2);
            memcpy(pb + 88, &fr, 4);
            memcpy(pb + 96, &len, 4);
            pb[100] = 2u;    /* modeConfig >= 2 (DualShock 2 extended mode) */
            pb[101] = 0x79u; /* modeCurId (0x79 >> 4 = 7 = DualShock 2) */
            pb[102] = 2u;    /* modeCurExId >= 2 */
            pb[104] = 2u;    /* modeTableLen */
            pb[105] = 1u;    /* modeCurOffs -> modeTable[1] = 7 */
            pb[106] = 2u;    /* nrOfActuators = 2 (DualShock 2 rumble motors -> scePadInfoAct != 0!) */
            pb[112] = 6u;    /* PAD_STATE_STABLE */
            pb[113] = 0u;    /* PAD_RSTAT_COMPLETE */
            pb[114] = 1u;    /* ok */
            pb[115] = 0u;
            memcpy(pb + 116, &fr, 4);
            /* buttonInfo (u32 LE @ +121) = 0x0003FFFF -> scePadInfoPressMode() == 1 -> pad_struct[0] = 5! */
            pb[121] = 0xFFu;
            pb[122] = 0xFFu;
            pb[123] = 0x03u;
            pb[124] = 0x00u;
        }
    }
}

/* Sony PS2 SDK sceSifClientData layout:
 * +0x00: rpcd header (pkt_addr, rpc_id, sema_id, mode; 16 bytes)
 * +0x10: command, +0x14: buff, +0x18: cbuff, +0x1C: end_func, +0x20: end_param
 * +0x24: server (4) -> we store the bound SID here!
 */
#define CDATA_SERVER_OFF 0x24u

/* FILEIO fds of open movie files (bit per fd): the IPU emulation runs while any is open. */
static uint64_t s_movie_fd;

static uint32_t g_iop_heap_ptr = 0x00100000u;

void hle_sceSifInitRpc(EEContext *ctx) {
    printf("[SIF] sceSifInitRpc(mode=%u)\n", ctx->r[4].u32[0]);
    ctx->r[2].s64[0] = 0;
}

/* SIF command handlers (sceSifAddCmdHandler). Real IOP modules push commands to the EE; here
 * hle_sif_pump_iop plays the one the game needs: SNDDRV's periodic tick (cid 1, type 0), whose
 * EE handler (0x0036C1A8) signals the sound thread's semaphore. Without it the sound thread
 * never runs and level loading waits forever for 10 sound ticks (0x0036CF90). */
#define MAX_SIF_CMD 32
static struct { uint32_t handler, data; } g_sif_cmd[MAX_SIF_CMD];
static struct { uint32_t handler, data; } g_sif_syscmd[MAX_SIF_CMD];

void hle_sceSifAddCmdHandler(EEContext *ctx) {
    uint32_t cid = ctx->r[4].u32[0], handler = ctx->r[5].u32[0], data = ctx->r[6].u32[0];
    uint32_t idx = cid & 0x7FFFFFFFu;
    printf("[SIF] sceSifAddCmdHandler(cid=0x%08X, handler=0x%08X, data=0x%08X)\n", cid, handler, data);
    if (idx < MAX_SIF_CMD) {
        if (cid & 0x80000000u) { g_sif_syscmd[idx].handler = handler; g_sif_syscmd[idx].data = data; }
        else                   { g_sif_cmd[idx].handler = handler;    g_sif_cmd[idx].data = data; }
    }
}

extern void moh_dispatch(EEContext *ctx, uint32_t pc);

/* Run one EE SIF command handler on a packet (the EE side of an IOP -> EE sceSifSendCmd). */
static void sif_dispatch_ee_cmd(EEContext *ctx, uint32_t cid, const uint8_t *data, uint32_t psize) {
    if (cid >= MAX_SIF_CMD || !g_sif_cmd[cid].handler) return;
    const uint32_t pkt = EE_RAM_SIZE - 0x100u;
    uint8_t *p = ee_ptr(ctx, pkt);
    if (!p) return;
    memset(p, 0, 0x80);
    memcpy(p, data, psize > 0x80u ? 0x80u : psize);
    ctx->in_intc = 1;
    EECpuSave sv;
    EE_CPU_SAVE(ctx, sv);
    ctx->r[4].u64[0] = pkt;
    ctx->r[5].u64[0] = g_sif_cmd[cid].data;
    ctx->r[31].u64[0] = 0;
    moh_dispatch(ctx, g_sif_cmd[cid].handler);
    EE_CPU_RESTORE(ctx, sv);
    ctx->in_intc = 0;
}

void hle_sif_pump_iop(EEContext *ctx) {
    static LARGE_INTEGER freq, next;
    static uint32_t tick = 0;
    LARGE_INTEGER now;
    if (ctx->in_intc) return;
    if (iop_snd_active()) {
        /* The emulated SNDDRV produces the sound ticks (SIF cmd 1) itself, see hle/iop.c.
         * At most one tick per call: the EE sound thread must run between ticks. */
        uint32_t cid, psize;
        uint8_t buf[0x80];
        iop_advance(ctx, 8);
        while (iop_pop_ee_packet(&cid, buf, &psize)) sif_dispatch_ee_cmd(ctx, cid, buf, psize);
        return;
    }
    if (!g_sif_cmd[1].handler) return;
    now.QuadPart = moh_clock_now();
    if (freq.QuadPart == 0) { freq.QuadPart = moh_clock_freq(); next = now; }
    if (now.QuadPart < next.QuadPart) return;
    next.QuadPart = now.QuadPart + freq.QuadPart / 94; /* SNDDRV tick rate (0x5E) */
    /* Packet in the free 256 bytes above the main thread's stack (top of EE RAM). */
    const uint32_t pkt = EE_RAM_SIZE - 0x100u;
    uint8_t *p = ee_ptr(ctx, pkt);
    if (!p) return;
    memset(p, 0, 0x40);
    ee_wr32(ctx, pkt + 0x00, 0x20u << 24);  /* header: psize=0x20 */
    ee_wr32(ctx, pkt + 0x08, 1u);           /* cid */
    ee_wr32(ctx, pkt + 0x0C, tick++);       /* IOP-side tick counter */
    ee_wr32(ctx, pkt + 0x10, 0u);           /* type 0: sound tick */
    ctx->in_intc = 1;
    EECpuSave sv;
    EE_CPU_SAVE(ctx, sv);
    ctx->r[4].u64[0] = pkt;
    ctx->r[5].u64[0] = g_sif_cmd[1].data;
    ctx->r[31].u64[0] = 0;
    moh_dispatch(ctx, g_sif_cmd[1].handler);
    EE_CPU_RESTORE(ctx, sv);
    ctx->in_intc = 0;
}

void hle_sceSifSendCmd(EEContext *ctx) {
    uint32_t cid = ctx->r[4].u32[0];
    static int log_cnt = 0;
    if (log_cnt++ < 16) {
        printf("[SIF] sceSifSendCmd(cid=0x%08X)\n", cid);
    }
    ctx->r[2].s64[0] = 1;
}

void hle_sceSifBindRpc(EEContext *ctx) {
    uint32_t cd_ptr = ctx->r[4].u32[0];
    uint32_t sid    = ctx->r[5].u32[0];
    uint32_t mode   = ctx->r[6].u32[0];
    printf("[SIF] sceSifBindRpc(cd=0x%08X, sid=0x%08X, mode=%u)\n", cd_ptr, sid, mode);
    if (sid == 0x00534E44u) iop_snd_load(); /* EA SNDDRV.IRX: run the real IOP driver */
    if (cd_ptr != 0) {
        /* Mark server as bound (non-zero = sid) */
        ee_wr32(ctx, cd_ptr + CDATA_SERVER_OFF, sid ? sid : 1u);
    }
    ctx->r[2].s64[0] = 0;
}

void hle_sceSifCheckStatRpc(EEContext *ctx) {
    (void)ctx;
    ctx->r[2].s64[0] = 0; /* 0 = completed / idle */
}

/* EA SND9 EE->IOP transfer queue (0x0036E110: memtype a0, EE src a1, dst a2, size a3).
 * The real one queues SIF DMA for its own thread, which notifies SNDDRV with SIF command 0
 * (type 1: SPU2 RAM via an IOP bounce buffer and sceSdVoiceTrans; type 4: IOP RAM) and waits
 * for SNDDRV's acknowledgement. Here the data lands synchronously: memtype 8 = SPU2 RAM (sound
 * banks), 0x100 = IOP RAM. The handle stays 0 and hle_snd_dma_complete reports it done. */
void hle_snd_dma_enqueue(EEContext *ctx) {
    uint32_t type = ctx->r[4].u32[0], src = ctx->r[5].u32[0], dst = ctx->r[6].u32[0];
    int32_t size = (int32_t)ctx->r[7].u32[0];
    uint8_t *s = ee_ptr(ctx, src);
    if (s && size > 0) {
        static int nlog = -1;
        if (nlog < 0) nlog = getenv("MOH_AUDIO_LOG") ? 64 : 0;
        if (nlog > 0 && nlog--)
            printf("[SND] transfer type=0x%X src=0x%08X dst=0x%08X size=0x%X\n", type, src, dst, (uint32_t)size);
        if (type == 8u && (dst & 0x1FFFFFu) + (uint32_t)size <= SPU2_RAM_SIZE) {
            memcpy(&g_spu_ram[dst & 0x1FFFFFu], s, (size_t)size);
        } else if (type == 0x100u && (dst & 0x1FFFFFu) + (uint32_t)size <= IOP_RAM_SIZE) {
            memcpy(&g_iop_ram[dst & 0x1FFFFFu], s, (size_t)size);
        } else {
            static int warn = 0;
            if (warn++ < 8) printf("[SND] unhandled transfer type=0x%X src=0x%08X dst=0x%08X size=0x%X\n", type, src, dst, (uint32_t)size);
        }
    }
    ctx->r[2].u64[0] = 0;
}

void hle_snd_dma_complete(EEContext *ctx) {
    (void)ctx;
    ctx->r[2].s64[0] = 1; /* EA Sound 9 async IOP->SPU2 transfer complete */
}

/* ---- FILEIO reads on a host thread ----
 * As on the console, the IOP accepts sceRead at once and the calling EE thread sleeps on its
 * semaphore (0x0049EEE8) until the data has arrived; the other EE threads run on. Reading inside
 * the RPC stopped the whole game for as long as the disk took. Reads are done in the order they
 * were asked for. Virtual time reads inside the call, so that runs stay repeatable. */
typedef struct { uint32_t lba, offset, len, result_va, sema; uint8_t *dst; int got; } FileRead;
#define FILE_READS 32u
static FileRead g_reads[FILE_READS];
static volatile LONG g_rd_asked, g_rd_done; /* g_rd_done: written by the reader thread */
static LONG g_rd_told;                      /* completions the game has seen */
static HANDLE g_rd_event;

static DWORD WINAPI file_read_thread(LPVOID arg) {
    (void)arg;
    for (;;) {
        while (g_rd_done == g_rd_asked) WaitForSingleObject(g_rd_event, INFINITE);
        FileRead *r = &g_reads[(uint32_t)g_rd_done % FILE_READS];
        r->got = iso_read_bytes(r->lba, r->offset, r->len, r->dst);
        InterlockedIncrement(&g_rd_done);
        extern void moh_wake_game_thread(void);
        g_moh_irq_pending = 1;
        moh_wake_game_thread();
    }
}

static int file_read_async(int fd, uint8_t *dst, uint32_t len, uint32_t result_va, uint32_t sema) {
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("MOH_ASYNC_IO");
        on = (!e || atoi(e) != 0) && !moh_clock_virtual();
        if (on) {
            g_rd_event = CreateEventA(NULL, FALSE, FALSE, NULL);
            HANDLE t = CreateThread(NULL, 0, file_read_thread, NULL, 0, NULL);
            if (t) CloseHandle(t); else on = 0;
        }
    }
    if (!on || (int32_t)sema <= 0 || !result_va || (uint32_t)(g_rd_asked - g_rd_told) >= FILE_READS) return 0;
    FileRead *r = &g_reads[(uint32_t)g_rd_asked % FILE_READS];
    int n = iso_fd_read_begin(fd, len, &r->lba, &r->offset);
    if (n <= 0) return 0;
    r->len = (uint32_t)n; r->dst = dst; r->result_va = result_va; r->sema = sema;
    InterlockedIncrement(&g_rd_asked);
    SetEvent(g_rd_event);
    return 1;
}

int hle_file_reads_pending(void) { return g_rd_asked != g_rd_told; }

/* Interrupt pump: hand finished reads to the EE threads that wait for them. */
void hle_file_reads_deliver(EEContext *ctx) {
    while (g_rd_told != g_rd_done) {
        FileRead *r = &g_reads[(uint32_t)g_rd_told % FILE_READS];
        iso_fd_read_end(r->lba, r->dst, r->got);
        ee_wr32(ctx, r->result_va, (uint32_t)r->got);
        g_rd_told++;
        moh_signal_sema(ctx, (int)r->sema);
    }
}

/* RPC call statistics per (client data, server id, function), printed with the syscall stats
 * (MOH_SYSCALL_STATS=1, script command "state"). */
#define MAX_RPC_STATS 96
static struct { uint32_t cd, sid, fn, mode, ssize, rsize, ra, count; } g_rpc_stats[MAX_RPC_STATS];

static void rpc_stat(uint32_t cd, uint32_t sid, uint32_t fn, uint32_t mode, uint32_t ssize, uint32_t rsize, uint32_t ra) {
    for (int i = 0; i < MAX_RPC_STATS; i++) {
        if (g_rpc_stats[i].count == 0) {
            g_rpc_stats[i].cd = cd; g_rpc_stats[i].sid = sid; g_rpc_stats[i].fn = fn; g_rpc_stats[i].mode = mode;
            g_rpc_stats[i].ssize = ssize; g_rpc_stats[i].rsize = rsize; g_rpc_stats[i].ra = ra;
            g_rpc_stats[i].count = 1;
            return;
        }
        if (g_rpc_stats[i].cd == cd && g_rpc_stats[i].sid == sid && g_rpc_stats[i].fn == fn) {
            g_rpc_stats[i].count++;
            return;
        }
    }
}

void hle_sif_dump_rpc_stats(void) {
    for (int i = 0; i < MAX_RPC_STATS && g_rpc_stats[i].count; i++) {
        printf("[RPC-STATS] cd=0x%08X sid=0x%08X fn=0x%X mode=%u send=%u recv=%u count=%u first_ra=0x%08X\n",
               g_rpc_stats[i].cd, g_rpc_stats[i].sid, g_rpc_stats[i].fn, g_rpc_stats[i].mode,
               g_rpc_stats[i].ssize, g_rpc_stats[i].rsize, g_rpc_stats[i].count, g_rpc_stats[i].ra);
    }
}

void hle_sceSifCallRpc(EEContext *ctx) {
    uint32_t cd_ptr    = ctx->r[4].u32[0];
    uint32_t rpc_num   = ctx->r[5].u32[0];
    uint32_t mode      = ctx->r[6].u32[0];
    uint32_t send_ptr  = ctx->r[7].u32[0];
    uint32_t send_size = ctx->r[8].u32[0];
    uint32_t recv_ptr  = ctx->r[9].u32[0];
    uint32_t recv_size = ctx->r[10].u32[0];
    uint32_t end_func  = ctx->r[11].u32[0];
    /* 9th arg (end_param) is on stack at $sp + 0 (or $sp + 0x20 depending on ABI) */
    uint32_t sid = cd_ptr ? ee_rd32(ctx, cd_ptr + CDATA_SERVER_OFF) : 0;
    rpc_stat(cd_ptr, sid, rpc_num, mode, send_size, recv_size, ctx->r[31].u32[0]);

    static int rpc_log = 0;
    if (rpc_log++ < 150) {
        printf("[SIF] CallRpc sid=0x%08X fn=0x%X mode=%u send=0x%08X(%u) recv=0x%08X(%u) cb=0x%08X\n",
               sid, rpc_num, mode, send_ptr, send_size, recv_ptr, recv_size, end_func);
    }

    /* Zero recv buffer by default so callers don't read garbage (but never clobber send_ptr when aliased!) */
    if (recv_ptr && recv_size && recv_ptr != send_ptr) {
        uint8_t *rp = ee_ptr(ctx, recv_ptr);
        if (rp) memset(rp, 0, recv_size);
    }

    switch (sid) {
        case 0x80000003u: { /* IOPHEAP */
            if (rpc_num == 1 && recv_ptr) { /* sceSifAllocIopHeap(size) */
                uint32_t sz = send_ptr ? ee_rd32(ctx, send_ptr) : 0x1000u;
                uint32_t addr;
                if (iop_enabled()) {
                    addr = iop_heap_alloc(sz); /* shared with the emulated IOP (hle/iop.c) */
                } else {
                    addr = g_iop_heap_ptr;
                    g_iop_heap_ptr = (g_iop_heap_ptr + sz + 0x3Fu) & ~0x3Fu;
                }
                ee_wr32(ctx, recv_ptr, addr);
            } else if (rpc_num == 2 && send_ptr) { /* sceSifFreeIopHeap(addr) */
                if (iop_enabled()) iop_heap_free(ee_rd32(ctx, send_ptr));
                if (recv_ptr) ee_wr32(ctx, recv_ptr, 0u);
            }
            break;
        }
        case 0x80000006u: { /* LOADFILE */
            if (recv_ptr) ee_wr32(ctx, recv_ptr, 1u); /* module id = 1 */
            if (send_ptr && send_size >= 8) {
                uint8_t *sp = ee_ptr(ctx, send_ptr);
                if (sp) {
                    /* Log module path if printable */
                    char tmp[64];
                    memcpy(tmp, sp + 8, 63);
                    tmp[63] = 0;
                    if (tmp[0] >= 32 && tmp[0] < 127) {
                        printf("      LOADFILE path: '%s'\n", tmp);
                    }
                }
            }
            break;
        }
        case 0x80000592u: /* CDVD_INIT */
        case 0x8000059Au: /* CDVD_DISKREADY */
            if (recv_ptr) ee_wr32(ctx, recv_ptr, 2u); /* SCECdComplete = 2 */
            break;
        case 0x80000595u: { /* CDVD_NCMD (Sony libcdvd: 0x80000593 is S-commands, 0x80000595 N-commands) */
            if (rpc_num == 1 && send_ptr) { /* sceCdRead(lba, sectors, dst, mode) */
                uint32_t lba     = ee_rd32(ctx, send_ptr + 0);
                uint32_t sectors = ee_rd32(ctx, send_ptr + 4);
                uint32_t dst_va  = ee_rd32(ctx, send_ptr + 8);
                uint8_t *dst     = ee_ptr(ctx, dst_va);
                printf("      [CDVD] Read lba=%u sectors=%u (%u B) -> 0x%08X\n",
                       lba, sectors, sectors * 2048u, dst_va);
                if (dst) iso_read_sectors(lba, sectors, dst);
            }
            if (recv_ptr) ee_wr32(ctx, recv_ptr, 1u);
            break;
        }
        case 0x80000593u: { /* CDVD_SCMD: the game calls sceCdMmode (0x22) and sceCdGetDiskType (0x03) */
            if (rpc_num == 0x22 && recv_ptr) { /* sceCdMmode -> 1 = success */
                ee_wr32(ctx, recv_ptr, 1u);
            } else if (rpc_num == 0x27 && recv_ptr && recv_size >= 12) {
                /* sceCdReadDvdDualInfo(&on_dual, &layer1_start): result, on_dual, layer1_start.
                 * The disc is a 1.2 GB single-layer DVD. The game retries until result == 1. */
                ee_wr32(ctx, recv_ptr + 0, 1u);
                ee_wr32(ctx, recv_ptr + 4, 0u);
                ee_wr32(ctx, recv_ptr + 8, 0u);
            } else if (rpc_num == 0x04 && recv_ptr) { /* sceCdGetError -> 0 = no error */
                ee_wr32(ctx, recv_ptr, 0u);
            } else if (rpc_num == 0x03 && recv_ptr) { /* sceCdGetDiskType */
                /* Deliberately not SCECdPS2DVD (0x14). On 0x12/0x14 the EA disc layer
                 * (0x0033E46C) switches from FILEIO to raw sceCdRead streaming, and the intro
                 * movie then plays through the IPU and hangs (FMVs are skipped by failing their
                 * FILEIO open). 1 = SCECdDETCT keeps the FILEIO path. */
                ee_wr32(ctx, recv_ptr, 1u);
            } else if (rpc_num == 0x05 && recv_ptr) { /* sceCdGetError */
                ee_wr32(ctx, recv_ptr, 0u);
            } else if (rpc_num == 0x0F && recv_ptr) { /* sceCdStatus */
                ee_wr32(ctx, recv_ptr, 0x0Au); /* SCECdStatPause */
            } else if (rpc_num == 0xFFu) { /* sceFsInit / version check -> "2800" (PS2 SDK 2.8.0) */
                if (recv_ptr) {
                    uint8_t *rp = ee_ptr(ctx, recv_ptr);
                    if (rp && recv_size >= 4) memcpy(rp, "2800", 4);
                }
            } else {
                static uint8_t warned[256];
                if (!warned[rpc_num & 0xFFu]++)
                    printf("[SIF] CDVD S-command 0x%X not implemented (recv=%u) -> 0\n", rpc_num, recv_size);
                if (recv_ptr) ee_wr32(ctx, recv_ptr, 0u);
            }
            break;
        }
        case 0x80000597u: { /* CDVD_SEARCHFILE */
            if (send_ptr && recv_ptr) {
                uint8_t *sp = ee_ptr(ctx, send_ptr);
                if (sp) {
                    const char *fname = (const char *)(sp + 36);
                    uint32_t lba = 0, sz = 0;
                    int ok = (iso_find(fname, &lba, &sz) == 0);
                    printf("      [CDVD] SearchFile '%s' -> %s (lba=%u size=%u)\n",
                           fname, ok ? "FOUND" : "NOT FOUND", lba, sz);
                    ee_wr32(ctx, recv_ptr + 0, ok ? 1u : 0u);
                    if (ok) {
                        ee_wr32(ctx, recv_ptr + 4, lba);
                        ee_wr32(ctx, recv_ptr + 8, sz);
                    }
                }
            }
            break;
        }
        case 0x80000001u: { /* FILEIO (PS2 SDK 2.8.0: w0=sema_id, w1=ee_res_ptr, w2=res_sz, w3=fd/flags, w4+=args) */
            uint32_t w0 = send_ptr ? ee_rd32(ctx, send_ptr + 0) : 0;
            uint32_t w1 = send_ptr ? ee_rd32(ctx, send_ptr + 4) : 0;
            uint32_t w3 = send_ptr ? ee_rd32(ctx, send_ptr + 12) : 0;
            uint32_t w4 = send_ptr ? ee_rd32(ctx, send_ptr + 16) : 0;
            uint32_t w5 = send_ptr ? ee_rd32(ctx, send_ptr + 20) : 0;
            uint32_t w6 = send_ptr ? ee_rd32(ctx, send_ptr + 24) : 0;
            (void)w0;
            int32_t ret = 0;
            int write_ret = 1;
            if (rpc_num == 0 && send_ptr) { /* sceOpen: name at +20 (w5) */
                uint8_t *sp = ee_ptr(ctx, send_ptr);
                ret = -1;
                if (sp) {
                    const char *fname = (const char *)(sp + 20);
                    /* Movies (.mpc) play through the IPU emulation (hle/ipu.c). MOH_FMV=0 skips
                     * them (the open fails and the game moves on); MOH_FMV=<text> (not a number)
                     * plays only the movies whose name contains it, e.g. MOH_FMV=husIntro. */
                    const char *fmv_env = getenv("MOH_FMV");
                    char *fmv_end = NULL;
                    long fmv_num = (fmv_env && *fmv_env) ? strtol(fmv_env, &fmv_end, 10) : 1;
                    int fmv_named = fmv_env && *fmv_env && *fmv_end != '\0';
                    int is_mpc = strstr(fname, ".mpc") || strstr(fname, ".MPC");
                    if (is_mpc && (fmv_named ? !strstr(fname, fmv_env) : fmv_num <= 0)) {
                        ret = -1;
                        printf("      [FILEIO] skip FMV '%s' -> fd=-1\n", fname);
                    } else {
                        ret = iso_fd_open(fname);
                        printf("      [FILEIO] open('%s') -> fd=%d\n", fname, ret);
                        if (is_mpc && ret >= 0 && ret < 64) { s_movie_fd |= 1ull << ret; ipu_movie_file(1); }
                    }
                }
            } else if (rpc_num == 1 && send_ptr) { /* sceClose: fd=w3 */
                if (w3 < 64u && (s_movie_fd >> w3) & 1u) { s_movie_fd &= ~(1ull << w3); ipu_movie_file(-1); }
                ret = iso_fd_close((int)w3);
            } else if (rpc_num == 2 && send_ptr) { /* sceRead: fd=w3, buf=w4, len=w5 */
                uint8_t *dst = ee_ptr(ctx, w4);
                if (dst && file_read_async((int)w3, dst, w5, w1, w0)) {
                    write_ret = 0;
                    ret = 1;
                    if (recv_ptr) ee_wr32(ctx, recv_ptr, 1u); /* accepted */
                } else {
                    ret = dst ? iso_fd_read((int)w3, dst, w5) : -1;
                }
            } else if (rpc_num == 4 && send_ptr) { /* sceLseek: fd=w3, off=w4, whence=w5 */
                ret = iso_fd_lseek((int)w3, (int32_t)w4, (int)w5);
            } else if (rpc_num == 0xFFu) { /* sceFsInit / version check -> "2800" */
                write_ret = 0;
                if (recv_ptr) {
                    uint8_t *rp = ee_ptr(ctx, recv_ptr);
                    if (rp && recv_size >= 4) memcpy(rp, "2800", 4);
                }
            } else {
                (void)w6;
                ret = 0;
            }
            {   /* MOH_FILEIO_LOG=1: one line per FILEIO call (time since boot, fd, args, result);
                 * tools/assets.py log maps them to files, archive members and short reads. */
                static int fio_log = -1;
                static ULONGLONG fio_t0;
                if (fio_log < 0) { fio_log = getenv("MOH_FILEIO_LOG") ? 1 : 0; fio_t0 = GetTickCount64(); }
                if (fio_log && rpc_num <= 4u)
                    printf("[FIO] t=%.2f fn=%u fd=%d a=0x%X b=0x%X mode=%u -> %d\n",
                           (double)(GetTickCount64() - fio_t0) / 1000.0, rpc_num, (int)w3, w4, w5, mode, ret);
            }
            if (write_ret) {
                if (recv_ptr) ee_wr32(ctx, recv_ptr, (uint32_t)ret);
                if (w1 && ee_ptr(ctx, w1)) ee_wr32(ctx, w1, (uint32_t)ret);
                if ((int32_t)w0 > 0) moh_signal_sema(ctx, (int)w0);
            }
            break;
        }
        case 0x80000905u: /* MTAPMAN version check */
            if (recv_ptr && recv_size >= 16) {
                /* libmtap (0x004B0850) reads the version from recv+0 and wants major 3; send
                 * and recv alias, so recv+0 otherwise holds the request ("mtapman.irx = 0.1"). */
                ee_wr32(ctx, recv_ptr + 0, 0x0300u);
                ee_wr32(ctx, recv_ptr + 12, 0x0300u); /* libmtap 3.0 */
            }
            break;
        case 0x80000400u: /* MCSERV (memory card, hle/memcard.c) */
            hle_mc_rpc(ctx, rpc_num, send_ptr, send_size, recv_ptr, recv_size);
            break;
        case 0x80000100u: /* PADMAN (port/open/state/version) */
        case 0x80000101u: {
            uint32_t cmd = (send_ptr && send_size >= 4) ? ee_rd32(ctx, send_ptr + 0) : 0;
            uint32_t w1  = (send_ptr && send_size >= 8) ? ee_rd32(ctx, send_ptr + 4) : 0;
            uint32_t w2  = (send_ptr && send_size >= 12) ? ee_rd32(ctx, send_ptr + 8) : 0;
            uint32_t w4  = (send_ptr && send_size >= 20) ? ee_rd32(ctx, send_ptr + 16) : 0;
            /* Version query (cmd == 0x15 or 0x80000115 or cmd == 0x12) */
            if (cmd == 0x15u || cmd == 0x80000115u || cmd == 0x12u) {
                if (recv_ptr && recv_size >= 16) ee_wr32(ctx, recv_ptr + 12, 0x0400u); /* padman 4.0 */
                break;
            }
            if (recv_ptr && recv_size >= 16) {
                ee_wr32(ctx, recv_ptr + 12, 1u); /* result = 1 (OK) for PortOpen */
                if (recv_size >= 20) {
                    ee_wr32(ctx, recv_ptr + 16, 1u); /* result = 1 (OK) for EnterPressMode / SetButtonInfo */
                }
                if (recv_size >= 24) {
                    ee_wr32(ctx, recv_ptr + 20, 1u); /* result = 1 (OK) for SetMainMode / SetActAlign */
                }
            }
            if (send_ptr && send_size >= 24) {
                /* PAD_OPEN: port at +4, slot at +8, pad DMA buffer pointer at +16 (only track slot 0!) */
                if ((cmd == 0x01u || cmd == 0x80000100u) && w4 >= 0x00100000u) {
                    if (w1 < 2 && w2 == 0) {
                        g_pad_dma_buf[w1] = w4;
                        hle_pad_refresh(ctx);
                    }
                }
            }
            break;
        }
        case 0x00534E44u: /* EA SNDDRV.IRX ("\0SND" - EA Sound 9) */
            if (iop_rpc_call(sid, rpc_num, ctx, send_ptr, send_size, recv_ptr, recv_size)) break;
            printf("      [SNDDRV] EA Sound 9 RPC fn=0x%X send=%u recv=%u\n", rpc_num, send_size, recv_size);
            if (recv_ptr && recv_size >= 4) {
                ee_wr32(ctx, recv_ptr + 0, 1u); /* ready / OK */
                if (recv_size >= 8) ee_wr32(ctx, recv_ptr + 4, 0u);
            }
            break;
        default:
            break;
    }

    /* Completion. The IOP answer is already in recv; the SIF "request end" command handler
     * then calls end_func(end_param) in interrupt context, for both blocking and SIF_RPCM_NOWAIT
     * (mode bit 0) calls, before a blocking caller resumes. sceSifCheckStatRpc reports idle. */
    if (cd_ptr) {
        ee_wr32(ctx, cd_ptr + 0x10u, rpc_num); /* command */
        ee_wr32(ctx, cd_ptr + 0x1Cu, end_func);
    }
    if (end_func != 0) {
        uint32_t end_param = ee_rd32(ctx, ctx->r[29].u32[0] + 0x0u); /* 9th argument: 0($sp) */
        if (cd_ptr) ee_wr32(ctx, cd_ptr + 0x20u, end_param);
        int was_intc = ctx->in_intc;
        EECpuSave sv;
        EE_CPU_SAVE(ctx, sv);
        ctx->in_intc = 1;
        ctx->r[4].u64[0] = end_param;
        ctx->r[31].u64[0] = 0;
        moh_dispatch(ctx, end_func);
        EE_CPU_RESTORE(ctx, sv);
        ctx->in_intc = was_intc;
    }

    ctx->r[2].s64[0] = 0;
}

/* Guest debug printf (0x00412330, empty in the retail build). MOH_GAME_LOG=1 prints the text.
 * EE GCC variadic ABI: integers in a1-a3, t0-t3, floats in f12, f14, f16, f18, then the stack. */
void hle_debug_printf(EEContext *ctx) {
    static int on = -1;
    if (on < 0) { const char *e = getenv("MOH_GAME_LOG"); on = e && atoi(e) != 0; }
    if (!on) return;
    char out[1024];
    size_t o = 0;
    int ni = 0, nf = 0;
    uint32_t sp = ctx->r[29].u32[0], a = ctx->r[4].u32[0];
    const uint8_t *p;
    while ((p = ee_ptr(ctx, a)) != NULL && *p && o + 80 < sizeof(out)) {
        if (*p != '%') { out[o++] = (char)*p; a++; continue; }
        char spec[24];
        size_t n = 0;
        spec[n++] = '%';
        a++;
        while ((p = ee_ptr(ctx, a)) != NULL && *p && strchr("0123456789.-+ #lh", (char)*p) && n < 16) {
            if (*p != 'l' && *p != 'h') spec[n++] = (char)*p;
            a++;
        }
        if (!p || !*p) break;
        char c = (char)*p;
        a++;
        spec[n++] = c;
        spec[n] = 0;
        if (c == '%') { out[o++] = '%'; continue; }
        if (strchr("feEgG", c)) {
            float v = nf < 4 ? ctx->f[12 + nf * 2].f : 0.0f;
            nf++;
            o += (size_t)snprintf(out + o, 80, spec, (double)v);
            continue;
        }
        const uint8_t *sa = ee_ptr(ctx, sp + (uint32_t)(ni - 7) * 8u);
        uint32_t v = 0;
        if (ni < 7) v = ctx->r[5 + ni].u32[0];
        else if (sa) memcpy(&v, sa, 4);
        ni++;
        if (c == 's') {
            const char *s = v ? (const char *)ee_ptr(ctx, v) : NULL;
            size_t room = sizeof(out) - o - 1;
            int w = snprintf(out + o, room, "%.400s", s ? s : "(null)");
            o += (size_t)w < room ? (size_t)w : room - 1;
        } else if (strchr("diuxXcop", c)) {
            if (c == 'p') spec[n - 1] = 'x';
            o += (size_t)snprintf(out + o, 80, spec, v);
        }
    }
    out[o] = 0;
    printf("[GAME %u] %s%s", ee_rd32(ctx, 0x004EDB10u), out, (o && out[o - 1] == '\n') ? "" : "\n");
}
