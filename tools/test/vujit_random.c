/* Random VU1 microprograms on the interpreter and the JIT (gs/vu1_jit.c in MOH_VU_JIT_CHECK mode):
 * registers, data memory, all flags, PC and XGKICK packets must match after every run.
 *
 *   clang -std=c11 -O2 -Iruntime -Ihle -Igs tools/test/vujit_random.c gs/vu1.c gs/vu1_jit.c -o build/vujit_random.exe
 *   build/vujit_random.exe [programs] [seed]          exit code 1 on any mismatch
 *
 * Programs mix every upper and lower opcode with few registers (to provoke hazards), special float
 * patterns, loops, calls, branches in delay slots and next to E bits, and status flag readers. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "vu1.h"
#include "vu1_int.h"
#include "gs.h"

uint32_t gs_gif_feed_packet(const uint8_t *data, uint32_t qwc) { (void)data; return qwc; }
uint64_t gs_get_kick_count(void) { return 0; }
void vu1_async_sync(void) {}
extern uint64_t vu1_jit_mismatches(void);

static uint64_t g_s;
static uint32_t rnd(void) { g_s ^= g_s << 13; g_s ^= g_s >> 7; g_s ^= g_s << 17; return (uint32_t)(g_s >> 16); }
static uint32_t below(uint32_t n) { return rnd() % n; }

static uint32_t rnd_float(void) {
    static const uint32_t sp[] = { 0, 0x80000000u, 0x3F800000u, 0xBF800000u, 0x7F800000u, 0xFF800000u, 0x7FC00000u, 0xFF812345u, 0x7F7FFFFFu,
                                   0xFF7FFFFFu, 0x007FFFFFu, 0x80000001u, 0x00800000u, 0x7F000000u, 0x4F000000u, 0xCF000000u, 0xFFFFFFFFu };
    switch (below(4)) {
        case 0:  return sp[below(sizeof(sp) / sizeof(sp[0]))];
        case 1:  return rnd() ^ rnd() << 16;
        default: return (rnd() & 0x807FFFFFu) | (100u + below(56)) << 23;
    }
}
static uint32_t g_nvf, g_nvi, g_kind;
static uint32_t rvf(void) { return below(g_nvf); }
static uint32_t rvi(void) { return below(g_nvi); }
static uint32_t rdest(void) { return below(3) ? 15u : below(16); }

static uint32_t rnd_upper(void) {
    uint32_t base = rdest() << 21 | rvf() << 16 | rvf() << 11;
    if (below(3) == 0) return 0x2FFu; /* NOP */
    if (below(4) == 0) { uint32_t op = below(12) == 0 ? below(128) : below(0x2F); return base | 0x3Cu | (op & 3u) | (op >> 2) << 6; }
    return base | rvf() << 6 | (below(40) == 0 ? below(0x3C) : below(0x30));
}
static uint32_t rnd_lower(uint32_t pc) {
    uint32_t dest = rdest() << 21, imm = below(2) ? below(16) : below(2048);
    uint32_t vv = rvf() << 16 | rvf() << 11, fi = rvf() << 16 | rvi() << 11, if_ = rvi() << 16 | rvf() << 11, ii = rvi() << 16 | rvi() << 11;
#define SP2(op) (0x8000003Cu | ((op) & 3u) | ((op) >> 2) << 6)
    switch (below(26)) {
        case 0: case 1: return 0x00u << 25 | dest | fi | imm;
        case 2: case 3: return 0x01u << 25 | dest | if_ | imm;
        case 4: return 0x04u << 25 | dest | ii | imm;
        case 5: return 0x05u << 25 | dest | ii | imm;
        case 6: return (0x08u + below(2)) << 25 | ii | (rnd() & 0x01E007FFu);
        case 7: return 0x80000000u | (below(2) ? 0x30u + below(6) : 0x32u) | ii | rvi() << 6;
        case 8: return SP2(0x30u + below(2)) | dest | vv;
        case 9: return SP2(0x34u + 2u * below(2)) | dest | fi;
        case 10: return SP2(0x35u + 2u * below(2)) | dest | if_;
        case 11: return SP2(0x38u + below(4)) | (rnd() & 0x01E00000u) | vv;
        case 12: return SP2(0x3Cu) | (rnd() & 0x00600000u) | if_;
        case 13: return SP2(0x3Du) | dest | fi;
        case 14: return SP2(0x3Eu + below(2)) | dest | ii;
        case 15: return SP2(0x40u + below(4)) | dest | vv;
        case 16: return SP2(0x64u) | dest | vv;
        case 17: return SP2(0x68u + below(2)) | ii;
        case 18: return below(4) ? SP2(0x30u) | dest | vv : SP2(0x6Cu) | ii;
        case 19: return SP2(0x70u + below(15)) | (rnd() & 0x00600000u) | vv;
        case 20: { static const uint8_t op[] = { 0x10, 0x11, 0x12, 0x13 }; return (uint32_t)op[below(4)] << 25 | (rnd() & 0xFFFFFFu); }
        case 21: case 22: { static const uint8_t op[] = { 0x18, 0x1A, 0x1B, 0x1C }; return (uint32_t)op[below(4)] << 25 | ii; }
        case 23: if (g_kind != 0) return SP2(0x7Bu); return (0x14u + below(4)) << 25 | (rnd() & 0x003FFFFFu) | ii;
        default: break;
    }
    /* branches: mostly short and forward */
    static const uint8_t br[] = { 0x20, 0x21, 0x28, 0x29, 0x2C, 0x2D, 0x2E, 0x2F, 0x28, 0x29, 0x2C, 0x2D, 0x2E, 0x2F, 0x24, 0x25 };
    uint32_t op = br[below(below(4) ? 14 : 16)];
    int32_t off = below(20) == 0 && op >= 0x28 ? -(int32_t)below(24) : (int32_t)below(20);
    (void)pc;
    return op << 25 | ii | ((uint32_t)off & 0x7FFu);
}

int main(int argc, char **argv) {
    long n = argc > 1 ? atol(argv[1]) : 2000;
    g_s = argc > 2 ? strtoull(argv[2], NULL, 0) * 0x9E3779B97F4A7C15ull + 1 : 88172645463325252ull;
    _putenv("MOH_VU_JIT_CHECK=1");
    _putenv("MOH_VU_JIT=1");
    vu1_init();
    static uint32_t code[4096];
    uint64_t seen = 0;
    for (long k = 0; k < n; k++) {
        g_nvf = below(2) ? 5 : 32;
        g_nvi = below(2) ? 4 : 16;
        g_kind = below(8);                        /* 0: with status flag instructions */
        uint32_t ebit = 10u + below(60);
        for (uint32_t i = 0; i < 2048u; i++) {
            uint32_t up = rnd_upper(), lo = below(4) ? rnd_lower(i) : 0x8000033Cu;
            if (below(20) == 0) { up |= 0x80000000u; lo = rnd_float(); }
            int is_br = !(up >> 31) && lo >> 25 >= 0x20 && lo >> 25 <= 0x2F;
            /* branch in a delay slot or next to an E bit: rare, they leave the JIT */
            uint32_t pl = i ? code[2 * i - 2] : 0, pu = i ? code[2 * i - 1] : 0;
            int prev = !(pu >> 31) && pl >> 25 >= 0x20 && pl >> 25 <= 0x2F;
            if (is_br && (prev || (pu >> 30 & 1u)) && below(60)) { lo = 0x8000033Cu; is_br = 0; }
            if (below(ebit) == 0 && ((!is_br && !prev) || below(60) == 0)) up |= 0x40000000u;
            code[2 * i] = lo; code[2 * i + 1] = up;
        }
        vu1_write_code(0, (const uint8_t *)code, sizeof(code));
        for (int run = 0; run < 6; run++) {
            if (below(2)) for (int i = 0; i < 1024; i++) for (int l = 0; l < 4; l++) g_vu1.mem[i].u[l] = below(8) ? rnd_float() : (0x8000u | below(8));
            if (below(2)) for (int i = 1; i < 32; i++) for (int l = 0; l < 4; l++) g_vu1.vf[i].u[l] = rnd_float();
            if (below(2)) for (int i = 1; i < 16; i++) g_vu1.vi[i] = (uint16_t)(below(3) ? below(64) : rnd());
            g_vu1.top = below(1024); g_vu1.itop = below(1024);
            vu1_run(below(2048), below(3) == 0);
            if (vu1_jit_mismatches() != seen) {
                seen = vu1_jit_mismatches();
                printf("program %ld run %d (kind %u)\n", k, run, g_kind);
                if (seen > 20) goto done;
            }
        }
    }
done:
    vu1_jit_print_stats();
    printf("%s: %llu mismatches\n", seen ? "FAIL" : "PASS", (unsigned long long)seen);
    return seen != 0;
}
