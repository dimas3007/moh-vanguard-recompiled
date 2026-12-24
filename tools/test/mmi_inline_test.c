/* ee_mmi (runtime/ee_mmi_inline.h) against ee_exec_mmi (runtime/ee_mmi.c) for every MMI encoding, with
 * random and edge-case operands and aliased registers.
 *   clang -O2 -Iruntime tools/test/mmi_inline_test.c runtime/ee_mmi.c -o build/mmi_test.exe */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "ee_mmi_inline.h"
static uint32_t x = 12345;
static uint32_t rnd(void) { x ^= x << 13; x ^= x >> 17; x ^= x << 5; return x; }
static uint32_t val(void) {
    static const uint32_t e[] = { 0, 1, 0xFFFFFFFFu, 0x80000000u, 0x7FFFFFFFu, 0x80008000u, 0x7FFF7FFFu, 0x8000u, 0xFF80FF80u };
    return rnd() % 3 ? rnd() : e[rnd() % (sizeof e / sizeof e[0])];
}
int main(void) {
    static EEContext a, b;
    static const uint32_t regs[][3] = { { 4, 5, 6 }, { 4, 4, 4 }, { 4, 5, 4 }, { 4, 5, 5 }, { 0, 5, 6 }, { 4, 0, 6 }, { 4, 5, 0 } };
    unsigned long long n = 0;
    freopen("NUL", "w", stderr); /* unknown encodings are reported there */
    for (int round = 0; round < 400; round++)
        for (uint32_t fn = 0; fn < 64; fn++)
            for (uint32_t sa = 0; sa < 32; sa++)
                for (size_t k = 0; k < sizeof regs / sizeof regs[0]; k++) {
                    for (int i = 4; i < 7; i++) for (int j = 0; j < 2; j++) a.r[i].u64[j] = ((uint64_t)val() << 32) | val();
                    a.hi = ((uint64_t)val() << 32) | val(); a.lo = ((uint64_t)val() << 32) | val();
                    a.hi1 = ((uint64_t)val() << 32) | val(); a.lo1 = ((uint64_t)val() << 32) | val();
                    a.sa = rnd() & 15u;
                    memcpy(&b, &a, sizeof a);
                    uint32_t w = 0x70000000u | regs[k][0] << 21 | regs[k][1] << 16 | regs[k][2] << 11 | sa << 6 | fn;
                    ee_exec_mmi(&a, 0, w);
                    ee_mmi(&b, 0, w);
                    n++;
                    if (memcmp(&a, &b, sizeof a)) { printf("FAIL word %08X (fn %02X sa %02X)\n", w, fn, sa); return 1; }
                }
    printf("PASS: %llu cases\n", n);
    return 0;
}
