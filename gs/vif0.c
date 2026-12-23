/* VIF0 (DMA channel 0, 0x10003800 registers, VIF0 FIFO) and VU0 local memory.
 *
 * The game uploads its VU0 microprograms and a block of constants (among them the identity matrix
 * at VU0 data address 0) through VIF0. EE code reads that block back with macro-mode VLQI, for
 * example the "set identity" routine at 0x004B0EB0, so dropping the upload turns every matrix built
 * from it into stale VF registers. */
#include <stdio.h>
#include <string.h>
#include "vif0.h"
#include "ee_mem.h"

uint8_t g_vu0_code[VU0_CODE_SIZE];

static uint32_t s_cycle, s_mask, s_mode, s_itop, s_mark, s_code, s_stat;
static uint32_t s_row[4], s_col[4];

/* Command being assembled: a VIFcode plus its data can span DMA transfers and tags. */
static uint32_t s_buf[1u + 1024u];
static uint32_t s_len, s_need;

static const uint8_t k_elem_bytes[16] = { 4, 2, 1, 0, 8, 4, 2, 0, 12, 6, 3, 0, 16, 8, 4, 2 };

static void cycle_cl_wl(uint32_t *cl, uint32_t *wl) {
    *cl = s_cycle & 0xFFu;
    *wl = (s_cycle >> 8) & 0xFFu;
    if (*cl == 0 && *wl == 0) { *cl = 1; *wl = 1; return; } /* no STCYCL yet: contiguous data */
    if (*wl == 0) *wl = 256u;
}

static uint32_t cmd_words(uint32_t w) {
    uint32_t cmd = (w >> 24) & 0x7Fu, num = (w >> 16) & 0xFFu;
    if (num == 0) num = 256u;
    if (cmd == 0x20) return 2;
    if (cmd == 0x30 || cmd == 0x31) return 5;
    if (cmd == 0x4A) return 1u + num * 2u;
    if (cmd >= 0x60) {
        uint32_t cl, wl, n;
        cycle_cl_wl(&cl, &wl);
        if (wl <= cl) n = num;
        else n = cl * (num / wl) + ((num % wl) < cl ? (num % wl) : cl);
        return 1u + (n * k_elem_bytes[cmd & 15u] + 3u) / 4u;
    }
    return 1;
}

static uint32_t read_comp(const uint8_t *p, const uint8_t *end, uint32_t vl, int usn) {
    if (vl == 0) { uint32_t v = 0; if (p + 4 <= end) memcpy(&v, p, 4); return v; }
    if (vl == 1) { uint16_t h = 0; if (p + 2 <= end) memcpy(&h, p, 2); return usn ? h : (uint32_t)(int32_t)(int16_t)h; }
    uint8_t b = p < end ? *p : 0;
    return usn ? b : (uint32_t)(int32_t)(int8_t)b;
}

static void unpack(uint32_t code, const uint32_t *data, uint32_t words) {
    uint32_t cmd = (code >> 24) & 0x7Fu, num = (code >> 16) & 0xFFu, imm = code & 0xFFFFu;
    uint32_t vn = (cmd >> 2) & 3u, vl = cmd & 3u, eb = k_elem_bytes[cmd & 15u];
    uint32_t addr = imm & 0x3FFu, cl, wl, cyc = 0;
    int m = (cmd >> 4) & 1, usn = (imm >> 14) & 1; /* the FLG bit (TOPS) exists on VIF1 only */
    if (num == 0) num = 256u;
    if (eb == 0) return;
    cycle_cl_wl(&cl, &wl);
    int fill = cl < wl;
    const uint8_t *p = (const uint8_t *)data, *end = p + words * 4u;
    for (uint32_t e = 0; e < num; e++) {
        uint32_t q[4];
        if (vl == 3) {
            uint32_t v = read_comp(p, end, 1, 1);
            q[0] = (v & 31u) << 3; q[1] = ((v >> 5) & 31u) << 3; q[2] = ((v >> 10) & 31u) << 3; q[3] = (v >> 15) << 7;
        } else {
            uint32_t cs = 4u >> vl;
            for (uint32_t c = 0; c < 4; c++)
                q[c] = read_comp(p + (vn == 0 ? 0 : vn == 1 ? (c & 1u) : c) * cs, end, vl, usn);
        }
        uint32_t row = cyc > 3u ? 3u : cyc, mrow = m ? (s_mask >> (row * 8u)) & 0xFFu : 0;
        uint32_t *dst = g_vu0_mem[addr & 0xFFu].u32;
        for (uint32_t c = 0; c < 4; c++) {
            uint32_t mb = (mrow >> (c * 2)) & 3u;
            if (mb == 0) {
                uint32_t v = q[c];
                if (vl != 3) {
                    if (s_mode == 1) v += s_row[c];
                    else if (s_mode == 2) { v += s_row[c]; s_row[c] = v; }
                    else if (s_mode == 3) s_row[c] = v;
                }
                dst[c] = v;
            } else if (mb == 1) dst[c] = s_row[c];
            else if (mb == 2) dst[c] = s_col[row];
        }
        addr++; cyc++;
        if (!fill) { p += eb; if (cyc >= wl) { addr += cl - wl; cyc = 0; } }
        else { if (cyc <= cl) p += eb; if (cyc >= wl) cyc = 0; }
    }
}

static void exec_cmd(EEContext *ctx) {
    uint32_t w = s_buf[0], cmd = (w >> 24) & 0x7Fu, imm = w & 0xFFFFu;
    s_code = w;
    if (cmd == 0x01) s_cycle = imm;
    else if (cmd == 0x04) s_itop = imm & 0x3FFu;
    else if (cmd == 0x05) s_mode = imm & 3u;
    else if (cmd == 0x07) { s_mark = imm; s_stat |= 0x40u; }
    else if (cmd == 0x14 || cmd == 0x15) vu0_start_micro(ctx, imm);
    else if (cmd == 0x17) vu0_start_micro(ctx, 0xFFFFFFFFu);
    else if (cmd == 0x20) s_mask = s_buf[1];
    else if (cmd == 0x30) memcpy(s_row, s_buf + 1, 16);
    else if (cmd == 0x31) memcpy(s_col, s_buf + 1, 16);
    else if (cmd == 0x4A) {
        for (uint32_t k = 1; k < s_need; k++)
            memcpy(g_vu0_code + ((imm * 8u + (k - 1u) * 4u) & (VU0_CODE_SIZE - 1u)), &s_buf[k], 4);
    } else if (cmd >= 0x60) unpack(w, s_buf + 1, s_need - 1u);
}

void vif0_feed(EEContext *ctx, const void *src, uint32_t words) {
    const uint8_t *p = (const uint8_t *)src;
    while (words) {
        if (s_len == 0) {
            memcpy(&s_buf[0], p, 4);
            p += 4; words--;
            s_len = 1;
            s_need = cmd_words(s_buf[0]);
        }
        uint32_t n = s_need - s_len;
        if (n > words) n = words;
        memcpy(s_buf + s_len, p, (size_t)n * 4u);
        p += n * 4u; words -= n; s_len += n;
        if (s_len == s_need) { s_len = 0; exec_cmd(ctx); }
    }
}

static void feed_mem(EEContext *ctx, uint32_t addr, uint32_t qwc) {
    for (; qwc; qwc--, addr += 16u) {
        const uint8_t *p = ee_ptr(ctx, addr);
        if (!p) return;
        vif0_feed(ctx, p, 4);
    }
}

void vif0_dma_kick(EEContext *ctx, uint32_t chcr, uint32_t *madr, uint32_t *qwc, uint32_t *tadr) {
    feed_mem(ctx, *madr, *qwc);
    *madr += *qwc * 16u;
    *qwc = 0;
    if (((chcr >> 2) & 3u) != 1u) return;
    uint32_t stack[2], sp = 0;
    for (int guard = 0; guard < 65536; guard++) {
        const uint8_t *tp = ee_ptr(ctx, *tadr);
        uint32_t tag[4];
        if (!tp) return;
        memcpy(tag, tp, 16);
        uint32_t n = tag[0] & 0xFFFFu, id = (tag[0] >> 28) & 7u, addr = tag[1] & 0x7FFFFFF0u;
        uint32_t data = *tadr + 16u, next = data + n * 16u;
        int end = 0;
        if (chcr & 0x40u) vif0_feed(ctx, tag + 2, 2);
        switch (id) {
            case 0: data = addr; next = *tadr + 16u; end = 1; break;   /* refe */
            case 1: break;                                             /* cnt */
            case 2: next = addr; break;                                /* next */
            case 3: case 4: data = addr; next = *tadr + 16u; break;    /* ref / refs */
            case 5: if (sp < 2) stack[sp++] = next; next = addr; break; /* call */
            case 6: if (sp) next = stack[--sp]; else end = 1; break;   /* ret */
            default: end = 1; break;                                   /* end */
        }
        feed_mem(ctx, data, n);
        *tadr = next;
        if (end || ((chcr & 0x80u) && (tag[0] >> 31))) return;
    }
}

uint32_t vif0_rd32(uint32_t phys) {
    switch (phys & 0xFFu) {
        case 0x00: return s_stat;
        case 0x30: return s_mark;
        case 0x40: return s_cycle;
        case 0x50: return s_mode;
        case 0x70: return s_mask;
        case 0x80: return s_code;
        case 0x90: case 0xD0: return s_itop;
        default: break;
    }
    uint32_t i = ((phys & 0xFFu) >> 4) & 3u;
    return (phys & 0x100u) ? ((phys & 0x40u) ? s_col[i] : s_row[i]) : 0;
}

void vif0_wr32(uint32_t phys, uint32_t val) {
    switch (phys & 0x1FFu) {
        case 0x10: if (val & 1u) { s_len = 0; s_stat = 0; } break; /* FBRST.RST */
        case 0x30: s_mark = val & 0xFFFFu; s_stat &= ~0x40u; break;
        default: break;
    }
}

void vu0_start_micro(EEContext *ctx, uint32_t pc) {
    static int warned = 0;
    (void)ctx;
    if (warned++ < 8) fprintf(stderr, "[VU0] microprogram at 0x%X not emulated\n", pc * 8u);
}
