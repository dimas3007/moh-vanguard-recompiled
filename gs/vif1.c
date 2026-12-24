#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <emmintrin.h>
#include "vif1.h"
#include "vu1.h"
#include "gs.h"
#include "ee_mem.h"

/* VIF1 (0x10003C00) feeding VU1. gs/vif0.c includes this file with MOH_VIF0=1 to build VIF0
 * (0x10003800) feeding VU0: no double buffering, no GIF path. */
#ifndef MOH_VIF0
#define MOH_VIF0 0
#endif
#if MOH_VIF0
#define VIF_INTC 4u
#define VIF_QW_MASK 0xFFu
#define VIF_NAME "VIF0"
#define VIF_RUN_VU(start, cont) vu0_run_ctx(g_vif1_ctx, 0, start, cont)
#define VIF_ASYNC() 0
#define VIF_QUEUE(words, n) ((void)0)
#else
#define VIF_INTC 5u
#define VIF_QW_MASK 0x3FFu
#define VIF_NAME "VIF1"
#define VIF_RUN_VU(start, cont) vu1_run(start, cont)
#define VIF_ASYNC() vu1_async_on()
#define VIF_QUEUE(words, n) vu1_async_vif(words, n)
#endif

/* Register state. The front end (EE thread) decodes every VIF command, so the registers the EE
 * reads and the i-bit interrupts are exact in stream order. The back end applies UNPACKs and
 * runs VU1; with the VU1 thread (gs/gs_async.c) it has its own copy of the registers and lags
 * behind the front end, without it both are the same thing. */
typedef struct {
    uint32_t stat, mark, code, num, cycle, mask, mode, base, ofst, tops, itop, top, dbf, vu_itop;
    uint32_t row[4], col[4];
} VifRegs;
static VifRegs g_vif_fe;
#if !MOH_VIF0
static VifRegs g_vif_be;
#endif

static uint64_t g_vif1_kicks = 0;
static uint64_t g_vif1_direct_qwc = 0;
static uint64_t g_vif1_mscal_cnt = 0;
static int      g_vif1_irq_pending = 0;
static EEContext *g_vif1_ctx = NULL;
static int      g_vif1_stalled = 0;

/* A VIF command whose data did not fit in one DMA transfer is kept here and completed with the
 * next transfer (the VIF waits for more data on hardware). */
static uint32_t *g_vif1_carry = NULL;
static uint32_t  g_vif1_carry_len = 0, g_vif1_carry_cap = 0;

/* MOH_VIF_STATS=1: command / unpack format histogram every 2000 DMA kicks */
static int      g_vif_stats = -1;
static uint64_t g_vst_cmd[128];
static uint64_t g_vst_upk[32];  /* (cmd & 0x1F): m bit + vn/vl */
static uint64_t g_vst_fill, g_vst_skip, g_vst_mode[4], g_vst_ibit, g_vst_carry, g_vst_badupk, g_vst_fbrst;

/* VIFcode with the interrupt bit: the VIF raises INTC 5 and stalls until the handler writes
 * FBRST.STC. MOH uses this as a rendezvous with the GIF (PATH3) DMA, which stops at IRQ tags:
 * the handler restarts the GIF chain (uploading the next textures) once both sides arrived.
 * HLE: deliver the interrupt synchronously, then any DMAC interrupt it queued (GIF restart),
 * so the uploads land before the draws that follow in the VIF stream. */
static void vif1_raise_irq(void) {
    EEContext *ctx = g_vif1_ctx;
    if (!ctx) { g_vif1_irq_pending = 1; return; }
    int saved = ctx->in_intc;
    g_vif1_stalled = 1;
    g_vif_fe.stat |= 0x800u; /* INT */
    ctx->in_intc = 0;
    moh_fire_intc(ctx, VIF_INTC);
    for (int guard = 0; ctx->dmac_pending && guard < 16; guard++) {
        uint32_t p = ctx->dmac_pending, ch = 0;
        while (!(p & (1u << ch))) ch++;
        ctx->dmac_pending &= ~(1u << ch);
        ctx->in_intc = 0;
        moh_fire_dmac(ctx, ch);
    }
    ctx->in_intc = saved;
    if (g_vif1_stalled) { /* HLE cannot suspend the stream here: keep going */
        static int s_n = 0;
        if (s_n < 4) { s_n++; printf("[" VIF_NAME "] i-bit stall not released by handler (code=0x%08X)\n", g_vif_fe.code); }
        g_vif1_stalled = 0;
    }
}

void vif1_init(void) {
    memset(&g_vif_fe, 0, sizeof g_vif_fe);
#if !MOH_VIF0
    memset(&g_vif_be, 0, sizeof g_vif_be);
#endif
    vu1_init();
    g_vif1_kicks = g_vif1_direct_qwc = g_vif1_mscal_cnt = 0;
    g_vif1_irq_pending = 0;
    g_vif1_carry_len = 0;
    if (g_vif_stats < 0) {
        const char *s = getenv("MOH_VIF_STATS");
        g_vif_stats = (s && *s && *s != '0') ? 1 : 0;
    }
}

uint32_t vif1_rd32(uint32_t phys) {
    switch (phys & 0xFFu) {
        case 0x00u: /* STAT: VPS=0 (idle, VU1 runs synchronously), MRK bit 6, DBF bit 7, FQC=0 */
            return (g_vif_fe.stat & ~0x80u) | (g_vif_fe.dbf ? 0x80u : 0u);
        case 0x30u: return g_vif_fe.mark;
        case 0x40u: return g_vif_fe.cycle;
        case 0x50u: return g_vif_fe.mode;
        case 0x60u: return g_vif_fe.num;
        case 0x70u: return g_vif_fe.mask;
        case 0x80u: return g_vif_fe.code;
        case 0x90u: return g_vif_fe.itop; /* ITOPS */
        case 0xA0u: return g_vif_fe.base;
        case 0xB0u: return g_vif_fe.ofst;
        case 0xC0u: return g_vif_fe.tops;
        case 0xD0u: return g_vif_fe.vu_itop;  /* ITOP latched at MSCAL */
        case 0xE0u: return g_vif_fe.top;
        default: return 0;
    }
}

void vif1_wr32(uint32_t phys, uint32_t val) {
    switch (phys & 0xFFu) {
        case 0x10u: /* VIF1_FBRST */
            if (val & 1u) {
                /* RST resets the VIF1 command state only: CYCLE/MASK/ROW/COL/BASE/OFST/TOPS and
                 * VU1 code/data memory are kept (PCSX2 vif1FBRST) */
                g_vif1_carry_len = 0;
                g_vif_fe.stat &= ~(0x1F000000u | 0x800u | 0x100u | 0x400u | 0x200u | 0x3u);
                g_vif1_irq_pending = 0;
                g_vst_fbrst++;
            }
            if (val & 8u) { g_vif1_stalled = 0; g_vif_fe.stat &= ~0xF00u; } /* STC: clear stall / interrupt status */
            break;
        case 0x20u: /* VIF1_ERR */
            break;
        case 0x30u: /* VIF1_MARK */
            g_vif_fe.mark = val & 0xFFFFu;
            g_vif_fe.stat &= ~0x40u;
            break;
        default: break;
    }
}

static const uint32_t k_upk_elem_bytes[16] = {
    4, 2, 1, 0,   /* S-32, S-16, S-8 */
    8, 4, 2, 0,   /* V2 */
    12, 6, 3, 0,  /* V3 */
    16, 8, 4, 2   /* V4, V4-5 */
};

/* CL/WL of the CYCLE register. WL=0 means 256. CYCLE=0 (power-on value, before the first STCYCL)
 * is treated as CL=WL=1: the game's boot-time UNPACKs carry full data with CYCLE still 0. */
static void vif1_cycle_cl_wl(const VifRegs *r, uint32_t *cl, uint32_t *wl) {
    *cl = r->cycle & 0xFFu;
    *wl = (r->cycle >> 8) & 0xFFu;
    if (*cl == 0 && *wl == 0) { *cl = 1; *wl = 1; return; }
    if (*wl == 0) *wl = 256u;
}

/* Number of 32-bit words of data that follow an UNPACK code */
static uint32_t vif1_unpack_words(uint32_t cmd, uint32_t num, uint32_t cl, uint32_t wl) {
    uint32_t eb = k_upk_elem_bytes[cmd & 0xFu];
    uint32_t n;
    if (wl <= cl) n = num;
    else n = cl * (num / wl) + ((num % wl) < cl ? (num % wl) : cl);
    return (n * eb + 3u) / 4u;
}

static inline uint32_t vif1_read_comp(const uint8_t *src, uint32_t byte_pos, uint32_t max_bytes, uint32_t vl, int usn) {
    if (vl == 0) {
        if (byte_pos + 4u > max_bytes) return 0;
        uint32_t v; memcpy(&v, src + byte_pos, 4); return v;
    } else if (vl == 1) {
        if (byte_pos + 2u > max_bytes) return 0;
        uint16_t h; memcpy(&h, src + byte_pos, 2);
        return usn ? (uint32_t)h : (uint32_t)(int32_t)(int16_t)h;
    } else {
        if (byte_pos + 1u > max_bytes) return 0;
        uint8_t b = src[byte_pos];
        return usn ? (uint32_t)b : (uint32_t)(int32_t)(int8_t)b;
    }
}

static void vif1_do_unpack(VifRegs *r, uint32_t cmd, uint32_t num_field, uint32_t imm, const uint32_t *data, uint32_t data_words) {
    uint32_t vn  = (cmd >> 2) & 3u;
    uint32_t vl  = cmd & 3u;
    int      m   = (int)((cmd >> 4) & 1u);
    int      usn = (int)((imm >> 14) & 1u);
    int      flg = (int)((imm >> 15) & 1u);
    uint32_t addr = (imm & VIF_QW_MASK) + (flg ? r->tops : 0u);
    uint32_t num  = (num_field == 0) ? 256u : num_field;
    uint32_t cl, wl;
    vif1_cycle_cl_wl(r, &cl, &wl);
    uint32_t eb = k_upk_elem_bytes[cmd & 0xFu];
    int fill = (cl < wl);
    uint32_t mode = (vl == 3 && vn == 3) ? 0u : r->mode; /* V4-5 ignores MODE */

    if (g_vif_stats > 0) {
        g_vst_upk[cmd & 0x1Fu]++;
        if (fill) g_vst_fill++; else if (cl > wl) g_vst_skip++;
        g_vst_mode[r->mode & 3]++;
        if (eb == 0) g_vst_badupk++;
    }
    if (eb == 0) return; /* invalid format (vl=3 with vn<3) */

    const uint8_t *src = (const uint8_t *)data;
    uint32_t max_bytes = data_words * 4u;
    uint32_t byte_pos = 0;
    uint32_t cyc = 0; /* position inside the CL/WL write cycle */
    uint32_t e = 0;

    /* No mask, offset or fill: expand whole vectors. An element that a 16-byte load could read past
     * the end of the data (the last ones) goes through the general loop below. */
    if (!m && mode == 0 && !fill && vl != 3) {
        const __m128i zero = _mm_setzero_si128();
        for (; e < num && byte_pos + 16u <= max_bytes; e++) {
            __m128i v = _mm_loadu_si128((const __m128i *)(src + byte_pos));
            if (vl == 2) {
                v = usn ? _mm_unpacklo_epi8(v, zero) : _mm_srai_epi16(_mm_unpacklo_epi8(v, v), 8);
                v = usn ? _mm_unpacklo_epi16(v, zero) : _mm_srai_epi32(_mm_unpacklo_epi16(v, v), 16);
            } else if (vl == 1) {
                v = usn ? _mm_unpacklo_epi16(v, zero) : _mm_srai_epi32(_mm_unpacklo_epi16(v, v), 16);
            }
            if (vn == 0) v = _mm_shuffle_epi32(v, 0x00);      /* S: replicated */
            else if (vn == 1) v = _mm_shuffle_epi32(v, 0x44); /* V2: x y x y */
            _mm_storeu_si128((__m128i *)g_vu1.mem[addr & VIF_QW_MASK].u, v);
            addr++;
            byte_pos += eb;
            if (++cyc >= wl) { addr += cl - wl; cyc = 0; }
        }
    }

    for (; e < num; e++) {
        uint32_t q[4];
        if (vl == 3) { /* V4-5: 16-bit RGBA5551 */
            uint32_t p = vif1_read_comp(src, byte_pos, max_bytes, 1, 1);
            q[0] = (p & 31u) << 3;
            q[1] = ((p >> 5) & 31u) << 3;
            q[2] = ((p >> 10) & 31u) << 3;
            q[3] = ((p >> 15) & 1u) << 7;
        } else {
            uint32_t cs = 4u >> vl; /* component size in bytes */
            if (vn == 0) {          /* S: replicated */
                q[0] = q[1] = q[2] = q[3] = vif1_read_comp(src, byte_pos, max_bytes, vl, usn);
            } else if (vn == 1) {   /* V2: x y x y */
                q[0] = q[2] = vif1_read_comp(src, byte_pos, max_bytes, vl, usn);
                q[1] = q[3] = vif1_read_comp(src, byte_pos + cs, max_bytes, vl, usn);
            } else {                /* V3: w = first component of the next vector; V4 */
                for (uint32_t c = 0; c < 4; c++) q[c] = vif1_read_comp(src, byte_pos + c * cs, max_bytes, vl, usn);
            }
        }
        uint32_t dst_idx = addr & VIF_QW_MASK;
        uint32_t wrow = cyc > 3u ? 3u : cyc; /* mask / COL row = position inside the write cycle */
        uint32_t mrow = m ? (r->mask >> (wrow * 8u)) & 0xFFu : 0u;
        for (int c = 0; c < 4; c++) {
            uint32_t m_bits = (mrow >> (c * 2)) & 3u;
            if (m_bits == 0) {
                uint32_t v = q[c];
                if (mode == 1) v += r->row[c];                               /* offset */
                else if (mode == 2) { v += r->row[c]; r->row[c] = v; }   /* difference */
                else if (mode == 3) r->row[c] = v;
                g_vu1.mem[dst_idx].u[c] = v;
            }
            else if (m_bits == 1) g_vu1.mem[dst_idx].u[c] = r->row[c];
            else if (m_bits == 2) g_vu1.mem[dst_idx].u[c] = r->col[wrow];
            /* 3: write-protected */
        }
        addr++;
        cyc++;
        if (!fill) {
            byte_pos += eb;
            if (cyc >= wl) { addr += cl - wl; cyc = 0; }
        } else {
            if (cyc <= cl) byte_pos += eb; /* positions CL..WL-1 repeat the next (unconsumed) element */
            if (cyc >= wl) cyc = 0;
        }
    }
    r->num = 0;
}


/* Words a command needs including its code word; 0 if unknown (treated as 1). */
static uint32_t vif1_cmd_words(const VifRegs *r, uint32_t w) {
    uint32_t cmd = (w >> 24) & 0x7Fu;
    uint32_t num = (w >> 16) & 0xFFu;
    uint32_t imm = w & 0xFFFFu;
    if (cmd == 0x20) return 2;
    if (cmd == 0x30 || cmd == 0x31) return 5;
    if (cmd == 0x4A) return 1u + ((num == 0) ? 256u : num) * 2u;
    if (cmd == 0x50 || cmd == 0x51) return 1u + ((imm == 0) ? 65536u : imm) * 4u;
    if (cmd >= 0x60) {
        uint32_t cl, wl;
        vif1_cycle_cl_wl(r, &cl, &wl);
        return 1u + vif1_unpack_words(cmd, (num == 0) ? 256u : num, cl, wl);
    }
    return 1;
}

/* Returns the number of words consumed; stops early (leaving the rest) if the last command is
 * incomplete. */
enum { VIF_SYNC, VIF_FRONT, VIF_BACK };
static uint32_t vif1_parse_words(VifRegs *r, const uint32_t *words, uint32_t count, int role) {
    uint32_t i = 0;
    uint32_t queued = 0; /* VIF_FRONT: words already handed to the VU1 thread */
    const int exec = role != VIF_FRONT, front = role != VIF_BACK;
    int ibit = 0;
    while (i < count) {
        /* The previous command had the i-bit and is complete: raise INTC 5 now, while VIF1_CODE
         * still holds it (the game's handler at 0x322F78 checks VIF1_CODE == 0x80000000). */
        if (ibit) {
            ibit = 0;
            if (role == VIF_FRONT) { VIF_QUEUE(words + queued, i - queued); queued = i; }
            vif1_raise_irq();
        }
        uint32_t w = words[i];
        uint32_t need = vif1_cmd_words(r, w);
        if (need > count - i) break; /* incomplete: wait for the next transfer */
        i++;
        r->code = w;
        uint32_t cmd = (w >> 24) & 0x7Fu;
        uint32_t num = (w >> 16) & 0xFFu;
        uint32_t imm = w & 0xFFFFu;
        if ((w & 0x80000000u) && front) {
            ibit = 1;
            if (g_vif_stats > 0) g_vst_ibit++;
        }
        if (g_vif_stats > 0 && front) g_vst_cmd[cmd]++;

        if (g_vif_stats > 0 && front && ((cmd > 0x07 && cmd < 0x10) || cmd == 0x12 || cmd == 0x16 || (cmd > 0x17 && cmd < 0x20) || (cmd > 0x20 && cmd < 0x30) || (cmd > 0x31 && cmd < 0x4A) || (cmd > 0x4A && cmd < 0x50) || (cmd > 0x51 && cmd < 0x60))) {
            static int bad_shown = 0;
            if (bad_shown++ < 20) printf("[" VIF_NAME "STAT] invalid VIF code %08X at word %u/%u (prev code %08X)\n", w, i - 1u, count, i >= 2 ? words[i - 2] : 0);
        }
        if (cmd == 0x00) { /* NOP */
            continue;
        } else if (cmd == 0x01) { /* STCYCL */
            r->cycle = imm;
        } else if (MOH_VIF0 && (cmd == 0x02 || cmd == 0x03 || cmd == 0x06 || cmd == 0x50 || cmd == 0x51)) {
            /* VIF1-only commands (cmd_words already counts DIRECT data) */
            i += need - 1u;
        } else if (cmd == 0x02) { /* OFFSET */
            r->ofst = imm & 0x3FFu;
            r->dbf = 0;
            r->tops = r->base;
        } else if (cmd == 0x03) { /* BASE */
            r->base = imm & 0x3FFu;
        } else if (cmd == 0x04) { /* ITOP */
            r->itop = imm & 0x3FFu;
        } else if (cmd == 0x05) { /* STMOD */
            r->mode = imm & 3u;
        } else if (cmd == 0x06) { /* MSKPATH3 */
            /* PATH3 masking has no effect: GIF transfers are processed synchronously */
        } else if (cmd == 0x07) { /* MARK */
            r->mark = imm;
            r->stat |= 0x40u;
        } else if (cmd == 0x10 || cmd == 0x11 || cmd == 0x13) { /* FLUSHE / FLUSH / FLUSHA */
            /* VU1 synchronous in HLE */
        } else if (cmd == 0x14 || cmd == 0x15 || cmd == 0x17) { /* MSCAL / MSCALF / MSCNT */
            if (front) g_vif1_mscal_cnt++;
            if (front) {
                static int hist_on = -1; static uint32_t hist[2048]; static uint64_t last_frame = 0;
                if (hist_on < 0) { const char *e = getenv("MOH_MSCAL_HIST"); hist_on = (e && *e && *e != '0') ? atoi(e) : 0; }
                if (hist_on) {
                    hist[imm & 2047u]++;
                    uint64_t fr = gs_get_kick_count();
                    if (fr != last_frame && (fr % (uint64_t)hist_on) == 0) {
                        last_frame = fr;
                        printf("[MSCAL] frame=%llu ui=%u:", (unsigned long long)fr, g_vif1_ctx ? ee_rd32(g_vif1_ctx, 0x004F0654u) : 0);
                        for (int k = 0; k < 2048; k++) if (hist[k]) printf(" %d=%u", k, hist[k]);
                        printf("\n");
                        memset(hist, 0, sizeof(hist));
                    }
                }
            }
            r->top = r->tops;
            if (!MOH_VIF0) r->dbf ^= 1u;
            r->tops = (r->base + (r->dbf ? r->ofst : 0u)) & 0x3FFu;
            r->vu_itop = r->itop;
            if (exec) {
                g_vu1.top  = r->top;
                g_vu1.tops = r->tops;
                g_vu1.itop = r->itop;
                VIF_RUN_VU(imm, cmd == 0x17);
            }
        } else if (cmd == 0x20) { /* STMASK */
            r->mask = words[i++];
        } else if (cmd == 0x30) { /* STROW */
            for (int k = 0; k < 4; k++) r->row[k] = words[i++];
        } else if (cmd == 0x31) { /* STCOL */
            for (int k = 0; k < 4; k++) r->col[k] = words[i++];
        } else if (cmd == 0x4A) { /* MPG: upload VU1 microcode */
            uint32_t w_cnt = need - 1u;
            uint32_t addr = (imm * 8u) & 0x3FFFu;
            if (exec) vu1_write_code(addr, (const uint8_t *)&words[i], w_cnt * 4u);
            i += w_cnt;
        } else if (cmd == 0x50 || cmd == 0x51) { /* DIRECT / DIRECTHL: feed GIF directly */
            uint32_t qwc = (need - 1u) / 4u;
            if (front) g_vif1_direct_qwc += qwc;
            if (exec) gs_gif_feed((const uint8_t *)&words[i], qwc);
            i += need - 1u;
        } else if (cmd >= 0x60) { /* UNPACK -> VU1 data memory */
            if (exec) vif1_do_unpack(r, cmd, num, imm, &words[i], need - 1u);
            i += need - 1u;
        }
    }
    if (role == VIF_FRONT && i > queued) VIF_QUEUE(words + queued, i - queued);
    if (ibit) vif1_raise_irq();
    return i;
}

#if !MOH_VIF0
/* VU1 thread: complete commands, already decoded once by the front end. */
void vif1_run_back(const uint32_t *words, uint32_t count) { vif1_parse_words(&g_vif_be, words, count, VIF_BACK); }
#endif

static uint32_t *g_vif1_stream = NULL;
static uint32_t  g_vif1_stream_cap = 0;

static void vif1_stream_push(uint32_t *len_io, const void *src, uint32_t num_words) {
    if (!src || num_words == 0) return;
    uint32_t need = *len_io + num_words;
    if (need > g_vif1_stream_cap) {
        uint32_t ncap = g_vif1_stream_cap ? g_vif1_stream_cap * 2u : 65536u;
        while (ncap < need) ncap *= 2u;
        uint32_t *nb = (uint32_t *)realloc(g_vif1_stream, (size_t)ncap * 4u + 16u) /* + pad: records are copied in quadwords */;
        if (!nb) return;
        g_vif1_stream = nb;
        g_vif1_stream_cap = ncap;
    }
    memcpy(g_vif1_stream + *len_io, src, (size_t)num_words * 4u);
    *len_io = need;
}

static void vif1_print_stats(void) {
    printf("[" VIF_NAME "STAT] kicks=%llu mscal=%llu direct_qwc=%llu cmds:", (unsigned long long)g_vif1_kicks,
           (unsigned long long)g_vif1_mscal_cnt, (unsigned long long)g_vif1_direct_qwc);
    for (int c = 0; c < 0x60; c++) if (g_vst_cmd[c]) printf(" %02X=%llu", c, (unsigned long long)g_vst_cmd[c]);
    printf("\n[" VIF_NAME "STAT] unpack:");
    static const char *fmt[16] = { "S32","S16","S8","?3","V2_32","V2_16","V2_8","?7","V3_32","V3_16","V3_8","?B","V4_32","V4_16","V4_8","V4_5" };
    for (int c = 0; c < 32; c++) if (g_vst_upk[c]) printf(" %s%s=%llu", fmt[c & 15], (c & 16) ? "m" : "", (unsigned long long)g_vst_upk[c]);
    printf(" fill=%llu skip=%llu mode=%llu/%llu/%llu/%llu ibit=%llu carry=%llu bad=%llu fbrst_rst=%llu\n",
           (unsigned long long)g_vst_fill, (unsigned long long)g_vst_skip,
           (unsigned long long)g_vst_mode[0], (unsigned long long)g_vst_mode[1], (unsigned long long)g_vst_mode[2], (unsigned long long)g_vst_mode[3],
           (unsigned long long)g_vst_ibit, (unsigned long long)g_vst_carry, (unsigned long long)g_vst_badupk, (unsigned long long)g_vst_fbrst);
    fflush(stdout);
}

/* Run the commands in g_vif1_stream; an incomplete last command waits for the next transfer. */
static void vif1_run_stream(uint32_t stream_len) {
    if (stream_len > 0) {
        uint32_t used = vif1_parse_words(&g_vif_fe, g_vif1_stream, stream_len, VIF_ASYNC() ? VIF_FRONT : VIF_SYNC);
        if (used < stream_len) {
            uint32_t rest = stream_len - used;
            if (rest > g_vif1_carry_cap) {
                uint32_t *nb = (uint32_t *)realloc(g_vif1_carry, (size_t)rest * 4u);
                if (nb) { g_vif1_carry = nb; g_vif1_carry_cap = rest; }
            }
            if (rest <= g_vif1_carry_cap) {
                memcpy(g_vif1_carry, g_vif1_stream + used, (size_t)rest * 4u);
                g_vif1_carry_len = rest;
            }
            if (g_vif_stats > 0) {
                g_vst_carry++;
                printf("[" VIF_NAME "STAT] carry: code %08X needs %u words, %u available (kick %llu)\n", g_vif1_stream[used],
                       vif1_cmd_words(&g_vif_fe, g_vif1_stream[used]), rest, (unsigned long long)g_vif1_kicks);
            }
        }
    }
}

static uint32_t vif1_stream_begin(void) { /* unfinished command from the previous transfer goes first */
    uint32_t stream_len = 0;
    if (g_vif1_carry_len) {
        vif1_stream_push(&stream_len, g_vif1_carry, g_vif1_carry_len);
        g_vif1_carry_len = 0;
    }
    return stream_len;
}

/* One quadword written by the EE to the VIF FIFO */
void vif1_fifo_write(EEContext *ctx, const uint32_t qw[4]) {
    g_vif1_ctx = ctx;
    uint32_t len = vif1_stream_begin();
    vif1_stream_push(&len, qw, 4);
    vif1_run_stream(len);
}

/* DMA address: bit 31 selects the scratchpad */
static uint8_t *vif1_dma_ptr(EEContext *ctx, uint32_t addr) {
    if (addr & 0x80000000u) return ctx->spr + (addr & (EE_SPR_SIZE - 16u));
    return ee_ptr(ctx, addr);
}

uint32_t vif1_dma_kick(EEContext *ctx, uint32_t chcr, uint32_t madr, uint32_t qwc, uint32_t *tadr_io) {
    g_vif1_kicks++;
    g_vif1_irq_pending = 0;
    g_vif1_ctx = ctx;
    if (g_vif_stats < 0) {
        const char *s = getenv("MOH_VIF_STATS");
        g_vif_stats = (s && *s && *s != '0') ? 1 : 0;
    }
#if !MOH_VIF0
    {
        static int trace_ui = -2;
        if (trace_ui == -2) {
            const char *s = getenv("MOH_VU_TRACE");
            const char *u = getenv("MOH_VU_TRACE_UI");
            trace_ui = (s && *s && *s != '0') ? (u ? (atoi(u) < 0 ? -3 : atoi(u)) : 3) : -1;
        }
        if (trace_ui == -3 && !g_vu1_trace_armed) g_vu1_trace_armed = 1; /* MOH_VU_TRACE_UI=-1: from boot */
        if (trace_ui >= 0 && !g_vu1_trace_armed && ee_rd32(ctx, 0x004F0654u) == (uint32_t)trace_ui) {
            g_vu1_trace_armed = 1;
            printf("[VUTR] armed at VIF1 kick %llu\n", (unsigned long long)g_vif1_kicks);
        }
    }
#endif

#if !MOH_VIF0 /* channel 0 has no DIR bit: always memory -> VIF0 */
    if (!(chcr & 1u)) { /* DIR = 0: GS -> memory (VRAM read-back, BUSDIR = 1) */
        uint8_t *p = ee_ptr(ctx, madr);
        static int s_n = 0;
        if (s_n < 8) { s_n++; printf("[VIF1] read-back DMA: madr=0x%08X qwc=%u chcr=0x%X\n", madr, qwc, chcr); }
        if (p && qwc) gs_local_to_host(p, qwc);
        return chcr & 0xFFFFFEFFu;
    }
#endif

    uint32_t mode = (chcr >> 2) & 3u;
    int tte = (int)((chcr >> 6) & 1u);
    int tie = (int)((chcr >> 7) & 1u);
    uint32_t last_tag_hi = 0x70000000u; /* default END tag */
    uint32_t ret;

    uint32_t stream_len = vif1_stream_begin();

    if (mode == 0) { /* Normal mode */
        uint8_t *p = vif1_dma_ptr(ctx, madr);
        if (p && qwc > 0) vif1_stream_push(&stream_len, p, qwc * 4u);
        ret = (chcr & 0x0000FEFFu) | 0x70000000u;
    } else {
        /* Chain mode: flatten TTE + tag payloads into one contiguous VIF1 stream so DIRECT/UNPACK/MPG
         * commands placed in TTE (tp+8) seamlessly consume the following REF/CNT payload! */
        uint32_t cur_tadr = tadr_io ? *tadr_io : 0;
        uint32_t call_stack[4] = {0};
        int call_sp = 0;
        int guard = 0;
        while (guard++ < 8192) {
            uint8_t *tp = vif1_dma_ptr(ctx, cur_tadr);
            if (!tp) break;
            uint64_t tag;
            memcpy(&tag, tp, 8);
            uint32_t t_qwc  = (uint32_t)(tag & 0xFFFFu);
            uint32_t t_id   = (uint32_t)((tag >> 28) & 7u);
            uint32_t t_irq  = (uint32_t)((tag >> 31) & 1u);
            uint32_t t_addr = (uint32_t)((tag >> 32) & 0xFFFFFFF0u);
            last_tag_hi = (uint32_t)(tag & 0xFFFF0000u);

            if (tte) {
                vif1_stream_push(&stream_len, tp + 8, 2);
            }

            int ended = 0;
            if (t_id == 0) { /* REFE */
                uint8_t *dp = vif1_dma_ptr(ctx, t_addr);
                if (dp && t_qwc) vif1_stream_push(&stream_len, dp, t_qwc * 4u);
                cur_tadr += 16u;
                ended = 1;
            } else if (t_id == 1) { /* CNT */
                if (t_qwc) vif1_stream_push(&stream_len, tp + 16, t_qwc * 4u);
                cur_tadr += 16u + t_qwc * 16u;
            } else if (t_id == 2) { /* NEXT */
                if (t_qwc) vif1_stream_push(&stream_len, tp + 16, t_qwc * 4u);
                cur_tadr = t_addr;
            } else if (t_id == 3 || t_id == 4) { /* REF / REFS */
                uint8_t *dp = vif1_dma_ptr(ctx, t_addr);
                if (dp && t_qwc) vif1_stream_push(&stream_len, dp, t_qwc * 4u);
                cur_tadr += 16u;
            } else if (t_id == 5) { /* CALL */
                if (t_qwc) vif1_stream_push(&stream_len, tp + 16, t_qwc * 4u);
                if (call_sp < 4) call_stack[call_sp++] = cur_tadr + 16u + t_qwc * 16u;
                cur_tadr = t_addr;
            } else if (t_id == 6) { /* RET */
                if (t_qwc) vif1_stream_push(&stream_len, tp + 16, t_qwc * 4u);
                if (call_sp > 0) cur_tadr = call_stack[--call_sp];
                else ended = 1;
            } else if (t_id == 7) { /* END */
                if (t_qwc) vif1_stream_push(&stream_len, tp + 16, t_qwc * 4u);
                cur_tadr += 16u + t_qwc * 16u;
                ended = 1;
            }

            if (tadr_io) *tadr_io = cur_tadr;

            if (ended || (tie && t_irq)) {
                break;
            }
        }
        /* Return updated CHCR: STR=0 (idle), upper 16 bits = ACTUAL last DMA tag (bit 31 = t_irq) */
        ret = (chcr & 0x0000FEFFu) | last_tag_hi;
    }

    vif1_run_stream(stream_len);

    if (g_vif1_irq_pending) { /* only set if an i-bit was seen without a context */
        moh_fire_intc(ctx, VIF_INTC);
    }

    if (g_vif_stats > 0 && (g_vif1_kicks % 2000u) == 0) vif1_print_stats();
    return ret;
}

uint64_t vif1_get_kick_count(void) { return g_vif1_kicks; }
uint64_t vif1_get_direct_qwc(void) { return g_vif1_direct_qwc; }
uint64_t vif1_get_mscal_count(void) { return g_vif1_mscal_cnt; }
