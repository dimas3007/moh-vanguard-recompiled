#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "vif1.h"
#include "vu1.h"
#include "gs.h"
#include "ee_mem.h"

/* PS2 VIF1 state (0x10003C00..0x10003D00) wired to VU1 Microcode Interpreter */
static uint32_t g_vif1_stat = 0;
static uint32_t g_vif1_mark = 0;
static uint32_t g_vif1_code = 0;
static uint32_t g_vif1_cycle = 0;
static uint32_t g_vif1_mask = 0;
static uint32_t g_vif1_mode = 0;
static uint32_t g_vif1_base = 0;
static uint32_t g_vif1_ofst = 0;
static uint32_t g_vif1_tops = 0;
static uint32_t g_vif1_itop = 0;
static uint32_t g_vif1_top  = 0;
static uint32_t g_vif1_dbf  = 0;
static uint32_t g_vif1_row[4];
static uint32_t g_vif1_col[4];

static uint64_t g_vif1_kicks = 0;
static uint64_t g_vif1_direct_qwc = 0;
static uint64_t g_vif1_mscal_cnt = 0;
static int      g_vif1_irq_pending = 0;
static EEContext *g_vif1_ctx = NULL;
static int      g_vif1_stalled = 0;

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
    g_vif1_stat |= 0x800u; /* INT */
    ctx->in_intc = 0;
    moh_fire_intc(ctx, 5u);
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
        if (s_n < 4) { s_n++; printf("[VIF1] i-bit stall not released by handler (code=0x%08X)\n", g_vif1_code); }
        g_vif1_stalled = 0;
    }
}

void vif1_init(void) {
    g_vif1_stat = g_vif1_mark = g_vif1_code = 0;
    g_vif1_cycle = g_vif1_mask = g_vif1_mode = 0;
    g_vif1_base = g_vif1_ofst = g_vif1_tops = g_vif1_itop = g_vif1_top = g_vif1_dbf = 0;
    memset(g_vif1_row, 0, sizeof(g_vif1_row));
    memset(g_vif1_col, 0, sizeof(g_vif1_col));
    vu1_init();
    g_vif1_kicks = g_vif1_direct_qwc = g_vif1_mscal_cnt = 0;
    g_vif1_irq_pending = 0;
}

uint32_t vif1_rd32(uint32_t phys) {
    switch (phys) {
        case 0x10003C00u: return g_vif1_stat;
        case 0x10003C30u: return g_vif1_mark;
        case 0x10003C40u: return g_vif1_cycle;
        case 0x10003C50u: return g_vif1_mode;
        case 0x10003C80u: return g_vif1_code;
        case 0x10003C90u: return g_vif1_itop;
        case 0x10003CA0u: return g_vif1_base;
        case 0x10003CB0u: return g_vif1_ofst;
        case 0x10003CC0u: return g_vif1_tops;
        case 0x10003CE0u: return g_vif1_top;
        default: return 0;
    }
}

void vif1_wr32(uint32_t phys, uint32_t val) {
    switch (phys) {
        case 0x10003C10u: /* VIF1_FBRST */
            if (val & 1u) vif1_init();
            if (val & 8u) { g_vif1_stalled = 0; g_vif1_stat &= ~0xF00u; } /* STC */
            break;
        case 0x10003C20u: /* VIF1_ERR */
            break;
        case 0x10003C30u: /* VIF1_MARK */
            g_vif1_mark = val;
            g_vif1_stat &= ~0x40u;
            break;
        default: break;
    }
}

static void vif1_parse_words(const uint32_t *words, uint32_t count) {
    uint32_t i = 0;
    int ibit = 0;
    while (i < count) {
        if (ibit) { ibit = 0; vif1_raise_irq(); }
        uint32_t w = words[i++];
        g_vif1_code = w;
        ibit = (int)(w >> 31);
        uint32_t cmd = (w >> 24) & 0x7Fu;
        uint32_t num = (w >> 16) & 0xFFu;
        uint32_t imm = w & 0xFFFFu;

        if (cmd == 0x00) { /* NOP */
            continue;
        } else if (cmd == 0x01) { /* STCYCL */
            g_vif1_cycle = imm;
        } else if (cmd == 0x02) { /* OFFSET */
            g_vif1_ofst = imm & 0x3FFu;
            g_vif1_dbf = 0;
            g_vif1_tops = g_vif1_base;
        } else if (cmd == 0x03) { /* BASE */
            g_vif1_base = imm & 0x3FFu;
        } else if (cmd == 0x04) { /* ITOP */
            g_vif1_itop = imm & 0x3FFu;
        } else if (cmd == 0x05) { /* STMOD */
            g_vif1_mode = imm & 3u;
        } else if (cmd == 0x06) { /* MSKPATH3 */
            /* ignore */
        } else if (cmd == 0x07) { /* MARK */
            g_vif1_mark = imm;
            g_vif1_stat |= 0x40u;
        } else if (cmd == 0x10 || cmd == 0x11 || cmd == 0x13) { /* FLUSHE / FLUSH / FLUSHA */
            /* VU1 synchronous in HLE */
        } else if (cmd == 0x14 || cmd == 0x15 || cmd == 0x17) { /* MSCAL / MSCALF / MSCNT */
            g_vif1_mscal_cnt++;
            g_vif1_top = g_vif1_tops;
            g_vif1_dbf ^= 1u;
            g_vif1_tops = (g_vif1_base + (g_vif1_dbf ? g_vif1_ofst : 0u)) & 0x3FFu;
            g_vu1.top  = g_vif1_top;
            g_vu1.tops = g_vif1_tops;
            g_vu1.itop = g_vif1_itop;
            vu1_run(imm, cmd == 0x17);
        } else if (cmd == 0x20) { /* STMASK */
            if (i < count) g_vif1_mask = words[i++];
        } else if (cmd == 0x30) { /* STROW */
            for (int k = 0; k < 4 && i < count; k++) g_vif1_row[k] = words[i++];
        } else if (cmd == 0x31) { /* STCOL */
            for (int k = 0; k < 4 && i < count; k++) g_vif1_col[k] = words[i++];
        } else if (cmd == 0x4A) { /* MPG: upload VU1 microcode */
            uint32_t dw_cnt = (num == 0) ? 256u : num; /* 64-bit instructions */
            uint32_t w_cnt = dw_cnt * 2u;
            uint32_t addr = (imm * 8u) & 0x3FFFu;
            uint32_t avail = (i + w_cnt <= count) ? w_cnt : (count - i);
            vu1_write_code(addr, (const uint8_t *)&words[i], avail * 4u);
            i += avail;
        } else if (cmd == 0x50 || cmd == 0x51) { /* DIRECT / DIRECTHL: feed GIF directly! */
            uint32_t qwc = (imm == 0) ? 65536u : imm;
            uint32_t w_cnt = qwc * 4u;
            uint32_t avail_q = (count - i) / 4u;
            if (qwc > avail_q) qwc = avail_q;
            if (qwc > 0) {
                g_vif1_direct_qwc += qwc;
                gs_gif_feed((const uint8_t *)&words[i], qwc);
            }
            i += (w_cnt <= count - i) ? w_cnt : (count - i);
        } else if (cmd >= 0x60) { /* UNPACK -> VU1 data memory */
            uint32_t vn  = (cmd >> 2) & 3u;
            uint32_t vl  = cmd & 3u;
            int      m   = (int)((cmd >> 4) & 1u);
            int      usn = (int)((imm >> 14) & 1u);
            int      flg = (int)((imm >> 15) & 1u);
            uint32_t addr = (imm & 0x3FFu) + (flg ? g_vif1_tops : 0u);
            uint32_t elems = (num == 0) ? 256u : num;
            uint32_t comps = vn + 1u;
            uint32_t cl = g_vif1_cycle & 0xFFu;
            uint32_t wl = (g_vif1_cycle >> 8) & 0xFFu;
            if (wl == 0) wl = 1;
            if (cl == 0) cl = 1;

            const uint8_t *src = (const uint8_t *)&words[i];
            uint32_t max_bytes = (count - i) * 4u;
            uint32_t byte_pos = 0;

            for (uint32_t e = 0; e < elems; e++) {
                uint32_t q[4] = {0, 0, 0, 0};
                if (vl == 3) { /* V4-5: 16-bit RGBA5551 */
                    if (byte_pos + 2u <= max_bytes) {
                        uint16_t p;
                        memcpy(&p, src + byte_pos, 2);
                        byte_pos += 2u;
                        q[0] = (p & 31u) << 3;
                        q[1] = ((p >> 5) & 31u) << 3;
                        q[2] = ((p >> 10) & 31u) << 3;
                        q[3] = ((p >> 15) & 1u) << 7;
                    }
                } else {
                    for (uint32_t c = 0; c < comps; c++) {
                        uint32_t v = 0;
                        if (vl == 0 && byte_pos + 4u <= max_bytes) {
                            memcpy(&v, src + byte_pos, 4);
                            byte_pos += 4u;
                        } else if (vl == 1 && byte_pos + 2u <= max_bytes) {
                            uint16_t h;
                            memcpy(&h, src + byte_pos, 2);
                            byte_pos += 2u;
                            v = usn ? (uint32_t)h : (uint32_t)(int32_t)(int16_t)h;
                        } else if (vl == 2 && byte_pos + 1u <= max_bytes) {
                            uint8_t b = src[byte_pos++];
                            v = usn ? (uint32_t)b : (uint32_t)(int32_t)(int8_t)b;
                        }
                        q[c] = v;
                    }
                    if (vn == 0) { q[1] = q[2] = q[3] = q[0]; } /* S-format replicates */
                }
                uint32_t dst_idx = addr & 0x3FFu;
                uint32_t wrow = e % wl; /* mask / COL row = position inside the write cycle */
                if (wrow > 3u) wrow = 3u;
                for (int c = 0; c < 4; c++) {
                    if (vl != 3 && vn < 3 && c > (int)vn && vn != 0) {
                        /* V2/V3: lanes past the data keep memory contents unless masked */
                        uint32_t mb = m ? ((g_vif1_mask >> (wrow * 8u + c * 2u)) & 3u) : 3u;
                        if (mb == 1) g_vu1.mem[dst_idx].u[c] = g_vif1_row[c];
                        else if (mb == 2) g_vu1.mem[dst_idx].u[c] = g_vif1_col[wrow];
                        continue;
                    }
                    uint32_t m_bits = m ? ((g_vif1_mask >> (wrow * 8u + c * 2u)) & 3u) : 0u;
                    if (m_bits == 0) {
                        uint32_t v = q[c];
                        if (g_vif1_mode == 1) v += g_vif1_row[c];                          /* offset */
                        else if (g_vif1_mode == 2) { v += g_vif1_row[c]; g_vif1_row[c] = v; } /* difference */
                        g_vu1.mem[dst_idx].u[c] = v;
                    }
                    else if (m_bits == 1) g_vu1.mem[dst_idx].u[c] = g_vif1_row[c];
                    else if (m_bits == 2) g_vu1.mem[dst_idx].u[c] = g_vif1_col[wrow];
                }
                addr += (cl >= wl && ((e + 1u) % wl == 0)) ? (cl - wl + 1u) : 1u;
            }
            uint32_t w_cnt = (byte_pos + 3u) / 4u;
            i += (w_cnt <= count - i) ? w_cnt : (count - i);
        }
    }
    if (ibit) vif1_raise_irq();
}

static uint32_t *g_vif1_stream = NULL;
static uint32_t  g_vif1_stream_cap = 0;

static void vif1_stream_push(uint32_t *len_io, const void *src, uint32_t num_words) {
    if (!src || num_words == 0) return;
    uint32_t need = *len_io + num_words;
    if (need > g_vif1_stream_cap) {
        uint32_t ncap = g_vif1_stream_cap ? g_vif1_stream_cap * 2u : 65536u;
        while (ncap < need) ncap *= 2u;
        uint32_t *nb = (uint32_t *)realloc(g_vif1_stream, (size_t)ncap * 4u);
        if (!nb) return;
        g_vif1_stream = nb;
        g_vif1_stream_cap = ncap;
    }
    memcpy(g_vif1_stream + *len_io, src, (size_t)num_words * 4u);
    *len_io = need;
}

uint32_t vif1_dma_kick(EEContext *ctx, uint32_t chcr, uint32_t madr, uint32_t qwc, uint32_t *tadr_io) {
    g_vif1_kicks++;
    g_vif1_irq_pending = 0;
    g_vif1_ctx = ctx;

    uint32_t mode = (chcr >> 2) & 3u;
    int tte = (int)((chcr >> 6) & 1u);
    int tie = (int)((chcr >> 7) & 1u);
    uint32_t last_tag_hi = 0x70000000u; /* default END tag */

    if (mode == 0) { /* Normal mode */
        uint8_t *p = ee_ptr(ctx, madr);
        if (p && qwc > 0) vif1_parse_words((const uint32_t *)p, qwc * 4u);
        return (chcr & 0x0000FEFFu) | 0x70000000u;
    }

    /* Chain mode: flatten TTE + tag payloads into one contiguous VIF1 stream so DIRECT/UNPACK/MPG
     * commands placed in TTE (tp+8) seamlessly consume the following REF/CNT payload! */
    uint32_t stream_len = 0;
    uint32_t cur_tadr = tadr_io ? *tadr_io : 0;
    uint32_t call_stack[4] = {0};
    int call_sp = 0;
    int guard = 0;
    while (guard++ < 8192) {
        uint8_t *tp = ee_ptr(ctx, cur_tadr);
        if (!tp) break;
        uint64_t tag;
        memcpy(&tag, tp, 8);
        uint32_t t_qwc  = (uint32_t)(tag & 0xFFFFu);
        uint32_t t_id   = (uint32_t)((tag >> 28) & 7u);
        uint32_t t_irq  = (uint32_t)((tag >> 31) & 1u);
        uint32_t t_addr = (uint32_t)((tag >> 32) & 0x7FFFFFF0u);
        last_tag_hi = (uint32_t)(tag & 0xFFFF0000u);

        if (tte) {
            vif1_stream_push(&stream_len, tp + 8, 2);
        }

        int ended = 0;
        if (t_id == 0) { /* REFE */
            uint8_t *dp = ee_ptr(ctx, t_addr);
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
            uint8_t *dp = ee_ptr(ctx, t_addr);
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

    if (stream_len > 0) {
        vif1_parse_words(g_vif1_stream, stream_len);
    }

    if (g_vif1_irq_pending) {
        moh_fire_intc(ctx, 5u);
    }

    /* Return updated CHCR: STR=0 (idle), upper 16 bits = ACTUAL last DMA tag (bit 31 = t_irq) */
    return (chcr & 0x0000FEFFu) | last_tag_hi;
}

uint64_t vif1_get_kick_count(void) { return g_vif1_kicks; }
uint64_t vif1_get_direct_qwc(void) { return g_vif1_direct_qwc; }
uint64_t vif1_get_mscal_count(void) { return g_vif1_mscal_cnt; }
