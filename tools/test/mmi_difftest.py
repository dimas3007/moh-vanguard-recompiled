"""Differential test: every inline MMI form emitted by tools/recomp.py against ee_exec_mmi.

Usage: python -P tools/test/mmi_difftest.py [workdir]   Needs clang. Exit code 0 = all equal.
"""
import os
import random
import subprocess
import sys
import tempfile

sys.dont_write_bytecode = True
ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
sys.path = [p for p in sys.path if os.path.abspath(p or ".") != os.path.dirname(os.path.abspath(__file__))]
sys.path.insert(0, os.path.join(ROOT, "tools"))
import build  # noqa: E402
import recomp  # noqa: E402

rnd = random.Random(1)
work = sys.argv[1] if len(sys.argv) > 1 else tempfile.mkdtemp()
os.makedirs(work, exist_ok=True)
ops = [(fn, sa) for fn, sa in recomp.MMI_INLINE] + [(fn, sa) for fn in recomp.MMI_SHIFTS for sa in range(32)] + [(0x18, 0)]
cases = []
for fn, sa in ops:
    for rd, rs, rt in ((3, 1, 2), (1, 1, 2), (2, 1, 2), (1, 1, 1), (3, 0, 2), (3, 1, 0), (0, 1, 2)):
        cases.append(0x70000000 | rs << 21 | rt << 16 | rd << 11 | sa << 6 | fn)
src = ['#include <stdio.h>\n#include "ee_ctx.h"\n#include "ee_mmi_inline.h"\ntypedef void (*F)(EEContext *);\n']
for i, w in enumerate(cases):
    text = recomp.translate_nonbranch(w, 0x1000)
    if "ee_exec_mmi" in text:
        sys.exit("0x%08X is not inlined" % w)
    src.append("static void f%d(EEContext *ctx) { EEU128 *r = ctx->r; (void)r; %s }\n" % (i, text))
src.append("static const struct { uint32_t w; F f; } T[] = {%s};\n" % ",".join("{0x%08Xu,f%d}" % (w, i) for i, w in enumerate(cases)))
src.append("""
static uint64_t seed = 88172645463325252ull;
static uint32_t rn(void) { seed ^= seed << 13; seed ^= seed >> 7; seed ^= seed << 17; return (uint32_t)(seed >> 16); }
static uint32_t val(void) {
    static const uint32_t e[] = { 0, 1, 0xFFFFFFFFu, 0x80000000u, 0x7FFFFFFFu, 0x80008000u, 0x7FFF7FFFu, 0x80808080u, 0x7F7F7F7Fu, 0x00FF00FFu };
    return (rn() & 1) ? rn() : e[rn() % 10];
}
int main(void) {
    static EEContext a, b;
    int bad = 0;
    for (size_t i = 0; i < sizeof(T) / sizeof(T[0]); i++)
        for (int n = 0; n < 4000; n++) {
            for (int k = 1; k < 4; k++) for (int j = 0; j < 4; j++) a.r[k].u32[j] = val();
            a.sa = rn(); a.lo1 = rn(); a.hi1 = rn();
            b = a;
            T[i].f(&a);
            ee_exec_mmi(&b, 0, T[i].w);
            if (memcmp(&a, &b, sizeof(a))) { if (bad++ < 20) printf("DIFF %08X\\n", T[i].w); break; }
        }
    printf("%d encodings, %d differ\\n", (int)(sizeof(T) / sizeof(T[0])), bad);
    return bad != 0;
}
""")
c, exe = os.path.join(work, "mmi_difftest.c"), os.path.join(work, "mmi_difftest.exe")
open(c, "w").write("".join(src))
inc = "-I" + os.path.join(ROOT, "runtime")
subprocess.run([build.find_clang(), "-O2", "-std=c11", inc, c, os.path.join(ROOT, "runtime", "ee_mmi.c"), "-o", exe], check=True)
sys.exit(subprocess.run([exe]).returncode)
