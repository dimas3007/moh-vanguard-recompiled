/* SPU2 voice mixer for the IOP sound driver HLE (see spu2.h).
 *
 * The register model follows libsd's entry encoding: entry bit 0 = core, bits 1-5 = voice,
 * bits 8-15 = register (SD_VP_VOLL 0x00 .. SD_S_VMIXER 0x1B, SD_VA_SSA 0x20 ..).
 * Mixing follows the SPU2 data path as PCSX2 models it: per-voice ADPCM decode, pitch
 * resampling (0x1000 = 48 kHz), ADSR envelope, voice volume, VMIXL/VMIXR dry gates, then per
 * core: voices + core input (memin, BVOL) + external input (core1 only: core0's output, AVOL),
 * gated by MMIX, times MVOL. Core1's output is the console output. Reverb (wet path) and pitch
 * modulation are not modelled; noise voices play silence. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "spu2.h"

uint8_t g_spu_ram[SPU2_RAM_SIZE];

enum { PH_OFF = 0, PH_ATTACK, PH_DECAY, PH_SUSTAIN, PH_RELEASE };

typedef struct {
    uint16_t voll, volr, pitch, adsr1, adsr2;
    int32_t  vol_l, vol_r;          /* effective fixed volumes (-0x8000..0x7FFE) */
    uint32_t ssa, lsa, cur;         /* byte addresses in SPU RAM */
    int      lsa_custom;
    int      active;
    int      phase;
    int32_t  env;
    int32_t  env_cnt;
    uint32_t counter;               /* pitch accumulator, 12-bit fraction */
    int16_t  dec[28];
    int      dec_pos;               /* next decoded sample index; 28 = need a new block */
    uint8_t  dec_flags;
    uint32_t dec_addr;
    int32_t  h1, h2;                /* ADPCM history */
    int32_t  s0, s1;                /* last two output-rate input samples for interpolation */
} Voice;

typedef struct {
    Voice    v[24];
    uint32_t vmixl, vmixr, vmixel, vmixer, pmon, non, endx;
    uint16_t mmix;
    int32_t  mvol_l, mvol_r, evol_l, evol_r, avol_l, avol_r, bvol_l, bvol_r;
    uint16_t mvol_raw_l, mvol_raw_r;
    uint32_t esa, eea, irqa, tsa;
    uint32_t attr;
    /* core input block transfer (memin) */
    int      bt_active, bt_loop;
    uint32_t bt_addr, bt_size, bt_pos;  /* bt_pos in stereo frames */
} Core;

static Core g_core[2];

static const int32_t k_fpos[5] = { 0, 60, 115, 98, 122 };
static const int32_t k_fneg[5] = { 0, 0, -52, -55, -60 };

static int32_t vol_decode(uint16_t raw, int32_t prev) {
    if (!(raw & 0x8000)) return (int16_t)(uint16_t)(raw << 1);
    /* Sweep mode: not modelled; jump to the sweep's end point. */
    (void)prev;
    if (raw & 0x2000) return 0;           /* decreasing sweep */
    return (raw & 0x1000) ? -0x7FFF : 0x7FFF;
}

void sd_init(void) {
    memset(g_core, 0, sizeof(g_core));
    /* libsd's init leaves core1 listening to core0 (external input at full volume). */
    g_core[1].avol_l = g_core[1].avol_r = 0x7FFF;
}

static void voice_keyon(Core *c, int vi) {
    Voice *v = &c->v[vi];
    static int klog = -1;
    if (klog < 0) { const char *e = getenv("MOH_AUDIO_LOG"); klog = e ? 200 : 0; }
    if (klog > 0) {
        klog--;
        printf("[SPU2] KON core%d v%02d ssa=%05X pitch=%04X vol=%04X/%04X adsr=%04X/%04X mix=%d%d hdr=%02X%02X\n",
               (int)(c - g_core), vi, v->ssa, v->pitch, v->voll, v->volr, v->adsr1, v->adsr2,
               (c->vmixl >> vi) & 1, (c->vmixr >> vi) & 1, g_spu_ram[v->ssa & ~0xFu], g_spu_ram[(v->ssa & ~0xFu) + 1]);
    }
    v->active = 1;
    v->phase = PH_ATTACK;
    v->env = 0;
    v->env_cnt = 0;
    v->cur = v->ssa & ~0xFu;
    if (!v->lsa_custom) v->lsa = v->cur;
    v->dec_pos = 28;
    v->h1 = v->h2 = 0;
    v->s0 = v->s1 = 0;
    v->counter = 0;
    c->endx &= ~(1u << vi);
}

static void voice_keyoff(Core *c, int vi) {
    Voice *v = &c->v[vi];
    if (v->active && v->phase != PH_OFF) v->phase = PH_RELEASE;
}

void sd_set_param(uint32_t entry, uint32_t value) {
    int core = entry & 1, vi = (entry >> 1) & 0x1F, reg = (entry >> 8) & 0xFF;
    Core *c = &g_core[core];
    uint16_t val = (uint16_t)value;
    if (reg <= 0x07) {
        if (vi >= 24) return;
        Voice *v = &c->v[vi];
        switch (reg) {
            case 0x00: v->voll = val; v->vol_l = vol_decode(val, v->vol_l); break;
            case 0x01: v->volr = val; v->vol_r = vol_decode(val, v->vol_r); break;
            case 0x02: v->pitch = val; break;
            case 0x03: v->adsr1 = val; break;
            case 0x04: v->adsr2 = val; break;
            case 0x05: v->env = val & 0x7FFF; break;
            default: break;
        }
        return;
    }
    switch (reg) {
        case 0x08: c->mmix = val; break;
        case 0x09: c->mvol_raw_l = val; c->mvol_l = vol_decode(val, c->mvol_l); break;
        case 0x0A: c->mvol_raw_r = val; c->mvol_r = vol_decode(val, c->mvol_r); break;
        case 0x0B: c->evol_l = (int16_t)val; break;
        case 0x0C: c->evol_r = (int16_t)val; break;
        case 0x0D: c->avol_l = (int16_t)val; break;
        case 0x0E: c->avol_r = (int16_t)val; break;
        case 0x0F: c->bvol_l = (int16_t)val; break;
        case 0x10: c->bvol_r = (int16_t)val; break;
        default: break;
    }
}

uint32_t sd_get_param(uint32_t entry) {
    int core = entry & 1, vi = (entry >> 1) & 0x1F, reg = (entry >> 8) & 0xFF;
    Core *c = &g_core[core];
    if (reg <= 0x07 && vi < 24) {
        Voice *v = &c->v[vi];
        switch (reg) {
            case 0x00: return v->voll;
            case 0x01: return v->volr;
            case 0x02: return v->pitch;
            case 0x03: return v->adsr1;
            case 0x04: return v->adsr2;
            case 0x05: return v->active ? (uint32_t)v->env : 0;
            case 0x06: return (uint16_t)(v->vol_l >> 1);
            case 0x07: return (uint16_t)(v->vol_r >> 1);
        }
    }
    switch (reg) {
        case 0x08: return c->mmix;
        case 0x09: return c->mvol_raw_l;
        case 0x0A: return c->mvol_raw_r;
        case 0x11: return (uint16_t)(c->mvol_l >> 1);
        case 0x12: return (uint16_t)(c->mvol_r >> 1);
    }
    return 0;
}

void sd_set_switch(uint32_t entry, uint32_t value) {
    int core = entry & 1, reg = (entry >> 8) & 0xFF;
    Core *c = &g_core[core];
    value &= 0xFFFFFFu;
    switch (reg) {
        case 0x13: c->pmon = value; break;
        case 0x14: c->non = value; break;
        case 0x15: for (int i = 0; i < 24; i++) if (value & (1u << i)) voice_keyon(c, i); break;
        case 0x16: for (int i = 0; i < 24; i++) if (value & (1u << i)) voice_keyoff(c, i); break;
        case 0x17: c->endx = value; break;
        case 0x18: c->vmixl = value; break;
        case 0x19: c->vmixel = value; break;
        case 0x1A: c->vmixr = value; break;
        case 0x1B: c->vmixer = value; break;
        default: break;
    }
}

uint32_t sd_get_switch(uint32_t entry) {
    int core = entry & 1, reg = (entry >> 8) & 0xFF;
    Core *c = &g_core[core];
    switch (reg) {
        case 0x13: return c->pmon;
        case 0x14: return c->non;
        case 0x17: return c->endx;
        case 0x18: return c->vmixl;
        case 0x19: return c->vmixel;
        case 0x1A: return c->vmixr;
        case 0x1B: return c->vmixer;
    }
    return 0;
}

void sd_set_addr(uint32_t entry, uint32_t value) {
    int core = entry & 1, vi = (entry >> 1) & 0x1F, reg = (entry >> 8) & 0xFF;
    Core *c = &g_core[core];
    value &= (SPU2_RAM_SIZE - 1);
    if (reg >= 0x20 && reg <= 0x22) {
        if (vi >= 24) return;
        Voice *v = &c->v[vi];
        if (reg == 0x20) { v->ssa = value & ~0xFu; v->lsa_custom = 0; }
        else if (reg == 0x21) { v->lsa = value & ~0xFu; v->lsa_custom = 1; }
        else { v->cur = value & ~0xFu; v->dec_pos = 28; }
        return;
    }
    switch (reg) {
        case 0x1C: c->esa = value; break;
        case 0x1D: c->eea = value; break;
        case 0x1E: c->tsa = value; break;
        case 0x1F: c->irqa = value; break;
    }
}

uint32_t sd_get_addr(uint32_t entry) {
    int core = entry & 1, vi = (entry >> 1) & 0x1F, reg = (entry >> 8) & 0xFF;
    Core *c = &g_core[core];
    if (reg >= 0x20 && reg <= 0x22 && vi < 24) {
        Voice *v = &c->v[vi];
        if (reg == 0x20) return v->ssa;
        if (reg == 0x21) return v->lsa;
        return v->dec_pos < 28 ? v->dec_addr : v->cur;
    }
    switch (reg) {
        case 0x1C: return c->esa;
        case 0x1D: return c->eea;
        case 0x1E: return c->tsa;
        case 0x1F: return c->irqa;
    }
    return 0;
}

void sd_set_core_attr(uint32_t entry, uint32_t value) {
    (void)entry; (void)value;
}

/* ---- block transfer (core input) ---- */
void spu2_block_start(int ch, uint32_t iop_addr, uint32_t size, int loop) {
    Core *c = &g_core[ch & 1];
    c->bt_active = size >= 0x400u;
    c->bt_loop = loop;
    c->bt_addr = iop_addr;
    c->bt_size = size & ~0x3FFu;
    c->bt_pos = 0;
}
void spu2_block_stop(int ch) { g_core[ch & 1].bt_active = 0; }
int spu2_block_active(int ch) { return g_core[ch & 1].bt_active; }
uint32_t spu2_block_status(int ch) {
    Core *c = &g_core[ch & 1];
    if (!c->bt_active) return 0;
    uint32_t frames = c->bt_size / 4u;
    uint32_t half = c->bt_pos >= frames / 2 ? 1u : 0u;
    return (half << 24) | ((c->bt_addr + c->bt_pos * 4u) & 0xFFFFFFu);
}
int spu2_frames_to_irq(int ch) {
    Core *c = &g_core[ch & 1];
    if (!c->bt_active) return 0;
    uint32_t frames = c->bt_size / 4u, half = frames / 2u;
    return (int)(c->bt_pos < half ? half - c->bt_pos : frames - c->bt_pos);
}

/* ---- voice rendering ---- */
static void decode_block(Voice *v) {
    const uint8_t *b = &g_spu_ram[v->cur & (SPU2_RAM_SIZE - 1) & ~0xFu];
    int shift = b[0] & 0xF, filt = (b[0] >> 4) & 0x7;
    if (shift > 12) shift = 9;
    if (filt > 4) filt = 4;
    v->dec_flags = b[1];
    v->dec_addr = v->cur;
    if ((b[1] & 4) && !v->lsa_custom) v->lsa = v->cur;
    for (int i = 0; i < 28; i++) {
        int nib = (b[2 + (i >> 1)] >> ((i & 1) * 4)) & 0xF;
        int32_t s = (int32_t)(int16_t)(uint16_t)(nib << 12) >> shift;
        s += (v->h1 * k_fpos[filt] + v->h2 * k_fneg[filt] + 32) >> 6;
        if (s > 32767) s = 32767;
        if (s < -32768) s = -32768;
        v->h2 = v->h1;
        v->h1 = s;
        v->dec[i] = (int16_t)s;
    }
    v->dec_pos = 0;
}

/* Fetch the next input-rate sample; handles block flags. Returns 0 when the voice stopped. */
static int next_sample(Core *c, int vi, int32_t *out) {
    Voice *v = &c->v[vi];
    if (v->dec_pos >= 28) decode_block(v);
    *out = v->dec[v->dec_pos++];
    if (v->dec_pos >= 28) {
        uint8_t fl = v->dec_flags;
        if (fl & 1) {
            c->endx |= 1u << vi;
            v->cur = v->lsa;
            if (!(fl & 2)) {           /* loop end without repeat: voice is muted */
                v->phase = PH_OFF;
                v->env = 0;
                v->active = 0;
                return 0;
            }
        } else {
            v->cur = (v->cur + 16u) & (SPU2_RAM_SIZE - 1);
        }
    }
    return 1;
}

static void env_tick(Voice *v, int rate, int dec, int expo) {
    if (rate >= 0x7F) return;                      /* "infinite" rate: hold */
    int r4 = rate >> 2;
    int32_t step = dec ? (-8 + (rate & 3)) : (7 - (rate & 3));
    int32_t cycles = 1;
    if (r4 < 11) step <<= (11 - r4); else cycles = 1 << (r4 - 11);
    if (expo && !dec && v->env > 0x6000) cycles <<= 2;
    if (expo && dec) step = (step * v->env) >> 15;
    if (++v->env_cnt < cycles) return;
    v->env_cnt = 0;
    v->env += step;
    if (v->env > 0x7FFF) v->env = 0x7FFF;
    if (v->env < 0) v->env = 0;
}

static void env_update(Voice *v) {
    switch (v->phase) {
        case PH_ATTACK:
            env_tick(v, (v->adsr1 >> 8) & 0x7F, 0, (v->adsr1 & 0x8000) != 0);
            if (v->env >= 0x7FFF) { v->env = 0x7FFF; v->phase = PH_DECAY; v->env_cnt = 0; }
            break;
        case PH_DECAY: {
            int32_t sl = (((v->adsr1 & 0xF) + 1) * 0x800);
            env_tick(v, ((v->adsr1 >> 4) & 0xF) * 4, 1, 1);
            if (v->env <= sl) { v->phase = PH_SUSTAIN; v->env_cnt = 0; }
            break;
        }
        case PH_SUSTAIN:
            env_tick(v, (v->adsr2 >> 6) & 0x7F, (v->adsr2 & 0x4000) != 0, (v->adsr2 & 0x8000) != 0);
            break;
        case PH_RELEASE:
            env_tick(v, (v->adsr2 & 0x1F) * 4, 1, (v->adsr2 & 0x20) != 0);
            if (v->env <= 0) { v->env = 0; v->phase = PH_OFF; v->active = 0; }
            break;
        default: break;
    }
}

static inline int32_t clamp16(int32_t x) { return x > 32767 ? 32767 : (x < -32768 ? -32768 : x); }

uint32_t spu2_render(int16_t *out, int frames, const uint8_t *iop_ram) {
    uint32_t irq = 0;
    static int mute = -1;   /* MOH_SPU_MUTE debug: bit0 voices, bit1 core input */
    if (mute < 0) { const char *e = getenv("MOH_SPU_MUTE"); mute = e ? atoi(e) : 0; }
    for (int f = 0; f < frames; f++) {
        int32_t core_out_l = 0, core_out_r = 0;
        for (int ci = 0; ci < 2; ci++) {
            Core *c = &g_core[ci];
            int32_t sl = 0, sr = 0;
            for (int vi = 0; vi < 24; vi++) {
                Voice *v = &c->v[vi];
                if (!v->active) continue;
                uint32_t step = v->pitch > 0x3FFF ? 0x3FFF : v->pitch;
                v->counter += step;
                int alive = 1;
                while (v->counter >= 0x1000u) {
                    v->counter -= 0x1000u;
                    int32_t s;
                    alive = next_sample(c, vi, &s);
                    if (!alive) break;
                    v->s0 = v->s1;
                    v->s1 = s;
                }
                if (!alive) continue;
                int32_t frac = (int32_t)(v->counter & 0xFFF);
                int32_t smp = v->s0 + (((v->s1 - v->s0) * frac) >> 12);
                if (c->non & (1u << vi)) smp = 0;
                env_update(v);
                int32_t e = (smp * v->env) >> 15;
                if (c->vmixl & (1u << vi)) sl += (e * v->vol_l) >> 15;
                if (c->vmixr & (1u << vi)) sr += (e * v->vol_r) >> 15;
            }
            int32_t ol = 0, orr = 0;
            if (mute & 1) sl = sr = 0;
            if (c->mmix & 0x800) ol += sl;
            if (c->mmix & 0x400) orr += sr;
            if (c->bt_active) {
                uint32_t p = c->bt_pos, blk = p >> 8, idx = p & 0xFF;
                uint32_t a = c->bt_addr + blk * 0x400u + idx * 2u;
                int32_t il = 0, ir = 0;
                if (a + 0x202u <= 0x200000u && !(mute & 2)) {
                    il = (int16_t)(iop_ram[a] | (iop_ram[a + 1] << 8));
                    ir = (int16_t)(iop_ram[a + 0x200] | (iop_ram[a + 0x201] << 8));
                }
                if (c->mmix & 0x80) ol += (il * c->bvol_l) >> 15;
                if (c->mmix & 0x40) orr += (ir * c->bvol_r) >> 15;
                uint32_t frames_total = c->bt_size / 4u;
                c->bt_pos++;
                if (c->bt_pos == frames_total / 2u) irq |= 1u << ci;
                if (c->bt_pos >= frames_total) {
                    irq |= 1u << ci;
                    c->bt_pos = 0;
                    if (!c->bt_loop) c->bt_active = 0;
                }
            }
            if (ci == 1) {
                if (c->mmix & 0x8) ol += (core_out_l * c->avol_l) >> 15;
                if (c->mmix & 0x4) orr += (core_out_r * c->avol_r) >> 15;
            }
            ol = clamp16(ol);
            orr = clamp16(orr);
            core_out_l = clamp16((ol * c->mvol_l) >> 15);
            core_out_r = clamp16((orr * c->mvol_r) >> 15);
        }
        out[f * 2 + 0] = (int16_t)core_out_l;
        out[f * 2 + 1] = (int16_t)core_out_r;
    }
    return irq;
}

void spu2_debug_dump(void) {
    for (int ci = 0; ci < 2; ci++) {
        Core *c = &g_core[ci];
        int act = 0;
        for (int i = 0; i < 24; i++) act += c->v[i].active;
        printf("[SPU2] core%d mmix=%03X mvol=%d/%d bvol=%d/%d avol=%d/%d vmixl=%06X vmixr=%06X active=%d bt=%d(0x%X,%u)\n",
               ci, c->mmix, c->mvol_l, c->mvol_r, c->bvol_l, c->bvol_r, c->avol_l, c->avol_r,
               c->vmixl, c->vmixr, act, c->bt_active, c->bt_addr, c->bt_size);
        for (int i = 0; i < 24; i++) {
            Voice *v = &c->v[i];
            if (!v->active) continue;
            printf("   v%02d ph=%d env=%04X vol=%d/%d pitch=%04X adsr=%04X/%04X ssa=%05X lsa=%05X cur=%05X\n",
                   i, v->phase, v->env, v->vol_l, v->vol_r, v->pitch, v->adsr1, v->adsr2, v->ssa, v->lsa, v->cur);
        }
    }
}
