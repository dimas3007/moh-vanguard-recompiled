/*
 * ipu.c - PS2 IPU emulation: the MPEG-2 decoder at 0x10002000, its input/output FIFOs at
 * 0x10007010/0x10007000 and the IPU DMA channels ch4 toIPU (0x1000B400, source chain) and
 * ch3 fromIPU (0x1000B000, normal mode).
 *
 * The game plays its movies (*.mpc: EA "MPCh" chunks carrying an MPEG-2 video elementary
 * stream, plus SCxl audio) with EA's RCMP player on top of Sony libmpeg/libipu 2.8.0. That code
 * runs unchanged; it drives the IPU by polling IPU_CTRL.BUSY, reads IPU_CMD/IPU_TOP/IPU_BP, and
 * streams the bitstream through ch4. libmpeg does motion compensation on the EE itself; the IPU
 * decodes VLCs (VDEC/FDEC), macroblocks (BDEC: dequantise + IDCT to RAW16) and converts colour
 * (CSC: RAW8 YCbCr 4:2:0 to RGB32/RGB16).
 *
 * A command runs in its own Windows fiber. When it needs input that is not in the FIFO and ch4
 * has nothing more, or the output FIFO is full and ch3 is not draining, the fiber switches back
 * to the game (IPU_CTRL.BUSY stays set). Every later access to an IPU or IPU DMA register
 * resumes it, so commands consume and produce data progressively, as the hardware does, and
 * IPU_BP/IFC/FP and the ch4 registers stay consistent with what libmpeg's
 * sceIpuStopDMA/sceIpuRestartDMA expect.
 *
 * The coefficient decoding follows ISO/IEC 13818-2 7.2-7.4 (as libmpeg2 and PCSX2 do); the VLC
 * tables (ipu_vlc.h) and the integer IDCT (idct_row/idct_col below) are from libmpeg2 0.5.1,
 * GPL-2.0-or-later, Copyright (C) 2000-2003 Michel Lespinasse, 1999-2000 Aaron Holtzman.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include "ee_mem.h"
#include "ipu.h"
#include "ipu_vlc.h"
#include "gs.h"

extern uint32_t g_dmac_stat;
void moh_fire_dmac(EEContext *ctx, uint32_t channel);
void moh_fire_intc(EEContext *ctx, uint32_t cause);

/* ---------------------------------------------------------------- state */

#define INQ_CAP 64u          /* host-side input queue (hardware: 8-qword FIFO + 2-qword bit buffer) */
#define OUTQ_CAP 8u

typedef struct { uint32_t chcr, madr, qwc, tadr, asr0, asr1, sadr; } IpuDma;

static EEContext *s_ctx;
static IpuDma  s_d3, s_d4;
static uint8_t s_in[INQ_CAP][16];
static unsigned s_in_head, s_in_cnt;
static unsigned s_bp;                 /* bit position inside s_in[s_in_head] */
static uint8_t s_out[OUTQ_CAP][16];
static unsigned s_out_head, s_out_cnt;
static uint32_t s_in_stage[4];        /* partial qword written to 0x10007010 */
static uint32_t s_out_stage[4];       /* qword being read from 0x10007000 */

static uint32_t s_ctrl;               /* IDP/AS/IVF/QST/MP1/PCT as written, plus ECD/SCD */
static uint32_t s_cmd, s_cmd_data;
static int s_busy, s_cmd_pending;
static int s_cbp;
static uint32_t s_th0, s_th1;
static uint8_t s_iq[2][64];          /* [0] intra, [1] non-intra, raster order */
static uint16_t s_vq[16];
static int s_dc_pred[3];
static uint32_t s_top_hi;             /* IPU_TOP bit 63 (BUSY) latched by the low-word read */
static uint32_t s_irq;                /* bit n: DMAC channel n finished; bit 31: IPU interrupt */
static int s_log = -1;
static unsigned long long s_cmd_count[16];

/* fiber */
enum { WAIT_NONE = 0, WAIT_IN = 1, WAIT_OUT = 2 };
static LPVOID s_worker, s_caller;
static int s_wait, s_in_worker, s_abort;
static unsigned s_wait_incnt;

#define CTRL_ECD 0x00004000u
#define CTRL_SCD 0x00008000u
#define CTRL_WMASK 0x07F30000u
#define IDP() ((int)((s_ctrl >> 16) & 3u))
#define AS()  ((int)((s_ctrl >> 20) & 1u))
#define IVF() ((int)((s_ctrl >> 21) & 1u))
#define QST() ((int)((s_ctrl >> 22) & 1u))
#define MP1() ((int)((s_ctrl >> 23) & 1u))
#define PCT() ((int)((s_ctrl >> 24) & 7u))

static const uint8_t scan_norm[64] = {
     0,  1,  8, 16,  9,  2,  3, 10, 17, 24, 32, 25, 18, 11,  4,  5,
    12, 19, 26, 33, 40, 48, 41, 34, 27, 20, 13,  6,  7, 14, 21, 28,
    35, 42, 49, 56, 57, 50, 43, 36, 29, 22, 15, 23, 30, 37, 44, 51,
    58, 59, 52, 45, 38, 31, 39, 46, 53, 60, 61, 54, 47, 55, 62, 63
};
static const uint8_t scan_alt[64] = {
     0,  8, 16, 24,  1,  9,  2, 10, 17, 25, 32, 40, 48, 56, 57, 49,
    41, 33, 26, 18,  3, 11,  4, 12, 19, 27, 34, 42, 50, 58, 35, 43,
    51, 59, 20, 28,  5, 13,  6, 14, 21, 29, 36, 44, 52, 60, 37, 45,
    53, 61, 22, 30,  7, 15, 23, 31, 38, 46, 54, 62, 39, 47, 55, 63
};
static const uint8_t nonlinear_qscale[32] = {
     0,  1,  2,  3,  4,  5,  6,  7,  8, 10, 12, 14, 16, 18, 20, 22,
    24, 28, 32, 36, 40, 44, 48, 52, 56, 64, 72, 80, 88, 96, 104, 112
};

static int ipu_log_on(void) {
    if (s_log < 0) {
        const char *e = getenv("MOH_IPU_LOG");
        s_log = (e && *e && *e != '0') ? atoi(e) : 0;
        if (e && *e && *e != '0' && s_log == 0) s_log = 1;
    }
    return s_log;
}

/* ---------------------------------------------------------------- guest memory */

static uint8_t *gptr(uint32_t addr) {
    if (!s_ctx) return NULL;
    if (addr & 0x80000000u) {          /* DMA SPR bit: scratchpad */
        return s_ctx->spr + (addr & (EE_SPR_SIZE - 16u));
    }
    return ee_ptr(s_ctx, addr & ~15u);
}

/* ---------------------------------------------------------------- DMA ch3 / ch4 */

static void d4_finish(void) {
    s_d4.chcr &= ~0x100u;
    g_dmac_stat |= 1u << 4;
    s_irq |= 1u << 4;
}

static void d3_finish(void) {
    s_d3.chcr &= ~0x100u;
    g_dmac_stat |= 1u << 3;
    s_irq |= 1u << 3;
}

/* After the current block of a source chain: does the transfer end? */
static int d4_ends_after_block(void) {
    if ((s_d4.chcr & 0x0Cu) == 0) return 1;              /* normal mode */
    uint32_t id = (s_d4.chcr >> 28) & 7u;
    if (id == 0 || id == 7) return 1;                     /* refe, end */
    if ((s_d4.chcr & 0x80000000u) && (s_d4.chcr & 0x80u)) return 1; /* IRQ with TIE */
    return 0;
}

static int s_d4_asp;

/* Read the tag at TADR. Returns 0 when the transfer ended. */
static int d4_read_tag(void) {
    uint8_t *t = gptr(s_d4.tadr);
    if (!t) { d4_finish(); return 0; }
    uint32_t lo, hi;
    memcpy(&lo, t, 4);
    memcpy(&hi, t + 4, 4);
    s_d4.chcr = (s_d4.chcr & 0xFFFFu) | (lo & 0xFFFF0000u);
    s_d4.qwc = lo & 0xFFFFu;
    uint32_t id = (lo >> 28) & 7u;
    if (ipu_log_on()) {
        static unsigned n;
        if (n < 8 && s_ctx) {
            static const uint8_t sig[8] = {0x00,0x00,0x01,0xB3,0x28,0x01,0xC0,0x14};
            for (uint32_t a2 = 0x100000; a2 + 8 < 0x2000000; a2++)
                if (s_ctx->ram[a2] == 0 && memcmp(s_ctx->ram + a2, sig, 8) == 0)
                    fprintf(stderr, "[IPU] seq header in RAM at %08X\n", a2);
        }
        if (n++ < 64) {
            uint8_t *dp = gptr(hi);
            fprintf(stderr, "[IPU] D4 tag @%08X: %08X %08X data=%02X%02X%02X%02X%02X%02X%02X%02X\n", s_d4.tadr, lo, hi,
                    dp ? dp[0] : 0, dp ? dp[1] : 0, dp ? dp[2] : 0, dp ? dp[3] : 0,
                    dp ? dp[4] : 0, dp ? dp[5] : 0, dp ? dp[6] : 0, dp ? dp[7] : 0);
        }
    }
    switch (id) {
        case 0: /* refe */
        case 3: /* ref */
        case 4: /* refs */
            s_d4.madr = hi;
            s_d4.tadr += 16u;
            break;
        case 1: /* cnt */
            s_d4.madr = s_d4.tadr + 16u;
            s_d4.tadr = s_d4.madr + s_d4.qwc * 16u;
            break;
        case 2: /* next */
            s_d4.madr = s_d4.tadr + 16u;
            s_d4.tadr = hi;
            break;
        case 5: /* call */
            s_d4.madr = s_d4.tadr + 16u;
            if (s_d4_asp == 0) s_d4.asr0 = s_d4.madr + s_d4.qwc * 16u;
            else s_d4.asr1 = s_d4.madr + s_d4.qwc * 16u;
            if (s_d4_asp < 2) s_d4_asp++;
            s_d4.tadr = hi;
            break;
        case 6: /* ret */
            s_d4.madr = s_d4.tadr + 16u;
            if (s_d4_asp > 0) {
                s_d4_asp--;
                s_d4.tadr = s_d4_asp ? s_d4.asr1 : s_d4.asr0;
            } else {
                s_d4.chcr = (s_d4.chcr & ~0x70000000u) | 0x70000000u; /* acts as end */
            }
            break;
        default: /* 7: end */
            s_d4.madr = s_d4.tadr + 16u;
            break;
    }
    if (s_d4.qwc == 0 && d4_ends_after_block()) { d4_finish(); return 0; }
    return 1;
}

/* Move one qword from ch4 into q. Returns 0 if ch4 has nothing (stopped or ended). */
static int d4_pull(uint8_t q[16]) {
    for (int guard = 0; guard < 4096; guard++) {
        if (!(s_d4.chcr & 0x100u)) return 0;
        if (s_d4.qwc > 0) {
            uint8_t *p = gptr(s_d4.madr);
            if (!p) { d4_finish(); return 0; }
            memcpy(q, p, 16);
            s_d4.madr += 16u;
            s_d4.qwc--;
            if (s_d4.qwc == 0 && d4_ends_after_block()) d4_finish();
            return 1;
        }
        if ((s_d4.chcr & 0x0Cu) == 0) { d4_finish(); return 0; } /* normal mode, QWC 0 */
        if (!d4_read_tag()) return 0;
    }
    d4_finish();
    return 0;
}

static void in_push(const uint8_t q[16]) {
    memcpy(s_in[(s_in_head + s_in_cnt) % INQ_CAP], q, 16);
    s_in_cnt++;
}

/* Prefetch from ch4 as the hardware FIFO does (8 qwords). */
static void in_fill(unsigned cap) {
    uint8_t q[16];
    while (s_in_cnt < cap && d4_pull(q)) in_push(q);
}

/* Output FIFO -> ch3 (memory). */
static void d3_drain(void) {
    if (!(s_d3.chcr & 0x100u)) return;
    while (s_out_cnt && s_d3.qwc) {
        uint8_t *p = gptr(s_d3.madr);
        if (p) memcpy(p, s_out[s_out_head], 16);
        s_out_head = (s_out_head + 1u) % OUTQ_CAP;
        s_out_cnt--;
        s_d3.madr += 16u;
        s_d3.qwc--;
    }
    if (s_d3.qwc == 0) d3_finish();
}

/* ---------------------------------------------------------------- worker fiber */

static void ipu_yield(int why) {
    if (!s_in_worker || !s_caller) { s_abort = 1; return; }
    s_wait = why;
    s_wait_incnt = s_in_cnt;
    if (s_log >= 2) fprintf(stderr, "[IPU] wait %s (cmd 0x%08X, in=%u bp=%u d4=%08X/%u d3=%08X/%u)\n",
                            why == WAIT_IN ? "input" : "output", s_cmd, s_in_cnt, s_bp, s_d4.chcr, s_d4.qwc,
                            s_d3.chcr, s_d3.qwc);
    SwitchToFiber(s_caller);
    s_wait = WAIT_NONE;
}

/* Ensure n bits are available after the bit pointer. */
static void need_bits(unsigned n) {
    while (!s_abort && s_in_cnt * 128u - s_bp < n) {
        uint8_t q[16];
        if (s_in_cnt < INQ_CAP && d4_pull(q)) { in_push(q); continue; }
        ipu_yield(WAIT_IN);
    }
}

static inline uint8_t in_byte(unsigned off) {
    unsigned qi = off >> 4;
    if (qi >= s_in_cnt) return 0;
    return s_in[(s_in_head + qi) % INQ_CAP][off & 15u];
}

/* The next 32 bits (zero past the end of the data). */
static uint32_t peek32(void) {
    unsigned off = s_bp >> 3, sh = s_bp & 7u;
    uint64_t v = 0;
    for (int k = 0; k < 5; k++) v = (v << 8) | in_byte(off + (unsigned)k);
    return (uint32_t)((v << (24u + sh)) >> 32);
}

static void dumpbits(unsigned n) {
    s_bp += n;
    while (s_bp >= 128u && s_in_cnt) {
        s_in_head = (s_in_head + 1u) % INQ_CAP;
        s_in_cnt--;
        s_bp -= 128u;
    }
}

static uint32_t getbits(unsigned n) {
    if (n == 0) return 0;
    need_bits(n);
    uint32_t v = peek32() >> (32u - n);
    dumpbits(n);
    return v;
}

/* Reads at most one qword ahead at a time, so the input queue stays within the hardware FIFO depth
 * (8 + 2 qwords) even for CSC (384 bytes per macroblock) and PACK (1024): libmpeg's
 * sceIpuStopDMA / RestartDMA rewinds ch4 by the IFC/FP it reads back. */
static void read_bytes(uint8_t *dst, unsigned n) {
    while (n) {
        unsigned c = n < 16u ? n : 16u;
        need_bits(c * 8u);
        if (s_abort) { memset(dst, 0, n); return; }
        if ((s_bp & 7u) == 0) {
            unsigned off = s_bp >> 3;
            for (unsigned k = 0; k < c; k++) dst[k] = in_byte(off + k);
            dumpbits(c * 8u);
        } else {
            for (unsigned k = 0; k < c; k++) dst[k] = (uint8_t)getbits(8);
        }
        dst += c;
        n -= c;
    }
}

static void out_qword(const void *q) {
    for (;;) {
        d3_drain();
        if (s_out_cnt < OUTQ_CAP || s_abort) break;
        ipu_yield(WAIT_OUT);
        if (s_abort) return;
    }
    if (s_abort) return;
    memcpy(s_out[(s_out_head + s_out_cnt) % OUTQ_CAP], q, 16);
    s_out_cnt++;
    d3_drain();
}

static void out_bytes(const uint8_t *src, unsigned n) {
    for (unsigned k = 0; k + 16u <= n && !s_abort; k += 16u) out_qword(src + k);
}

/* ---------------------------------------------------------------- VLC decoding */

static uint32_t vdec_mbai(void) {
    need_bits(16);
    uint32_t b = peek32();
    const MBAtab *m;
    if (b >= 0x10000000u) m = MBA_5 + ((b >> 27) - 2u);
    else if (b >= 0x03000000u) m = MBA_11 + ((b >> 21) - 24u);
    else {
        uint32_t c = b >> 21;
        /* escape and stuffing return the bare code, as PCSX2 does (libmpeg compares them) */
        if (c == 8) { dumpbits(11); return 0x23u; }                /* macroblock_escape */
        if (c == 15 && MP1()) { dumpbits(11); return 0x22u; }      /* stuffing */
        return 0;                                                      /* start code / error */
    }
    dumpbits(m->len);
    return ((uint32_t)m->mba + 1u) | ((uint32_t)m->len << 16);
}

static uint32_t vdec_mbtype(void) {
    need_bits(16);
    uint32_t b = peek32();
    const MBtab *t;
    switch (PCT()) {
        case 1: { /* I */
            uint32_t v = b >> 30;
            if (v == 0) return 0;
            t = MB_I + (v >> 1);
            break;
        }
        case 2: { /* P */
            uint32_t v = b >> 26;
            if (v == 0) return 0;
            t = MB_P + (v >> 1);
            break;
        }
        case 3: /* B */
            t = MB_B + (b >> 26);
            break;
        case 4: /* D */
            if (!(b >> 31)) return 0;
            dumpbits(1);
            return MACROBLOCK_INTRA | (1u << 16);
        default:
            return 0;
    }
    dumpbits(t->len);
    return (uint32_t)t->modes | ((uint32_t)t->len << 16);
}

static uint32_t vdec_motion(void) {
    need_bits(16);
    uint32_t b = peek32();
    if (b & 0x80000000u) { dumpbits(1); return 1u << 16; }
    const MVtab *t = (b >= 0x0C000000u) ? MV_4 + (b >> 28) : MV_10 + (b >> 22);
    int delta = t->delta + 1;
    dumpbits(t->len);
    if (getbits(1)) delta = -delta;
    /* PCSX2 layout: the signed delta (sign-extended to 32 bits) OR the code length << 16 */
    return (uint32_t)delta | ((uint32_t)t->len << 16);
}

static uint32_t vdec_dmv(void) {
    need_bits(2);
    const DMVtab *t = DMV_2 + (peek32() >> 30);
    dumpbits(t->len);
    return (uint32_t)(int32_t)t->dmv | ((uint32_t)t->len << 16);
}

static int get_cbp(void) {
    need_bits(9);
    uint32_t b = peek32();
    const CBPtab *t = (b >= 0x20000000u) ? CBP_7 + ((b >> 25) - 16u) : CBP_9 + (b >> 23);
    dumpbits(t->len);
    return t->cbp;
}

static int dc_diff_value(unsigned size) {
    if (size == 0) return 0;
    int v = (int)getbits(size);
    if (!(v >> (size - 1u))) v -= (1 << size) - 1;
    return v;
}

static int get_dc_diff(int chroma) {
    need_bits(24);
    uint32_t b = peek32();
    const DCtab *t;
    if (b < 0xF8000000u) {
        t = (chroma ? DC_chrom_5 : DC_lum_5) + (b >> 27);
        if (t->size == 0) { dumpbits(chroma ? 2 : 3); return 0; }
        dumpbits(t->len);
        return dc_diff_value(t->size);
    }
    if (chroma) {
        t = DC_long + ((b >> 22) - 0x3E0u);
        dumpbits(t->len + 1u);
    } else {
        t = DC_long + ((b >> 23) - 0x1E0u);
        dumpbits(t->len);
    }
    return dc_diff_value(t->size);
}

/* One run/level pair. Returns 1 with *i/*level set, 0 at end of block, -1 on a bad code. */
static int get_coef(int b15, int first, int *i, int *level) {
    need_bits(24);
    uint32_t b = peek32();
    const DCTtab *t = NULL;
    unsigned extra = 0;
    if (!b15 && b >= 0x28000000u) t = (first ? DCT_B14DC_5 : DCT_B14AC_5) + ((b >> 27) - 5u);
    else if (b >= 0x04000000u) t = (b15 ? DCT_B15_8 : DCT_B14_8) + ((b >> 24) - 4u);
    else if (b >= 0x02000000u) t = (b15 ? DCT_B15_10 : DCT_B14_10) + ((b >> 22) - 8u);
    else if (b >= 0x00800000u) t = DCT_13 + ((b >> 19) - 16u);
    else if (b >= 0x00200000u) t = DCT_15 + ((b >> 17) - 16u);
    else { t = DCT_16 + (b >> 16); extra = 16; }

    int ni = *i + t->run;
    if (ni < 64) {
        dumpbits(t->len + extra);
        int s = (int)getbits(1);
        *level = s ? -(int)t->level : (int)t->level;
        *i = ni;
        return 1;
    }
    if (t->run == 65 && t->len == 12) { /* escape: 6-bit run, then the level */
        ni = *i + 1 + (int)((b >> 20) & 0x3Fu);
        if (ni >= 64) return -1;
        dumpbits(12);
        int lv;
        if (MP1()) { /* MPEG-1: 8-bit signed level; 0 and -128 extend with 8 more bits */
            lv = (int)getbits(8);
            if (lv & 0x80) lv -= 0x100;
            if (!(lv & 0x7F)) lv = (int)getbits(8) + 2 * lv;
            if (lv == 0) return -1;
        } else { /* MPEG-2: 12-bit signed level */
            lv = (int)getbits(12);
            if (lv & 0x800) lv -= 0x1000;
            if (lv == 0 || lv == -2048) return -1;
        }
        *level = lv;
        *i = ni;
        return 1;
    }
    if (extra || t->len == 0) return -1;     /* invalid code */
    dumpbits(t->len);                        /* end of block */
    return 0;
}

/* ---------------------------------------------------------------- IDCT (libmpeg2 idct.c) */

#define W1 2841
#define W2 2676
#define W3 2408
#define W5 1609
#define W6 1108
#define W7 565
#define BUTTERFLY(t0,t1,W0,W1_,d0,d1) do { int tmp = W0 * (d0 + d1); t0 = tmp + (W1_ - W0) * d1; t1 = tmp - (W1_ + W0) * d0; } while (0)

static void idct_row(int16_t *block) {
    int d0, d1, d2, d3, a0, a1, a2, a3, b0, b1, b2, b3, t0, t1, t2, t3;
    if (!(block[1] | block[2] | block[3] | block[4] | block[5] | block[6] | block[7])) {
        int16_t v = (int16_t)(block[0] >> 1);
        for (int k = 0; k < 8; k++) block[k] = v;
        return;
    }
    d0 = (block[0] << 11) + 2048; d1 = block[1]; d2 = block[2] << 11; d3 = block[3];
    t0 = d0 + d2; t1 = d0 - d2;
    BUTTERFLY(t2, t3, W6, W2, d3, d1);
    a0 = t0 + t2; a1 = t1 + t3; a2 = t1 - t3; a3 = t0 - t2;
    d0 = block[4]; d1 = block[5]; d2 = block[6]; d3 = block[7];
    BUTTERFLY(t0, t1, W7, W1, d3, d0);
    BUTTERFLY(t2, t3, W3, W5, d1, d2);
    b0 = t0 + t2; b3 = t1 + t3; t0 -= t2; t1 -= t3;
    b1 = ((t0 + t1) >> 8) * 181; b2 = ((t0 - t1) >> 8) * 181;
    block[0] = (int16_t)((a0 + b0) >> 12); block[1] = (int16_t)((a1 + b1) >> 12);
    block[2] = (int16_t)((a2 + b2) >> 12); block[3] = (int16_t)((a3 + b3) >> 12);
    block[4] = (int16_t)((a3 - b3) >> 12); block[5] = (int16_t)((a2 - b2) >> 12);
    block[6] = (int16_t)((a1 - b1) >> 12); block[7] = (int16_t)((a0 - b0) >> 12);
}

static void idct_col(int16_t *block) {
    int d0, d1, d2, d3, a0, a1, a2, a3, b0, b1, b2, b3, t0, t1, t2, t3;
    d0 = (block[8*0] << 11) + 65536; d1 = block[8*1]; d2 = block[8*2] << 11; d3 = block[8*3];
    t0 = d0 + d2; t1 = d0 - d2;
    BUTTERFLY(t2, t3, W6, W2, d3, d1);
    a0 = t0 + t2; a1 = t1 + t3; a2 = t1 - t3; a3 = t0 - t2;
    d0 = block[8*4]; d1 = block[8*5]; d2 = block[8*6]; d3 = block[8*7];
    BUTTERFLY(t0, t1, W7, W1, d3, d0);
    BUTTERFLY(t2, t3, W3, W5, d1, d2);
    b0 = t0 + t2; b3 = t1 + t3; t0 -= t2; t1 -= t3;
    b1 = ((t0 + t1) >> 8) * 181; b2 = ((t0 - t1) >> 8) * 181;
    block[8*0] = (int16_t)((a0 + b0) >> 17); block[8*1] = (int16_t)((a1 + b1) >> 17);
    block[8*2] = (int16_t)((a2 + b2) >> 17); block[8*3] = (int16_t)((a3 + b3) >> 17);
    block[8*4] = (int16_t)((a3 - b3) >> 17); block[8*5] = (int16_t)((a2 - b2) >> 17);
    block[8*6] = (int16_t)((a1 - b1) >> 17); block[8*7] = (int16_t)((a0 - b0) >> 17);
}

/* libmpeg2's C IDCT reads each row and column in the order 0 2 4 6 1 3 5 7 (it permutes its scan
 * tables to match, mpeg2_idct_init); coefficients here are in raster order, so permute first. */
static void idct8x8(int16_t *blk) {
    int16_t tmp[64];
    for (int j = 0; j < 64; j++) tmp[((j & 0x36) >> 1) | ((j & 0x09) << 2)] = blk[j];
    memcpy(blk, tmp, sizeof(tmp));
    for (int k = 0; k < 8; k++) idct_row(blk + 8 * k);
    for (int k = 0; k < 8; k++) idct_col(blk + k);
}

/* ---------------------------------------------------------------- blocks and macroblocks */

/* Decode one 8x8 block into blk (dequantised coefficients scaled by 16, IDCT input).
 * cc: 0 luma, 1 Cb, 2 Cr. Returns 0, or -1 on a bitstream error. */
static int decode_block(int16_t blk[64], int intra, int cc, int qscale) {
    const uint8_t *scan = AS() ? scan_alt : scan_norm;
    const uint8_t *W = s_iq[intra ? 0 : 1];
    int coef[64];
    memset(coef, 0, sizeof(coef));
    int i, parity = 0, err = 0;
    int mpeg1 = MP1();

    if (intra) {
        int diff = get_dc_diff(cc != 0);
        s_dc_pred[cc] += diff;
        int dc = mpeg1 ? s_dc_pred[cc] * 8 : s_dc_pred[cc] << (3 - IDP());
        coef[0] = dc;
        parity = dc;
        i = 0;
    } else {
        i = -1;
    }
    int first = !intra;
    for (int n = 0; n < 64 && !s_abort; n++) {
        int level = 0;
        int r = get_coef(intra ? (mpeg1 ? 0 : IVF()) : 0, first, &i, &level);
        first = 0;
        if (r == 0) break;
        if (r < 0) { err = -1; break; }
        int j = scan[i];
        int mag = level < 0 ? -level : level;
        int v;
        if (intra) v = (mag * W[j] * qscale) >> 4;
        else v = ((2 * mag + 1) * W[j] * qscale) >> 5;
        if (mpeg1 && v != 0 && !(v & 1)) v -= 1;      /* MPEG-1 oddification */
        if (level < 0) v = -v;
        if (v > 2047) v = 2047;
        if (v < -2048) v = -2048;
        coef[j] = v;
        parity ^= v;
    }
    if (!mpeg1 && !(parity & 1)) coef[63] ^= 1;       /* mismatch control */
    for (int k = 0; k < 64; k++) blk[k] = (int16_t)(coef[k] * 16);
    return err;
}

static void set_scd_from_stream(void) {
    /* Start code detection after a command, when the data is already here. */
    if (s_in_cnt * 128u - s_bp >= 24u && (peek32() >> 8) == 1u) s_ctrl |= CTRL_SCD;
}

static double s_st_bdec[2][3]; static unsigned s_st_nb[2];
static double s_st_csc[3]; static unsigned s_st_nc, s_st_pic;
static void stats_flush(void) {
    if (s_log < 3 || s_st_pic > 12) return;
    fprintf(stderr, "[IPUSTAT] pic %u: intra %u (Y %.1f Cb %.1f Cr %.1f) inter %u (Y %.1f Cb %.1f Cr %.1f) | csc %u (Y %.1f Cb %.1f Cr %.1f)\n",
            s_st_pic, s_st_nb[1], s_st_nb[1] ? s_st_bdec[1][0] / s_st_nb[1] : 0, s_st_nb[1] ? s_st_bdec[1][1] / s_st_nb[1] : 0,
            s_st_nb[1] ? s_st_bdec[1][2] / s_st_nb[1] : 0, s_st_nb[0], s_st_nb[0] ? s_st_bdec[0][0] / s_st_nb[0] : 0,
            s_st_nb[0] ? s_st_bdec[0][1] / s_st_nb[0] : 0, s_st_nb[0] ? s_st_bdec[0][2] / s_st_nb[0] : 0,
            s_st_nc, s_st_nc ? s_st_csc[0] / s_st_nc : 0, s_st_nc ? s_st_csc[1] / s_st_nc : 0, s_st_nc ? s_st_csc[2] / s_st_nc : 0);
    s_st_pic++;
    memset(s_st_bdec, 0, sizeof(s_st_bdec)); memset(s_st_nb, 0, sizeof(s_st_nb));
    memset(s_st_csc, 0, sizeof(s_st_csc)); s_st_nc = 0;
}

static void cmd_bdec(uint32_t c) {
    int qsc = (int)((c >> 16) & 0x1Fu);
    int dt = (int)((c >> 25) & 1u), dcr = (int)((c >> 26) & 1u), mbi = (int)((c >> 27) & 1u);
    int qscale = QST() ? nonlinear_qscale[qsc] : qsc * 2;
    static int16_t mb[384];
    int16_t blk[64];
    if (dcr) {
        int p = MP1() ? 128 : (128 << IDP());
        s_dc_pred[0] = s_dc_pred[1] = s_dc_pred[2] = p;
    }
    int cbp = mbi ? 0x3F : get_cbp();
    s_cbp = cbp;
    memset(mb, 0, sizeof(mb));
    for (int b = 0; b < 6 && !s_abort; b++) {
        if (!(cbp & (0x20 >> b))) continue;
        if (decode_block(blk, mbi, b < 4 ? 0 : b - 3, qscale) < 0) s_ctrl |= CTRL_ECD;
        idct8x8(blk);
        int16_t *dst;
        int stride;
        if (b < 4) {
            if (dt) { dst = mb + (b >> 1) * 16 + (b & 1) * 8; stride = 32; }
            else    { dst = mb + (b >> 1) * 128 + (b & 1) * 8; stride = 16; }
        } else {
            dst = mb + 256 + (b - 4) * 64;
            stride = 8;
        }
        for (int y = 0; y < 8; y++) {
            for (int x = 0; x < 8; x++) {
                int v = blk[y * 8 + x];
                if (mbi) v = v < 0 ? 0 : (v > 255 ? 255 : v);
                dst[y * stride + x] = (int16_t)v;
            }
        }
    }
    if (s_abort) return;
    if (s_log >= 3) {
        double a[3] = {0, 0, 0};
        for (int k = 0; k < 256; k++) a[0] += mb[k];
        for (int k = 0; k < 64; k++) { a[1] += mb[256 + k]; a[2] += mb[320 + k]; }
        s_st_bdec[mbi][0] += a[0] / 256; s_st_bdec[mbi][1] += a[1] / 64; s_st_bdec[mbi][2] += a[2] / 64;
        s_st_nb[mbi]++;
        if (s_log >= 4 && s_st_pic < 2 && s_st_nb[mbi] < 4) {
            fprintf(stderr, "[IPUMB] mbi=%d cbp=%02X dt=%d c=%08X Y:", mbi, cbp, dt, c);
            for (int k = 0; k < 16; k++) fprintf(stderr, " %d", mb[k]);
            fprintf(stderr, " Cb:");
            for (int k = 0; k < 8; k++) fprintf(stderr, " %d", mb[256 + k]);
            fprintf(stderr, "\n");
        }
    }
    out_bytes((const uint8_t *)mb, sizeof(mb));
    set_scd_from_stream();
}

/* RGB from one RAW8 macroblock (Y 16x16, Cb 8x8, Cr 8x8); BT.601 studio range as the IPU. */
static void csc_mb(const uint8_t *in, uint8_t rgba[16][16][4]) {
    const uint8_t *Y = in, *Cb = in + 256, *Cr = in + 320;
    for (int y = 0; y < 16; y++) {
        for (int x = 0; x < 16; x++) {
            int y16 = Y[y * 16 + x] - 16;
            int lum = (y16 < 0 ? 0 : y16) * 0x95;  /* PCSX2 clamps Y-16 at 0 */
            int cb = Cb[(y >> 1) * 8 + (x >> 1)] - 128;
            int cr = Cr[(y >> 1) * 8 + (x >> 1)] - 128;
            int r = (lum + cr * 0xCC + 0x40) >> 7;
            int g = (lum - cr * 0x68 - cb * 0x32 + 0x40) >> 7;
            int b = (lum + cb * 0x102 + 0x40) >> 7;
            r = r < 0 ? 0 : (r > 255 ? 255 : r);
            g = g < 0 ? 0 : (g > 255 ? 255 : g);
            b = b < 0 ? 0 : (b > 255 ? 255 : b);
            int a = 0x80;
            if (r < (int)s_th0 && g < (int)s_th0 && b < (int)s_th0) { r = g = b = 0; a = 0; }
            else if (r < (int)s_th1 && g < (int)s_th1 && b < (int)s_th1) a = 0x40;
            rgba[y][x][0] = (uint8_t)r;
            rgba[y][x][1] = (uint8_t)g;
            rgba[y][x][2] = (uint8_t)b;
            rgba[y][x][3] = (uint8_t)a;
        }
    }
}

static const int dither4[4][4] = { {-4, 0, -3, 1}, {2, -2, 3, -1}, {-3, 1, -4, 0}, {3, -1, 2, -2} };

static uint16_t to_rgb16(const uint8_t *p, int x, int y, int dte) {
    int r = p[0], g = p[1], b = p[2];
    if (dte) {
        int d = dither4[y & 3][x & 3];
        r += d; g += d; b += d;
        r = r < 0 ? 0 : (r > 255 ? 255 : r);
        g = g < 0 ? 0 : (g > 255 ? 255 : g);
        b = b < 0 ? 0 : (b > 255 ? 255 : b);
    }
    return (uint16_t)((r >> 3) | ((g >> 3) << 5) | ((b >> 3) << 10) | (p[3] == 0x40 ? 0x8000 : 0)  /* as PCSX2: only the SETTH half-alpha */);
}

static void out_rgb(uint8_t rgba[16][16][4], int ofm, int dte) {
    if (!ofm) {
        out_bytes(&rgba[0][0][0], 1024);
    } else {
        static uint16_t px[256];
        for (int y = 0; y < 16; y++)
            for (int x = 0; x < 16; x++) px[y * 16 + x] = to_rgb16(rgba[y][x], x, y, dte);
        out_bytes((const uint8_t *)px, 512);
    }
}

/* Debug: MOH_IPU_DUMP=<dir> writes the CSC output of each picture as <dir>/cscNNNN.ppm
 * (MOH_IPU_DUMP_W = picture width, default 640). A picture ends with a CSC shorter than 1023
 * macroblocks. */
static const char *s_dump_dir;
static int s_dump_init;
static unsigned s_dump_mbs, s_dump_n;
static uint8_t *s_dump_buf;

static void csc_dump_mb(uint8_t rgba[16][16][4], unsigned mbc_this) {
    if (!s_dump_init) {
        s_dump_init = 1;
        const char *e = getenv("MOH_IPU_DUMP");
        if (e && *e) { s_dump_dir = e; s_dump_buf = (uint8_t *)malloc(4096u * 1024u); }
    }
    if (!s_dump_buf) return;
    if (s_dump_mbs < 4096u) memcpy(s_dump_buf + s_dump_mbs * 1024u, rgba, 1024);
    s_dump_mbs++;
    (void)mbc_this;
}

static void csc_dump_flush(void) {
    if (!s_dump_buf || !s_dump_mbs) return;
    const char *we = getenv("MOH_IPU_DUMP_W");
    unsigned w = (we && atoi(we) > 0) ? (unsigned)atoi(we) : 640u, mbw = w / 16u;
    unsigned mbs = s_dump_mbs < 4096u ? s_dump_mbs : 4096u, mbh = (mbs + mbw - 1u) / mbw;
    char path[512];
    snprintf(path, sizeof(path), "%s/csc%04u.ppm", s_dump_dir, s_dump_n++);
    FILE *f = fopen(path, "wb");
    if (f) {
        fprintf(f, "P6\n%u %u\n255\n", w, mbh * 16u);
        for (unsigned y = 0; y < mbh * 16u; y++) {
            for (unsigned x = 0; x < w; x++) {
                unsigned mb = (y / 16u) * mbw + x / 16u;
                const uint8_t *p = (mb < mbs) ? s_dump_buf + mb * 1024u + ((y & 15u) * 16u + (x & 15u)) * 4u
                                              : (const uint8_t *)"\0\0\0\0";
                fwrite(p, 1, 3, f);
            }
        }
        fclose(f);
    }
    s_dump_mbs = 0;
}

/* Host time spent inside the IPU worker fiber (QueryPerformanceCounter ticks), for the log. */
static long long s_worker_ticks;

/* GIF kick count (gs/gs.c) at the last CSC: the movie player is running (gs/gs.c paces PATH3 then).
 * Guest-driven rather than wall-clock, so a host stall between pictures does not end it.
 * A movie does about 2-3 kicks per picture. */
#define IPU_CSC_GRACE_KICKS   120u
#define IPU_CLOSE_GRACE_KICKS 90u
static uint64_t s_last_csc_kick;
static int s_movie_seen;

int ipu_movie_active(void) {
    if (!s_movie_seen) return 0;
    return (gs_get_kick_count() - s_last_csc_kick) < IPU_CSC_GRACE_KICKS;
}

static void cmd_csc(uint32_t c) {
    unsigned mbc = c & 0x7FFu;
    int dte = (int)((c >> 26) & 1u), ofm = (int)((c >> 27) & 1u);
    static uint8_t in[384];
    static uint8_t rgba[16][16][4];
    s_last_csc_kick = gs_get_kick_count();
    s_movie_seen = 1;
    for (unsigned m = 0; m < mbc && !s_abort; m++) {
        read_bytes(in, 384);
        if (s_abort) return;
        if (s_log >= 3) {
            double a[3] = {0, 0, 0};
            for (int k = 0; k < 256; k++) a[0] += in[k];
            for (int k = 0; k < 64; k++) { a[1] += in[256 + k]; a[2] += in[320 + k]; }
            s_st_csc[0] += a[0] / 256; s_st_csc[1] += a[1] / 64; s_st_csc[2] += a[2] / 64; s_st_nc++;
            if (s_log >= 4 && s_st_pic < 2 && s_st_nc < 4) {
                fprintf(stderr, "[IPUCSC] Y:");
                for (int k = 0; k < 16; k++) fprintf(stderr, " %d", in[k]);
                fprintf(stderr, " Cb:");
                for (int k = 0; k < 8; k++) fprintf(stderr, " %d", in[256 + k]);
                fprintf(stderr, "\n");
            }
        }
        csc_mb(in, rgba);
        csc_dump_mb(rgba, mbc);
        out_rgb(rgba, ofm, dte);
    }
    if (mbc < 1023u) {
        static unsigned pics;
        pics++;
        if (ipu_log_on() && (pics % 30u) == 0) {
            LARGE_INTEGER f;
            QueryPerformanceFrequency(&f);
            fprintf(stderr, "[IPU] %u pictures converted (tick %lu, IPU worker %lld ms)\n", pics,
                    (unsigned long)GetTickCount(), s_worker_ticks * 1000 / f.QuadPart);
        }
        csc_dump_flush();
        stats_flush();
    }
}

static void cmd_pack(uint32_t c) {
    unsigned mbc = c & 0x7FFu;
    int dte = (int)((c >> 26) & 1u), ofm = (int)((c >> 27) & 1u);
    static uint8_t rgba[16][16][4];
    for (unsigned m = 0; m < mbc && !s_abort; m++) {
        read_bytes(&rgba[0][0][0], 1024);
        if (s_abort) return;
        if (ofm) {
            out_rgb(rgba, 1, dte);
        } else { /* INDX4: nearest VQ CLUT entry */
            static uint8_t idx[128];
            for (int k = 0; k < 256; k++) {
                const uint8_t *p = rgba[k >> 4][k & 15];
                int best = 0, bestd = 1 << 30;
                for (int e = 0; e < 16; e++) {
                    int r = (s_vq[e] & 31) << 3, g = ((s_vq[e] >> 5) & 31) << 3, b = ((s_vq[e] >> 10) & 31) << 3;
                    int d = (r - p[0]) * (r - p[0]) + (g - p[1]) * (g - p[1]) + (b - p[2]) * (b - p[2]);
                    if (d < bestd) { bestd = d; best = e; }
                }
                if (k & 1) idx[k >> 1] |= (uint8_t)(best << 4); else idx[k >> 1] = (uint8_t)best;
            }
            out_bytes(idx, 128);
        }
    }
}

/* IDEC: decode a whole intra slice stream to RGB (ISO 13818-2 I-picture slices). Sony libmpeg
 * decodes with BDEC + CSC, so this path is a straightforward implementation, not tuned. */
static void cmd_idec(uint32_t c) {
    int qsc = (int)((c >> 16) & 0x1Fu);
    int dtd = (int)((c >> 24) & 1u), sgn = (int)((c >> 25) & 1u);
    int dte = (int)((c >> 26) & 1u), ofm = (int)((c >> 27) & 1u);
    static int16_t mb16[384];
    static uint8_t mb8[384];
    static uint8_t rgba[16][16][4];
    int16_t blk[64];
    int p = 128 << IDP();
    s_dc_pred[0] = s_dc_pred[1] = s_dc_pred[2] = p;
    int first = 1;
    for (int guard = 0; guard < 100000 && !s_abort; guard++) {
        if (!first) {
            /* macroblock_address_increment: must be 1 inside an I slice; else end */
            need_bits(32);
            uint32_t b = peek32();
            while ((b >> 21) == 15u || (b >> 21) == 8u) { dumpbits(11); need_bits(32); b = peek32(); }
            if (b < 0x10000000u) break;            /* start code or error: end */
            uint32_t inc = vdec_mbai() & 0xFFFFu;
            if (inc != 1) { s_ctrl |= CTRL_ECD; break; }
        }
        first = 0;
        uint32_t mt = vdec_mbtype();
        if (!(mt & MACROBLOCK_INTRA)) { s_ctrl |= CTRL_ECD; break; }
        if (mt & MACROBLOCK_QUANT) qsc = (int)getbits(5);
        int dt = dtd ? (int)getbits(1) : 0;
        int qscale = QST() ? nonlinear_qscale[qsc] : qsc * 2;
        memset(mb16, 0, sizeof(mb16));
        for (int bi = 0; bi < 6 && !s_abort; bi++) {
            if (decode_block(blk, 1, bi < 4 ? 0 : bi - 3, qscale) < 0) s_ctrl |= CTRL_ECD;
            idct8x8(blk);
            int16_t *dst; int stride;
            if (bi < 4) {
                if (dt) { dst = mb16 + (bi >> 1) * 16 + (bi & 1) * 8; stride = 32; }
                else    { dst = mb16 + (bi >> 1) * 128 + (bi & 1) * 8; stride = 16; }
            } else { dst = mb16 + 256 + (bi - 4) * 64; stride = 8; }
            for (int y = 0; y < 8; y++)
                for (int x = 0; x < 8; x++) dst[y * stride + x] = blk[y * 8 + x];
        }
        for (int k = 0; k < 384; k++) {
            int v = mb16[k];
            mb8[k] = (uint8_t)(v < 0 ? 0 : (v > 255 ? 255 : v));
        }
        csc_mb(mb8, rgba);
        if (sgn) {
            for (int y = 0; y < 16; y++)
                for (int x = 0; x < 16; x++)
                    for (int ch = 0; ch < 3; ch++) rgba[y][x][ch] = (uint8_t)(rgba[y][x][ch] - 128);
        }
        out_rgb(rgba, ofm, dte);
    }
    set_scd_from_stream();
}

static void ipu_exec(uint32_t c) {
    uint32_t code = c >> 28;
    unsigned fb = c & 0x3Fu;
    if (code < 16) s_cmd_count[code]++;
    switch (code) {
        case 1: /* IDEC */
            need_bits(fb); dumpbits(fb);
            cmd_idec(c);
            break;
        case 2: /* BDEC */
            need_bits(fb); dumpbits(fb);
            cmd_bdec(c);
            break;
        case 3: { /* VDEC */
            need_bits(fb); dumpbits(fb);
            uint32_t r = 0;
            switch ((c >> 26) & 3u) {
                case 0: r = vdec_mbai(); break;
                case 1: r = vdec_mbtype(); break;
                case 2: r = vdec_motion(); break;
                case 3: r = vdec_dmv(); break;
            }
            s_cmd_data = r;
            set_scd_from_stream();
            break;
        }
        case 4: /* FDEC */
            need_bits(fb); dumpbits(fb);
            need_bits(32);
            s_cmd_data = peek32();
            set_scd_from_stream();
            if (ipu_log_on()) {
                static unsigned n;
                if (n++ < 64) fprintf(stderr, "[IPU] FDEC -> 0x%08X\n", s_cmd_data);
            }
            break;
        case 5: { /* SETIQ */
            need_bits(fb); dumpbits(fb);
            uint8_t m[64];
            read_bytes(m, 64);
            int which = (int)((c >> 27) & 1u);
            for (int k = 0; k < 64; k++) s_iq[which][scan_norm[k]] = m[k];
            break;
        }
        case 6: { /* SETVQ */
            uint8_t m[32];
            read_bytes(m, 32);
            for (int k = 0; k < 16; k++) s_vq[k] = (uint16_t)(m[2 * k] | (m[2 * k + 1] << 8));
            break;
        }
        case 7: cmd_csc(c); break;
        case 8: cmd_pack(c); break;
        default: break;
    }
}

static void WINAPI ipu_worker_main(LPVOID arg) {
    (void)arg;
    for (;;) {
        if (s_cmd_pending) {
            s_cmd_pending = 0;
            ipu_exec(s_cmd);
            s_busy = 0;
            s_abort = 0;
            s_irq |= 1u << 31;
        }
        s_wait = WAIT_NONE;
        SwitchToFiber(s_caller);
    }
}

static void fire_irqs(EEContext *ctx) {
    uint32_t irq = s_irq;
    s_irq = 0;
    if (irq & (1u << 3)) moh_fire_dmac(ctx, 3);
    if (irq & (1u << 4)) moh_fire_dmac(ctx, 4);
    if (irq & (1u << 31)) moh_fire_intc(ctx, 8);
}

/* Run the pending/blocked command as far as it can go. */
static void ipu_service(EEContext *ctx) {
    s_ctx = ctx;
    d3_drain();
    if (!s_busy || s_wait != WAIT_IN) in_fill(8);
    if (s_busy && !s_in_worker) {
        int go = 1;
        if (s_wait == WAIT_IN) go = (s_d4.chcr & 0x100u) || s_in_cnt != s_wait_incnt;
        else if (s_wait == WAIT_OUT) go = s_out_cnt < OUTQ_CAP || ((s_d3.chcr & 0x100u) && s_d3.qwc);
        if (go) {
            if (!IsThreadAFiber()) {
                /* No fiber yet (cannot happen after SetupThread): run inline, no waiting. */
                s_in_worker = 1; s_caller = NULL;
                if (s_cmd_pending) { s_cmd_pending = 0; ipu_exec(s_cmd); }
                s_busy = 0; s_abort = 0; s_in_worker = 0;
            } else {
                if (!s_worker) s_worker = CreateFiber(256 * 1024, ipu_worker_main, NULL);
                s_caller = GetCurrentFiber();
                s_in_worker = 1;
                LARGE_INTEGER t0, t1;
                QueryPerformanceCounter(&t0);
                SwitchToFiber(s_worker);
                QueryPerformanceCounter(&t1);
                s_worker_ticks += t1.QuadPart - t0.QuadPart;
                s_in_worker = 0;
            }
            d3_drain();
            if (!s_busy) in_fill(8);
        }
    }
    if (s_irq) fire_irqs(ctx);
}

static void ipu_reset(void) {
    if (s_worker && !s_in_worker && s_busy) {
        /* abandon the command in flight: a fresh fiber starts clean */
        DeleteFiber(s_worker);
        s_worker = NULL;
    }
    s_busy = s_cmd_pending = 0;
    s_wait = WAIT_NONE;
    s_abort = 0;
    s_in_head = s_in_cnt = 0;
    s_bp = 0;
    s_out_head = s_out_cnt = 0;
    s_ctrl = 0;
    s_cmd_data = 0;
    s_cbp = 0;
    s_th0 = s_th1 = 0;
    s_dc_pred[0] = s_dc_pred[1] = s_dc_pred[2] = 128;
}

static void ipu_write_cmd(EEContext *ctx, uint32_t val) {
    if (s_busy) {
        if (ipu_log_on()) fprintf(stderr, "[IPU] command 0x%08X while busy (0x%08X) ignored\n", val, s_cmd);
        return;
    }
    s_ctrl &= ~(CTRL_ECD | CTRL_SCD);
    s_cmd = val;
    uint32_t code = val >> 28;
    if (ipu_log_on()) {
        static unsigned n;
        if (n++ < 400 || code == 1 || code == 0 || s_log >= 2)
            fprintf(stderr, "[IPU] cmd 0x%08X ctrl=0x%08X bp=%u in=%u d4=%08X/%u\n", val, s_ctrl, s_bp,
                    s_in_cnt, s_d4.chcr, s_d4.qwc);
    }
    if (code == 0) { /* BCLR */
        s_cmd_count[0]++;
        s_in_head = s_in_cnt = 0;
        s_bp = val & 0x7Fu;
        s_ctx = ctx;
        in_fill(8);
        s_irq |= 1u << 31;
        if (s_irq) fire_irqs(ctx);
        return;
    }
    if (code == 9) { /* SETTH */
        s_cmd_count[9]++;
        s_th0 = val & 0x1FFu;
        s_th1 = (val >> 16) & 0x1FFu;
        s_irq |= 1u << 31; /* SETTH completes at once and raises INTC_IPU, as in PCSX2 */
        fire_irqs(ctx);
        return;
    }
    if (code > 9) return;
    s_busy = 1;
    s_cmd_pending = 1;
    s_wait = WAIT_NONE;
    ipu_service(ctx);
}

/* ---------------------------------------------------------------- MMIO */

static uint32_t ctrl_value(void) {
    unsigned fp = s_in_cnt < 2 ? s_in_cnt : 2u;
    unsigned ifc = s_in_cnt - fp;
    if (ifc > 8) ifc = 8;
    return (s_ctrl & (CTRL_WMASK | CTRL_ECD | CTRL_SCD)) | ifc | (s_out_cnt << 4) |
           ((uint32_t)(s_cbp & 0x3F) << 8) | (s_busy ? 0x80000000u : 0u);
}

static uint32_t bp_value(void) {
    unsigned fp = s_in_cnt < 2 ? s_in_cnt : 2u;
    unsigned ifc = s_in_cnt - fp;
    if (ifc > 15) ifc = 15;
    return (s_bp & 0x7Fu) | (ifc << 8) | (fp << 16);
}

static int dma_reg_rd(IpuDma *d, uint32_t off, uint32_t *v) {
    switch (off) {
        case 0x00: *v = d->chcr; return 1;
        case 0x10: *v = d->madr; return 1;
        case 0x20: *v = d->qwc; return 1;
        case 0x30: *v = d->tadr; return 1;
        case 0x40: *v = d->asr0; return 1;
        case 0x50: *v = d->asr1; return 1;
        case 0x80: *v = d->sadr; return 1;
        default: *v = 0; return 1;
    }
}

static int is_ipu_addr(uint32_t phys) {
    return (phys & 0xFFFFFF00u) == 0x10002000u || (phys & 0xFFFFFF00u) == 0x10007000u ||
           (phys & 0xFFFFFF00u) == 0x1000B000u || (phys & 0xFFFFFF00u) == 0x1000B400u;
}

static int spr_mmio_rd32(uint32_t phys, uint32_t *val);
static int spr_mmio_wr32(EEContext *ctx, uint32_t phys, uint32_t val);

int ipu_mmio_rd32(EEContext *ctx, uint32_t phys, uint32_t *val) {
    if (spr_mmio_rd32(phys, val)) return 1;
    if (!is_ipu_addr(phys)) return 0;
    uint32_t page = phys & 0xFFFFFF00u, off = phys & 0xFFu;
    if (page == 0x1000B000u || page == 0x1000B400u) {
        if (off == 0x00) ipu_service(ctx);
        return dma_reg_rd(page == 0x1000B000u ? &s_d3 : &s_d4, off, val);
    }
    if (page == 0x10007000u) {
        if (off < 0x10) { /* OUT FIFO */
            if ((off & 0xC) == 0) {
                ipu_service(ctx);
                if (s_out_cnt) {
                    memcpy(s_out_stage, s_out[s_out_head], 16);
                    s_out_head = (s_out_head + 1u) % OUTQ_CAP;
                    s_out_cnt--;
                    ipu_service(ctx);
                } else {
                    memset(s_out_stage, 0, 16);
                }
            }
            *val = s_out_stage[(off >> 2) & 3u];
        } else {
            *val = 0;
        }
        return 1;
    }
    /* 0x100020xx */
    switch (off) {
        case 0x00: ipu_service(ctx); *val = s_cmd_data; return 1;
        case 0x04: *val = s_busy ? 0x80000000u : 0u; return 1;
        case 0x10: ipu_service(ctx); *val = ctrl_value(); return 1;
        case 0x20: ipu_service(ctx); *val = bp_value(); return 1;
        case 0x30: {
            ipu_service(ctx);
            if (!s_busy) in_fill(8);
            unsigned avail = s_in_cnt * 128u - s_bp;
            *val = peek32();
            s_top_hi = (avail < 32u || s_busy) ? 0x80000000u : 0u;
            return 1;
        }
        case 0x34: *val = s_top_hi; return 1;
        default: *val = 0; return 1;
    }
}

int ipu_mmio_wr32(EEContext *ctx, uint32_t phys, uint32_t val) {
    if (spr_mmio_wr32(ctx, phys, val)) return 1;
    if (!is_ipu_addr(phys)) return 0;
    uint32_t page = phys & 0xFFFFFF00u, off = phys & 0xFFu;
    s_ctx = ctx;
    if (page == 0x1000B000u || page == 0x1000B400u) {
        IpuDma *d = page == 0x1000B000u ? &s_d3 : &s_d4;
        switch (off) {
            case 0x00:
                d->chcr = val;
                if (d == &s_d4 && (val & 0x100u)) {
                    s_d4_asp = (int)((val >> 4) & 3u);
                    g_dmac_stat &= ~(1u << 4);
                }
                if (d == &s_d3 && (val & 0x100u)) g_dmac_stat &= ~(1u << 3);
                if (ipu_log_on()) {
                    static unsigned n;
                    if (n++ < 200 || s_log >= 2)
                        fprintf(stderr, "[IPU] D%d_CHCR=0x%08X madr=%08X qwc=%u tadr=%08X\n",
                                d == &s_d3 ? 3 : 4, val, d->madr, d->qwc, d->tadr);
                }
                if (val & 0x100u) ipu_service(ctx);
                return 1;
            case 0x10: d->madr = val & ~15u; return 1;
            case 0x20: d->qwc = val & 0xFFFFu; return 1;
            case 0x30: d->tadr = val & ~15u; return 1;
            case 0x40: d->asr0 = val; return 1;
            case 0x50: d->asr1 = val; return 1;
            case 0x80: d->sadr = val; return 1;
            default: return 1;
        }
    }
    if (page == 0x10007000u) {
        if (off >= 0x10 && off < 0x20) { /* IN FIFO */
            s_in_stage[(off >> 2) & 3u] = val;
            if ((off & 0xC) == 0xC) {
                if (s_in_cnt < INQ_CAP) in_push((const uint8_t *)s_in_stage);
                ipu_service(ctx);
            }
        }
        return 1;
    }
    switch (off) {
        case 0x00: ipu_write_cmd(ctx, val); return 1;
        case 0x10:
            if (val & 0x40000000u) { /* RST */
                ipu_reset();
                s_irq |= 1u << 31;
                fire_irqs(ctx);
            }
            s_ctrl = (s_ctrl & ~CTRL_WMASK) | (val & CTRL_WMASK);
            if (MP1() && ipu_log_on()) fprintf(stderr, "[IPU] MPEG-1 mode set\n");
            return 1;
        default: return 1;
    }
}

int ipu_mmio_wr64(EEContext *ctx, uint32_t phys, uint64_t val) {
    if (spr_mmio_wr32(ctx, phys, (uint32_t)val)) return 1;
    if (!is_ipu_addr(phys)) return 0;
    if ((phys & 0xFFFFFFF0u) == 0x10007010u) {
        ipu_mmio_wr32(ctx, phys, (uint32_t)val);
        ipu_mmio_wr32(ctx, phys + 4u, (uint32_t)(val >> 32));
        return 1;
    }
    ipu_mmio_wr32(ctx, phys, (uint32_t)val);
    return 1;
}

/* ---------------------------------------------------------------- scratchpad DMA ch8 / ch9 */

/* fromSPR (ch8, 0x1000D000) and toSPR (ch9, 0x1000D400). libmpeg moves reference macroblocks
 * into the scratchpad with these for motion compensation (normal mode and toSPR source chain),
 * and copies the result back. Transfers complete immediately when STR is written. */
typedef struct { uint32_t chcr, madr, qwc, tadr, sadr; } SprDma;
static SprDma s_d8, s_d9;
static int s_spr_on = -1;

/* Movie files the FILEIO HLE has open (hle/sif.c). */
static int s_movie_files;

static uint64_t s_movie_close_kick;
static int s_movie_closed;

void ipu_movie_file(int delta) {
    s_movie_files += delta;
    if (s_movie_files < 0) s_movie_files = 0;
    if (s_movie_files == 0) { s_movie_close_kick = gs_get_kick_count(); s_movie_closed = 1; }
    if (ipu_log_on()) fprintf(stderr, "[IPU] movie files open: %d\n", s_movie_files);
}

/* The IPU / SPR DMA emulation is live only around movie playback: while a movie file is open,
 * for 90 GIF kicks after the last one closes (the player opens, closes and reopens the file), while
 * a command or an IPU DMA is still running, and for 120 GIF kicks after the last CSC. Outside that the
 * registers keep the old stub behaviour, so runs without movies behave as before.
 * MOH_IPU=1 forces the emulation on, MOH_IPU=0 forces it off. */
int ipu_hle_enabled(void) {
    static int forced = -2;
    if (forced == -2) {
        const char *e = getenv("MOH_IPU");
        forced = (e && *e) ? (atoi(e) != 0) : -1;
    }
    if (forced >= 0) return forced;
    int on = s_movie_files > 0 || s_busy || s_cmd_pending || ((s_d3.chcr | s_d4.chcr) & 0x100u) ||
             ipu_movie_active() ||
             (s_movie_closed && gs_get_kick_count() - s_movie_close_kick < IPU_CLOSE_GRACE_KICKS);
    static int last = 0;
    if (on != last) {
        last = on;
        if (ipu_log_on()) fprintf(stderr, "[IPU] emulation %s (tick %lu)\n", on ? "on" : "off", (unsigned long)GetTickCount());
    }
    return on;
}

static int spr_dma_enabled(void) {
    if (s_spr_on < 0) {
        const char *e = getenv("MOH_SPR_DMA");
        s_spr_on = !(e && *e == '0');
    }
    return s_spr_on;
}

static uint8_t *mem_qw(uint32_t addr) {
    if (addr & 0x80000000u) return s_ctx->spr + (addr & (EE_SPR_SIZE - 16u));
    return ee_ptr(s_ctx, addr & ~15u);
}

static void spr_copy(int to_spr, uint32_t madr, uint32_t *sadr, uint32_t qwc) {
    for (uint32_t k = 0; k < qwc; k++) {
        uint8_t *m = mem_qw(madr + k * 16u);
        uint8_t *sp = s_ctx->spr + (*sadr & (EE_SPR_SIZE - 16u));
        if (m) { if (to_spr) memcpy(sp, m, 16); else memcpy(m, sp, 16); }
        *sadr += 16u;
    }
    *sadr &= EE_SPR_SIZE - 16u;
}

static void spr_dma_run(EEContext *ctx, int ch) {
    SprDma *d = ch == 9 ? &s_d9 : &s_d8;
    int to_spr = ch == 9;
    uint32_t mod = (d->chcr >> 2) & 3u;
    s_ctx = ctx;
    if (mod == 0 || mod == 2) {
        if (mod == 2 && ipu_log_on()) fprintf(stderr, "[SPRDMA] ch%d interleave mode not supported, done as normal\n", ch);
        spr_copy(to_spr, d->madr, &d->sadr, d->qwc);
        d->madr += d->qwc * 16u;
        d->qwc = 0;
    } else if (to_spr) {
        /* source chain, tags in memory */
        int asp = (int)((d->chcr >> 4) & 3u);
        uint32_t asr[2] = {0, 0};
        for (int guard = 0; guard < 65536; guard++) {
            uint8_t *t = mem_qw(d->tadr);
            if (!t) break;
            uint32_t lo, hi;
            memcpy(&lo, t, 4);
            memcpy(&hi, t + 4, 4);
            d->chcr = (d->chcr & 0xFFFFu) | (lo & 0xFFFF0000u);
            uint32_t qwc = lo & 0xFFFFu, id = (lo >> 28) & 7u;
            int end = 0;
            if (d->chcr & 0x40u) { /* TTE: the tag qword goes too */
                uint8_t *sp = s_ctx->spr + (d->sadr & (EE_SPR_SIZE - 16u));
                memcpy(sp, t, 16);
                d->sadr = (d->sadr + 16u) & (EE_SPR_SIZE - 16u);
            }
            switch (id) {
                case 0: d->madr = hi; d->tadr += 16u; end = 1; break;          /* refe */
                case 1: d->madr = d->tadr + 16u; d->tadr = d->madr + qwc * 16u; break; /* cnt */
                case 2: d->madr = d->tadr + 16u; d->tadr = hi; break;          /* next */
                case 3: case 4: d->madr = hi; d->tadr += 16u; break;           /* ref, refs */
                case 5:                                                         /* call */
                    d->madr = d->tadr + 16u;
                    if (asp < 2) asr[asp++] = d->madr + qwc * 16u;
                    d->tadr = hi;
                    break;
                case 6:                                                         /* ret */
                    d->madr = d->tadr + 16u;
                    if (asp > 0) d->tadr = asr[--asp]; else end = 1;
                    break;
                default: d->madr = d->tadr + 16u; end = 1; break;              /* end */
            }
            spr_copy(1, d->madr, &d->sadr, qwc);
            d->madr += qwc * 16u;
            if ((lo & 0x80000000u) && (d->chcr & 0x80u)) end = 1;
            if (end) break;
        }
        d->qwc = 0;
    } else {
        /* fromSPR destination chain: tags in the scratchpad */
        for (int guard = 0; guard < 65536; guard++) {
            uint8_t *t = s_ctx->spr + (d->sadr & (EE_SPR_SIZE - 16u));
            uint32_t lo, hi;
            memcpy(&lo, t, 4);
            memcpy(&hi, t + 4, 4);
            d->sadr = (d->sadr + 16u) & (EE_SPR_SIZE - 16u);
            d->chcr = (d->chcr & 0xFFFFu) | (lo & 0xFFFF0000u);
            uint32_t qwc = lo & 0xFFFFu, id = (lo >> 28) & 7u;
            d->madr = hi;
            spr_copy(0, d->madr, &d->sadr, qwc);
            d->madr += qwc * 16u;
            if (id == 7 || ((lo & 0x80000000u) && (d->chcr & 0x80u))) break;
        }
        d->qwc = 0;
    }
    d->chcr &= ~0x100u;
    g_dmac_stat |= 1u << ch;
    moh_fire_dmac(ctx, (uint32_t)ch);
}

static int spr_mmio_rd32(uint32_t phys, uint32_t *val) {
    uint32_t page = phys & 0xFFFFFF00u, off = phys & 0xFFu;
    if (page != 0x1000D000u && page != 0x1000D400u) return 0;
    if (!spr_dma_enabled()) return 0;
    SprDma *d = page == 0x1000D400u ? &s_d9 : &s_d8;
    switch (off) {
        case 0x00: *val = d->chcr; break;
        case 0x10: *val = d->madr; break;
        case 0x20: *val = d->qwc; break;
        case 0x30: *val = d->tadr; break;
        case 0x80: *val = d->sadr; break;
        default: *val = 0; break;
    }
    return 1;
}

static int spr_mmio_wr32(EEContext *ctx, uint32_t phys, uint32_t val) {
    uint32_t page = phys & 0xFFFFFF00u, off = phys & 0xFFu;
    if (page != 0x1000D000u && page != 0x1000D400u) return 0;
    if (!spr_dma_enabled()) return 0;
    int ch = page == 0x1000D400u ? 9 : 8;
    SprDma *d = ch == 9 ? &s_d9 : &s_d8;
    switch (off) {
        case 0x00:
            d->chcr = val;
            if (val & 0x100u) {
                if (ipu_log_on() >= 2) {
                    static unsigned n;
                    if (n++ < 100) fprintf(stderr, "[SPRDMA] ch%d chcr=%08X madr=%08X qwc=%u tadr=%08X sadr=%04X\n",
                                           ch, val, d->madr, d->qwc, d->tadr, d->sadr);
                }
                g_dmac_stat &= ~(1u << ch);
                spr_dma_run(ctx, ch);
            }
            break;
        case 0x10: d->madr = val & ~15u; break;
        case 0x20: d->qwc = val & 0xFFFFu; break;
        case 0x30: d->tadr = val & ~15u; break;
        case 0x80: d->sadr = val & (EE_SPR_SIZE - 16u); break;
        default: break;
    }
    return 1;
}
