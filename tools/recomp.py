"""MIPS R5900 -> C11 static recompiler for MOH5RDVD.ELF.

Reads build/extracted/MOH5RDVD.ELF and build/analysis/functions.json, emits C files in
build/generated/ plus an indirect-call dispatch table (recomp_table.c).

How a guest function becomes a C function
-----------------------------------------
- Its body is every instruction reachable from its entry (branches, fallthrough, jump tables). It
  ends at `jr $ra` and at any other real entry (a jal target or an address that is stored or loaded
  somewhere), which it then calls. Guessed boundaries of the analysis that code runs through do
  not cut a function.
- Guest registers are C locals. EEContext only carries them between functions, and a whole-program
  data-flow analysis (class Program) decides what must be there:
    IN(f)    registers f reads before it writes them     -> the caller stores them before the call
    CLOB(f)  registers whose EEContext value f changes   -> the caller reloads them if it needs them
    MUST(f)  registers f always writes                   -> dead in the caller before the call
    OUT(f)   registers some caller may read afterwards   -> f stores those of CLOB(f) on return
- Callee-saved registers ($s0-$s7, $fp, $f20-$f31) that a function saves on its stack and restores
  on every exit become plain locals: the save and the restore disappear, and callers keep their own
  copy across the call. The host compiler then saves host registers instead, only as needed.
- $sp, $gp and $ra also live in EEContext: interrupt handlers run on the guest stack of the
  thread they interrupt (between two statements, at MOH_IRQ_POLL or in an I/O access). They save
  and restore EEContext, and no other local matters to them.
- `ctx` mode (functions that call setjmp, or everything with MOH_RECOMP_MODE=ctx) keeps every
  register in EEContext. Use it to tell a recompiler bug from another bug: the two modes can be mixed.
"""
import json
import os
import re
import struct
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
ELF_PATH = os.path.join(ROOT, "build", "extracted", "MOH5RDVD.ELF")
ANALYSIS_PATH = os.path.join(ROOT, "build", "analysis", "functions.json")
OUT_DIR = os.path.join(ROOT, "build", "generated")

CHUNK_SIZE = 400

# Sony SDK / low-level functions replaced by native HLE implementations (in hle/)
HLE_OVERRIDES = {
    0x004A0208: "hle_InitSys",
    # libkernel wrappers that hand the interrupted thread itself to a helper thread, which
    # _InitSys creates (InitThread, 0x0049BE40). That thread does not exist here, and without it
    # the wrappers drop the request.
    0x0049BF18: "hle_iWakeupThread",
    0x0049BFB0: "hle_iRotateThreadReadyQueue",
    0x0049D548: "hle_sceSifSendCmd",
    0x0049D348: "hle_sceSifAddCmdHandler",
    0x0049D7C0: "hle_sceSifInitRpc",
    0x0049DE00: "hle_sceSifBindRpc",
    0x0049DFD0: "hle_sceSifCallRpc",
    0x0049E1C8: "hle_sceSifCheckStatRpc",
    0x0036E110: "hle_snd_dma_enqueue",
    0x0036E3E8: "hle_snd_dma_complete",
    # Debug printf, an empty stub in the retail build (about 1,000 call sites still pass their
    # messages). MOH_GAME_LOG=1 prints them.
    0x00412330: "hle_debug_printf",
    # Returns the frame number (hle/kernel.c): AI characters take turns by it.
    0x00279AA8: "hle_frame_number",
    # libc longjmp: restores the guest registers saved by setjmp, then jumps back to the host
    # frame of the setjmp call site (see SETJMP_FUNCS and hle/kernel.c hle_longjmp).
    0x00472AAC: "hle_longjmp",
    # Makes a display current; hle/widescreen.c sets the 2D scale for the picture's shape.
    0x0012E618: "hle_ws_set_display",
}

# Host calls made on entry to a guest function, which then runs unchanged.
ENTRY_HOOKS = {
    # Player movement through the world for one frame (hle/kernel.c).
    0x001E7328: "hle_player_jump",
    # Frame limiter: the fps setting (hle/kernel.c).
    0x0012EC68: "hle_frame_limiter",
    0x003250D0: "hle_buffer_swap",
    # A weapon starts its fire animation, from the hip or aimed (hle/kernel.c).
    0x002EA6D0: "hle_shot",
    0x002EA7C0: "hle_shot",
    # Test aid MOH_SHOT_LOG: the kick of a shot is set, a bullet starts (hle/kernel.c).
    0x001DDB10: "hle_log_kick",
    0x001A5410: "hle_log_ray",
    # A timer starts: some counted on frames of 1/30 s (hle/kernel.c).
    0x002CC270: "hle_start_timer",
    # Per-frame input update of a local player: runs in gameplay only, not in menus or pause.
    # The host uses it to capture the mouse and to hand over one frame of mouse motion.
    0x001EE670: "hle_player_input_tick",
    # View angle integrators of the player: the mouse is added here.
    0x001DBB58: "hle_look_yaw",
    0x001DBEB0: "hle_look_pitch",
    # Menu input poll (front end, pause menu, dialogues).
    0x002AB4E8: "hle_menu_input_tick",
    0x002A83B0: "hle_pause_menu",     # first page of the pause menu
    0x002ACCD8: "hle_menu_mouse_tick", # the Flash menus take the pad buttons (hle/menu_mouse.c)
    # Movie skip poll.
    0x0027A358: "hle_movie_input_tick",
    # End of the per-frame input update: keyboard actions go into the game's action table.
    0x0020FB98: "hle_input_update",
    # Parachute update: the mouse is added to its look input.
    0x001E94B8: "hle_chute_update",
    # Player movement from the left stick: walking while aiming.
    0x001DB5F0: "hle_player_move",
    # Text with button pictures: key names instead.
    0x00293B70: "hle_prompt_text",
    # Widescreen (hle/widescreen.c): camera field of view.
    0x00130880: "hle_ws_fov",
    0x00130580: "hle_ws_perspective",
    0x002B2F68: "hle_ws_menu_view",
    0x00291D20: "hle_ws_hud_layout",
    0x002B0F28: "hle_ws_menu_matrix",
    0x002B4600: "hle_menu_text", # and key names (hle/menu_keys.c)
    0x00317780: "hle_ws_movie_text",
    0x0013AA90: "hle_ws_poly",
}

# Host calls made before the instruction at an address inside a function (not in a delay slot):
# (hook, registers it reads, registers it may write). Guest registers live in C locals, so only the
# registers named here are in EEContext during the call; the written ones are loaded back after it.
MID_HOOKS = {
    # 2D element layout: position from the screen anchor known, offset not yet added.
    0x00291FD8: ("hle_ws_hud_anchor", "r16", ""),
    # Scripted on-screen text: absolute X just multiplied by the 2D scale.
    0x002505D8: ("hle_ws_script_text", "r18", ""),
    0x002506BC: ("hle_ws_script_text", "r18", ""),
    # Flash text: baseline offset, measured width.
    0x002B4494: ("hle_ws_menu_text_base", "f3", "f2"),
    0x002B454C: ("hle_ws_menu_text_width", "", "f0"),
    # Clock of the Flash menus: milliseconds of this frame just computed (hle/kernel.c).
    0x002AC870: ("hle_menu_clock", "f20", "r17"),
    # Spread of the player's weapon (0x001E4BE0): turn rate of the view; growth by a shot, by a hit taken.
    0x001E4D60: ("hle_spread_turn", "r17 f2", "f2"),
    0x001E4F68: ("hle_spread_push", "r17 f0", "f0"),
    0x001E4F7C: ("hle_spread_push", "r17 f0", "f0"),
    # A script turns the player's view towards something: part of the way per frame, yaw and pitch.
    0x001F95FC: ("hle_look_at_yaw", "f12", "f12"),
    0x001F9670: ("hle_look_at_pitch", "f0", "f0"),
    # Movie start: scale and offset of the picture known. $s4 = 1 for the menu's backdrop; $f6 x $f5 = its size.
    0x002C054C: ("hle_ws_movie_place", "r20 f5 f6", "f21 f22 f23 f24"),
    # Cinematic bars: height in $s0.
    0x002A5DC8: ("hle_ws_letterbox", "", "r16"),
    # Sniper scope: texture coordinates of the scope picture.
    0x0015B0DC: ("hle_ws_scope", "", "f16 f18"),
    0x0028DC80: ("hle_ws_scope_frame", "r5 r18", ""),
    # Loading screen: before the picture tiles, the emblem and the progress bar are drawn.
    0x002BF290: ("hle_ws_load_picture", "r5", ""),
    0x002BF6D4: ("hle_ws_load_emblem", "r5", ""),
    0x002BF87C: ("hle_ws_load_bar", "r5", ""),
}

# Like ENTRY_HOOKS, but the hook returns an int: nonzero = return to the caller without running the
# function ($v0 set by the hook).
SKIP_HOOKS = {
    # A soldier wants to say something; many callers ask on every frame (hle/kernel.c).
    0x00231770: "hle_voice_request",
    # Flash menus: draw one shape. Button pictures become key names (hle/menu_keys.c).
    0x002B1870: "hle_menu_shape",
    # The trigger is held during a shot: next shot, from the hip or aimed (hle/kernel.c).
    0x002E8C98: "hle_repeat_fire",
    0x002E8D78: "hle_repeat_fire",
    0x002EA298: "hle_may_fire",
    # A weapon fires a round (hle/kernel.c).
    0x0019FF28: "hle_fire_round",
    # Factor on the spread in the player's boost state, once per frame.
    0x001F6598: "hle_boost_spread",
}

# libc setjmp. A recompiled function cannot resume in the middle of its C body after the guest
# longjmp, so every `jal setjmp` site also takes a host setjmp in that C frame and
# registers it for the guest jmp_buf address. Lua's luaD_rawrunprotected (0x004173F8) relies on
# this: without it a Lua error "returns" from longjmp and luaD_throw calls a NULL panic handler.
SETJMP_FUNCS = {0x00472A44}

# Functions that never return: longjmp, and exit. Those that always end in one of them (assert)
# are found by find_noreturn(). What follows such a call is unrelated code.
NORETURN_FUNCS = {0x0010A200, 0x00472AAC}

# Branches back to the start of a loop that only waits for an interrupt or the GS, in shapes
# is_spin() does not see (both loops of the buffer swap call an optional idle function).
WAIT_EDGES = {0x00325528, 0x0032552C, 0x00325578, 0x0032557C}

# Debug: MOH_RECOMP_TRACE="0x0036CD04,0x0036CD50" prints registers when those instructions run.
TRACE_ADDRS = {int(a, 16) for a in os.environ.get("MOH_RECOMP_TRACE", "").split(",") if a.strip()}
# MOH_RECOMP_COUNT="0x004760B8,...": count the calls of these functions per return address; the script
# command `calls <file>` writes the counts.
COUNT_FUNCS = {int(a, 16) for a in os.environ.get("MOH_RECOMP_COUNT", "").split(",") if a.strip()}
ALL_CTX_MODE = os.environ.get("MOH_RECOMP_MODE", "") == "ctx"
# MOH_RECOMP_CTX="0x001EE670,...": these functions in ctx mode.
CTX_FUNCS = {int(a, 16) for a in os.environ.get("MOH_RECOMP_CTX", "").split(",") if a.strip()}


def s16(x):
    return x - 0x10000 if (x & 0x8000) else x


# MMI operations with an inline SSE2 form (runtime/ee_mmi_inline.h): (function, sa) -> expression
# of S (rs) and T (rt). Everything else calls the interpreter in runtime/ee_mmi.c.
MMI_INLINE = {
    (0x08, 0x00): "_mm_add_epi32(S, T)",           # paddw
    (0x08, 0x01): "_mm_sub_epi32(S, T)",           # psubw
    (0x08, 0x02): "_mm_cmpgt_epi32(S, T)",         # pcgtw
    (0x08, 0x03): "mmi_pmaxw(S, T)",               # pmaxw
    (0x08, 0x04): "_mm_add_epi16(S, T)",           # paddh
    (0x08, 0x05): "_mm_sub_epi16(S, T)",           # psubh
    (0x08, 0x06): "_mm_cmpgt_epi16(S, T)",         # pcgth
    (0x08, 0x07): "_mm_max_epi16(S, T)",           # pmaxh
    (0x08, 0x08): "_mm_add_epi8(S, T)",            # paddb
    (0x08, 0x09): "_mm_sub_epi8(S, T)",            # psubb
    (0x08, 0x0A): "_mm_cmpgt_epi8(S, T)",          # pcgtb
    (0x08, 0x12): "_mm_unpacklo_epi32(T, S)",      # pextlw
    (0x08, 0x13): "mmi_ppacw(S, T)",               # ppacw
    (0x08, 0x14): "_mm_adds_epi16(S, T)",          # paddsh
    (0x08, 0x15): "_mm_subs_epi16(S, T)",          # psubsh
    (0x08, 0x16): "_mm_unpacklo_epi16(T, S)",      # pextlh
    (0x08, 0x17): "mmi_ppach(S, T)",               # ppach
    (0x08, 0x18): "_mm_adds_epi8(S, T)",           # paddsb
    (0x08, 0x19): "_mm_subs_epi8(S, T)",           # psubsb
    (0x08, 0x1A): "_mm_unpacklo_epi8(T, S)",       # pextlb
    (0x08, 0x1B): "mmi_ppacb(S, T)",               # ppacb
    (0x28, 0x02): "_mm_cmpeq_epi32(S, T)",         # pceqw
    (0x28, 0x03): "mmi_pminw(S, T)",               # pminw
    (0x28, 0x06): "_mm_cmpeq_epi16(S, T)",         # pceqh
    (0x28, 0x07): "_mm_min_epi16(S, T)",           # pminh
    (0x28, 0x0A): "_mm_cmpeq_epi8(S, T)",          # pceqb
    (0x28, 0x10): "mmi_padduw(S, T)",              # padduw
    (0x28, 0x12): "_mm_unpackhi_epi32(T, S)",      # pextuw
    (0x28, 0x14): "_mm_adds_epu16(S, T)",          # padduh
    (0x28, 0x15): "_mm_subs_epu16(S, T)",          # psubuh
    (0x28, 0x16): "_mm_unpackhi_epi16(T, S)",      # pextuh
    (0x28, 0x18): "_mm_adds_epu8(S, T)",           # paddub
    (0x28, 0x19): "_mm_subs_epu8(S, T)",           # psubub
    (0x28, 0x1A): "_mm_unpackhi_epi8(T, S)",       # pextub
    (0x28, 0x1B): "mmi_qfsrv(ctx, S, T)",          # qfsrv
    (0x09, 0x0E): "_mm_unpacklo_epi64(T, S)",      # pcpyld
    (0x09, 0x12): "_mm_and_si128(S, T)",           # pand
    (0x09, 0x13): "_mm_xor_si128(S, T)",           # pxor
    (0x09, 0x1A): "MMI_SHUFH(T, 0xC6)",            # pexeh
    (0x09, 0x1B): "MMI_SHUFH(T, 0x1B)",            # prevh
    (0x09, 0x1E): "_mm_shuffle_epi32(T, 0xC6)",    # pexew
    (0x09, 0x1F): "_mm_shuffle_epi32(T, 0xC9)",    # prot3w
    (0x29, 0x0E): "_mm_unpackhi_epi64(S, T)",      # pcpyud
    (0x29, 0x12): "_mm_or_si128(S, T)",            # por
    (0x29, 0x13): "mmi_not(_mm_or_si128(S, T))",   # pnor
    (0x29, 0x1A): "MMI_SHUFH(T, 0xD8)",            # pexch
    (0x29, 0x1B): "MMI_SHUFH(T, 0x00)",            # pcpyh
    (0x29, 0x1E): "_mm_shuffle_epi32(T, 0xD8)",    # pexcw
}
MMI_SHIFTS = {  # function -> intrinsic, shift amount mask
    0x34: ("_mm_slli_epi16", 15), 0x36: ("_mm_srli_epi16", 15), 0x37: ("_mm_srai_epi16", 15),
    0x3C: ("_mm_slli_epi32", 31), 0x3E: ("_mm_srli_epi32", 31), 0x3F: ("_mm_srai_epi32", 31),
}

# ---------------------------------------------------------------------------------------------
# Register sets: Python ints used as bit masks.
# ---------------------------------------------------------------------------------------------
GPR, GPH, FPR = 0, 32, 64              # GPR bits 63..0, GPR bits 127..64, FPR
HI, LO, HI1, LO1, SA, FCC, FACC = 96, 97, 98, 99, 100, 101, 102
VF, VACC, VQ, VMAC, VI = 104, 136, 137, 138, 140
NREG = 156


def bit(*rs):
    m = 0
    for r in rs:
        m |= 1 << r
    return m


def bits(m):
    while m:
        b = m & -m
        yield b.bit_length() - 1
        m ^= b


def rng(a, b):
    return ((1 << (b - a)) - 1) << a


def gprs(*ns):
    return bit(*ns) | bit(*[n + GPH for n in ns])


ALL = rng(0, NREG)
UNTRACKED = gprs(0, 28, 31) | bit(29 + GPH, VF, VI)  # constants, or read and written in ctx
ARG_GPR = list(range(4, 12))
SAVED_GPR = list(range(16, 24)) + [30]
CALLER_GPR = list(range(1, 16)) + [24, 25, 26, 27]
ARGS = gprs(*ARG_GPR) | rng(FPR + 12, FPR + 20) | bit(29)
SAVED = gprs(*SAVED_GPR) | rng(FPR + 20, FPR + 32)
CALLER = gprs(*CALLER_GPR) | rng(FPR, FPR + 20) | rng(HI, NREG)
RESULTS = gprs(2, 3) | rng(FPR, FPR + 4)


def hook_regs(names_):
    """Mask of the registers in a MID_HOOKS string: "r16 f21"."""
    return bit(*[int(n[1:]) + (FPR if n[0] == "f" else GPR) for n in names_.split()])


CANDIDATES = [(n, 0) for n in SAVED_GPR + [31]] + [(n, 1) for n in range(20, 32)]


# ---------------------------------------------------------------------------------------------
# Operand rendering. In local mode registers are C variables, in ctx mode EEContext fields.
# ---------------------------------------------------------------------------------------------
CTX_FIELD = {HI: "hi", LO: "lo", HI1: "hi1", LO1: "lo1", SA: "sa", VQ: "vq", VMAC: "vu0_mac"}
CTYPE = {SA: "uint32_t", FCC: "int", FACC: "float", VACC: "__m128", VQ: "float", VMAC: "uint32_t"}
LNAME = {HI: "hi", LO: "lo", HI1: "hi1", LO1: "lo1", SA: "sa", FCC: "fcc", FACC: "facc", VACC: "acc", VQ: "vq", VMAC: "mac"}


def ctype(r):
    if r < FPR or HI <= r <= LO1:
        return "uint64_t"
    if r < HI:
        return "float"
    if VF <= r < VACC:
        return "__m128"
    if r >= VI:
        return "uint32_t"
    return CTYPE[r]


def lname(r):
    if r < GPH:
        return f"r{r}"
    if r < FPR:
        return f"h{r - GPH}"
    if r < HI:
        return f"f{r - FPR}"
    if VF <= r < VACC:
        return f"v{r - VF}"
    if r >= VI:
        return f"vi{r - VI}"
    return LNAME[r]


def ctx_get(r):
    """C expression that loads register r from EEContext."""
    if r < GPH:
        return f"ctx->r[{r}].u64[0]"
    if r < FPR:
        return f"ctx->r[{r - GPH}].u64[1]"
    if r < HI:
        return f"ctx->f[{r - FPR}].f"
    if r == FCC:
        return "(int)((ctx->fcr31 >> 23) & 1u)"
    if r == FACC:
        return "ctx->facc"
    if r == VACC:
        return "_mm_loadu_ps(ctx->vacc.f32)"
    if VF <= r < VACC:
        return f"_mm_loadu_ps(ctx->vf[{r - VF}].f32)"
    if r >= VI:
        return f"ctx->vi[{r - VI}]"
    return f"ctx->{CTX_FIELD[r]}"


def ctx_set(r, e):
    if r == FCC:
        return f"ctx->fcr31 = (ctx->fcr31 & ~0x00800000u) | ((uint32_t)({e}) << 23);"
    if r == VACC:
        return f"_mm_storeu_ps(ctx->vacc.f32, {e});"
    if VF <= r < VACC:
        return f"_mm_storeu_ps(ctx->vf[{r - VF}].f32, {e});"
    return f"{ctx_get(r)} = {e};"


class Regs:
    def __init__(self, ctx_mode):
        self.ctx_mode = ctx_mode

    def get(self, r):
        return ctx_get(r) if self.ctx_mode else lname(r)

    def set(self, r, e):
        if self.ctx_mode:
            return ctx_set(r, e)
        return f"{lname(r)} = {e};"

    # GPR
    def g(self, n):
        if n == 0:
            return "(uint64_t)0"
        if n in (28, 31):
            return ctx_get(n)
        return self.get(n)

    def g32(self, n):
        return "0u" if n == 0 else f"(uint32_t){self.g(n)}"

    def s32(self, n):
        return "0" if n == 0 else f"(int32_t){self.g(n)}"

    def s64(self, n):
        return "(int64_t)0" if n == 0 else f"(int64_t){self.g(n)}"

    def gh(self, n):
        if n == 0:
            return "(uint64_t)0"
        if n in (28, 29, 31):
            return ctx_get(GPH + n)
        return self.get(GPH + n)

    def q(self, n):  # 128 bits as __m128i
        if n == 0:
            return "_mm_setzero_si128()"
        if self.ctx_mode:
            return f"mmi_ld(ctx, {n})"
        return f"RC_G2I({self.g(n)}, {self.gh(n)})"

    def sg(self, n, e):
        """GPR n = 64-bit expression e."""
        if n == 0:
            return f"(void)({e});"
        if n == 29 and not self.ctx_mode:
            return f"{{ r29 = {e}; ctx->r[29].u64[0] = r29; }}"
        if n in (28, 31):
            return ctx_set(n, e)
        return self.set(n, e)

    def sg32(self, n, e):
        """GPR n = sign-extended 32-bit expression e."""
        return self.sg(n, f"(uint64_t)(int64_t)(int32_t)({e})")

    def sgh(self, n, e):
        if n == 0:
            return f"(void)({e});"
        if n in (28, 29, 31):
            return ctx_set(GPH + n, e)
        return self.set(GPH + n, e)

    def sq(self, n, e):
        if n == 0:
            return "/* write to $zero */"
        if self.ctx_mode:
            return f"mmi_st(ctx, {n}, {e});"
        if n in (28, 29, 31):
            return f"{{ uint64_t _x, _y; RC_I2G(_x, _y, {e}); {self.sg(n, '_x')} {self.sgh(n, '_y')} }}"
        return f"RC_I2G({self.g(n)}, {self.gh(n)}, {e});"

    def f(self, n):
        return self.get(FPR + n)

    def sf(self, n, e):
        return self.set(FPR + n, e)

    def v(self, n):
        return "rc_vf0()" if n == 0 else self.get(VF + n)

    def sv(self, n, e, dest=15):
        if n == 0 or dest == 0:
            return f"(void)({e});"
        return self.set(VF + n, e if dest == 15 else f"RC_MERGE({self.v(n)}, {e}, {dest})")

    def vi(self, n):
        return "0u" if n == 0 else self.get(VI + n)

    def svi(self, n, e):
        return f"(void)({e});" if n == 0 else self.set(VI + n, f"({e}) & 0xFFFFu")


LOCAL, CTX = Regs(False), Regs(True)

# ---------------------------------------------------------------------------------------------
# Instruction decoding: registers read and written
# ---------------------------------------------------------------------------------------------
_ALU3 = {0x20, 0x21, 0x22, 0x23, 0x24, 0x25, 0x26, 0x27, 0x2A, 0x2B, 0x2C, 0x2D, 0x2E, 0x2F}
_LOADS = {0x20, 0x21, 0x23, 0x24, 0x25, 0x27, 0x37}
_STORES = {0x28, 0x29, 0x2B, 0x3F}
_VOPS = rng(VF, VF + 32) | rng(VI, VI + 16) | bit(VACC, VQ, VMAC)


def fields(w):
    return (w >> 26) & 63, (w >> 21) & 31, (w >> 16) & 31, (w >> 11) & 31, (w >> 6) & 31, w & 63


def cop2_arith(op, special2):
    """True for the FMAC / MAX / MINI forms handled by vuf_kind."""
    return op < 0x30 and not (special2 and (0x10 <= op < 0x18 or op in (0x1D, 0x1F, 0x2B, 0x2F)))


def vuf_kind(n):
    if n < 0x1C:
        return ("ADD", "SUB", "MADD", "MSUB", "MAX", "MINI", "MUL")[n >> 2]
    return {0x20: "ADD", 0x22: "ADD", 0x28: "ADD", 0x24: "SUB", 0x26: "SUB", 0x2C: "SUB", 0x21: "MADD", 0x23: "MADD",
            0x29: "MADD", 0x25: "MSUB", 0x27: "MSUB", 0x2D: "MSUB", 0x1D: "MAX", 0x2B: "MAX", 0x1F: "MINI", 0x2F: "MINI",
            0x1C: "MUL", 0x1E: "MUL", 0x2A: "MUL", 0x2E: "OPM"}[n]


def vuf_src(n):
    if n < 0x1C:
        return "BC"
    if n >= 0x28:
        return "FT"
    return "Q" if n in (0x1C, 0x20, 0x21, 0x24, 0x25) else "I"


def cop2_op(w):
    fn = w & 63
    s2 = fn >= 0x3C
    return (((w >> 6) & 31) << 2 | (fn & 3)) if s2 else fn, s2



def _decode(w):
    """(uses, defs, flags). flags: 'x' = runs on EEContext (helper call), 's' = store,
    'l' = load, 'n' = other side effect."""
    op, rs, rt, rd, sa, fn = fields(w)
    G, H, F = (lambda n: 1 << n), (lambda n: 1 << (GPH + n)), (lambda n: 1 << (FPR + n))
    if w == 0:
        return 0, 0, ""
    if op == 0:
        if fn in (0x00, 0x02, 0x03, 0x38, 0x3A, 0x3B, 0x3C, 0x3E, 0x3F):
            return G(rt), G(rd), ""
        if fn in (0x04, 0x06, 0x07, 0x14, 0x16, 0x17) or fn in _ALU3:
            return G(rs) | G(rt), G(rd), ""
        if fn in (0x0A, 0x0B):
            return G(rs) | G(rt) | G(rd), G(rd), ""
        if fn == 0x0C:
            return bit(2, *range(3, 12)) | G(29), G(2), "x"
        if fn == 0x0D:
            return 0, 0, "n"
        if fn == 0x0F:
            return 0, 0, ""
        if fn in (0x10, 0x12):
            return bit(HI if fn == 0x10 else LO), G(rd), ""
        if fn in (0x11, 0x13):
            return G(rs), bit(HI if fn == 0x11 else LO), ""
        if fn in (0x18, 0x19):
            return G(rs) | G(rt), bit(HI, LO) | G(rd), ""
        if fn in (0x1A, 0x1B):
            return G(rs) | G(rt), bit(HI, LO), ""
        if fn == 0x28:
            return bit(SA), G(rd), ""
        if fn == 0x29:
            return G(rs), bit(SA), ""
        return 0, 0, "n"
    if op == 1:
        return (G(rs), bit(SA), "") if rt in (0x18, 0x19) else (0, 0, "n")
    if op in (0x08, 0x09, 0x0A, 0x0B, 0x0C, 0x0D, 0x0E, 0x18, 0x19):
        return G(rs), G(rt), ""
    if op == 0x0F:
        return 0, G(rt), ""
    if op == 0x10:
        if rs == 0:
            return 0, G(rt), "x" if rd in (9, 12) else ""
        if rs == 4:
            return G(rt), 0, "x"
        return 0, 0, "n"
    if op == 0x11:
        if rs in (0, 2):
            return F(rd) if rs == 0 else bit(FCC), G(rt), ""
        if rs in (4, 6):
            return G(rt), F(rd) if rs == 4 else bit(FCC), ""
        if rs == 0x14 and fn == 0x20:
            return F(rd), F(sa), ""
        if rs == 0x10:
            fs, ft, fd, A = F(rd), F(rt), F(sa), bit(FACC)
            if fn in (0, 1, 2, 3, 0x16, 0x28, 0x29):
                return fs | ft, fd, ""
            if fn in (5, 6, 7, 0x24):
                return fs, fd, ""
            if fn == 4:
                return ft, fd, ""
            if fn in (0x18, 0x19, 0x1A):
                return fs | ft, A, ""
            if fn in (0x1C, 0x1D):
                return fs | ft | A, fd, ""
            if fn in (0x1E, 0x1F):
                return fs | ft | A, A, ""
            if fn == 0x30:
                return 0, bit(FCC), ""
            if fn in (0x32, 0x34, 0x36):
                return fs | ft, bit(FCC), ""
        return 0, 0, "n"
    if op == 0x12:
        return _decode_cop2(w, rs, rt, rd, sa, fn)
    if op == 0x1C:
        if fn in MMI_SHIFTS:
            return G(rt) | H(rt), G(rd) | H(rd), ""
        if fn == 0x18:
            return G(rs) | G(rt), bit(HI1, LO1) | G(rd), ""
        if (fn, sa) in MMI_INLINE:
            e = MMI_INLINE[(fn, sa)]
            u = (G(rs) | H(rs) if re.search(r"\bS\b", e) else 0) | (G(rt) | H(rt) if re.search(r"\bT\b", e) else 0)
            return u | (bit(SA) if "qfsrv" in e else 0), G(rd) | H(rd), ""
        if fn in (0x10, 0x12):  # mfhi1 / mflo1
            return bit(HI1 if fn == 0x10 else LO1), G(rd), ""
        if fn in (0x11, 0x13):
            return G(rs), bit(HI1 if fn == 0x11 else LO1), ""
        # interpreter (runtime/ee_mmi.c) on EEContext: rd may be left alone, HI/LO may be read
        m = bit(HI, LO, HI1, LO1)
        return G(rs) | H(rs) | G(rt) | H(rt) | G(rd) | H(rd) | m | bit(SA), G(rd) | H(rd) | m, "x"
    if op == 0x1E:
        return G(rs), G(rt) | H(rt), "l"
    if op == 0x1F:
        return G(rs) | G(rt) | H(rt), 0, "s"
    if op in _LOADS:
        return G(rs), G(rt), "l"
    if op in (0x1A, 0x1B, 0x22, 0x26):
        return G(rs) | G(rt), G(rt), "l"
    if op in _STORES or op in (0x2A, 0x2C, 0x2D, 0x2E):
        return G(rs) | G(rt), 0, "s"
    if op in (0x2F, 0x33):
        return 0, 0, ""
    if op == 0x31:
        return G(rs), F(rt), "l"
    if op == 0x39:
        return G(rs) | F(rt), 0, "s"
    if op == 0x36:
        return G(rs), bit(VF + rt), "l"
    if op == 0x3E:
        return G(rs) | bit(VF + rt), 0, "s"
    return 0, 0, "n"


def _decode_cop2(w, rs, rt, rd, sa, fn):
    V, I = (lambda n: 1 << (VF + n)), (lambda n: 1 << (VI + (n & 15)))
    ft, fs, fd = rt, rd, sa
    if rs == 1:
        return V(fs), gprs(rt), ""
    if rs == 5:
        return gprs(rt), V(fs), ""
    if rs == 2:
        if fs < 16:
            return I(fs), bit(rt), ""
        return bit(VQ, VMAC), bit(rt), "x"
    if rs == 6:
        if fs < 16:
            return bit(rt), I(fs), ""
        if fs == 31:
            return bit(rt) | _VOPS, 0, "x"
        return bit(rt, VQ), bit(VQ), "x"
    if rs < 16:
        return 0, 0, "n"
    dest = rs & 15
    op, s2 = cop2_op(w)
    if cop2_arith(op, s2):
        k, src = vuf_kind(op), vuf_src(op)
        u = V(fs) | (V(ft) if src in ("BC", "FT") else bit(VQ) if src == "Q" else 0)
        if k in ("MADD", "MSUB") or (k == "OPM" and not s2):
            u |= bit(VACC)
        if k == "OPM":
            dest &= 14
        d = 0
        if dest:
            d = bit(VACC) if s2 else V(fd)
            if dest != 15:
                u |= d
        if k not in ("MAX", "MINI"):
            d |= bit(VMAC)
        return u, d, ""
    if not s2:
        if fn in (0x30, 0x31, 0x34, 0x35):
            return I(fs) | I(ft), I(fd), ""
        if fn == 0x32:
            return I(fs), I(ft), ""
        if fn in (0x38, 0x39):
            return _VOPS, _VOPS, "x"
        return 0, 0, "n"
    part = V(ft) if dest != 15 else 0
    vd = V(ft) if dest else 0
    if op in (0x10, 0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17, 0x1D, 0x30, 0x31):
        return V(fs) | part, vd, ""
    if op in (0x2F, 0x3B):
        return 0, 0, ""
    if op == 0x38:
        return V(fs) | V(ft), bit(VQ), ""
    if op == 0x39:
        return V(ft), bit(VQ), ""
    if op == 0x3A:
        return V(fs) | V(ft), bit(VQ), ""
    if op == 0x3C:
        return V(fs), I(ft), ""
    if op == 0x3D:
        return I(fs) | part, vd, ""
    # clip, VU0 memory, random numbers: ee_cop2.h on EEContext
    if op in (0x1F, 0x34, 0x35, 0x36, 0x37, 0x3E, 0x3F, 0x40, 0x41, 0x42, 0x43):
        return V(fs) | V(ft) | I(fs) | I(ft), (V(ft) if op in (0x34, 0x36, 0x40, 0x41) else 0) | I(fs) | I(ft), "x"
    return 0, 0, "n"


_DEC = {}


def decode(w):
    r = _DEC.get(w)
    if r is None:
        u, d, f = _decode(w)
        r = _DEC[w] = (u & ~UNTRACKED, d & ~UNTRACKED, f)
    return r


# ---------------------------------------------------------------------------------------------
# Instruction -> C
# ---------------------------------------------------------------------------------------------
def fin(E, n, clean):
    return E.f(n) if (clean >> (FPR + n)) & 1 else f"rc_fc({E.f(n)})"


def vin(E, n, clean):
    return E.v(n) if n == 0 or (clean >> (VF + n)) & 1 else f"rc_vc({E.v(n)})"


def clean_after(w, clean):
    """Registers that surely hold no exponent-255 pattern after instruction w."""
    op, rs, rt, rd, sa, fn = fields(w)
    F, V = (lambda n: 1 << (FPR + n)), (lambda n: 1 << (VF + n))
    _, d, _ = decode(w)
    if op == 0x11 and rs == 0x10:
        fs, ft, fd = F(rd), F(rt), F(sa)
        if fn in (0, 1, 2, 3, 4, 0x16, 0x1C, 0x1D):
            return clean | fd
        if fn in (5, 6, 7):
            return clean | fd if clean & fs else clean & ~fd
        if fn in (0x28, 0x29):
            return clean | fd if clean & fs and clean & ft else clean & ~fd
        if fn in (0x18, 0x19, 0x1A, 0x1E, 0x1F):
            return clean | bit(FACC)
        return clean & ~d
    if op == 0x11 and rs == 0x14:
        return clean | F(sa)
    if op == 0x12 and rs >= 16:
        o, s2 = cop2_op(w)
        dest = rs & 15
        if cop2_arith(o, s2):
            k = vuf_kind(o)
            t = bit(VACC) if s2 else V(sa)
            ok = True
            if k in ("MAX", "MINI"):
                src = vuf_src(o)
                ok = (rd == 0 or clean & V(rd)) and (src in ("BC", "FT") and (rt == 0 or clean & V(rt)))
            if k == "OPM":
                dest &= 14
            if dest != 15 and not clean & t:
                ok = False
            return clean | t if ok else clean & ~t
        if s2 and o in (0x10, 0x11, 0x12, 0x13):
            return clean | V(rt) if dest == 15 or clean & V(rt) else clean & ~V(rt)
        if s2 and o in (0x1D, 0x30, 0x31):
            return clean | V(rt) if (rd == 0 or clean & V(rd)) and (dest == 15 or clean & V(rt)) else clean & ~V(rt)
        if s2 and o in (0x38, 0x39, 0x3A):
            return clean | bit(VQ)
    return clean & ~d


def emit(w, pc, E, clean=0, mac=True):
    """C statement for a non-branch instruction. clean: see clean_after. mac: MAC flags wanted."""
    op, rs, rt, rd, sa, fn = fields(w)
    imm, simm = w & 0xFFFF, s16(w & 0xFFFF)
    g, g32, s32, s64, sg, sg32 = E.g, E.g32, E.s32, E.s64, E.sg, E.sg32
    if w == 0:
        return "/* nop */"
    if op == 0:
        if fn == 0x00: return sg32(rd, f"{g32(rt)} << {sa}")
        if fn == 0x02: return sg32(rd, f"{g32(rt)} >> {sa}")
        if fn == 0x03: return sg32(rd, f"{s32(rt)} >> {sa}")
        if fn == 0x04: return sg32(rd, f"{g32(rt)} << ({g32(rs)} & 31)")
        if fn == 0x06: return sg32(rd, f"{g32(rt)} >> ({g32(rs)} & 31)")
        if fn == 0x07: return sg32(rd, f"{s32(rt)} >> ({g32(rs)} & 31)")
        if fn == 0x0A: return f"if ({g(rt)} == 0) {sg(rd, g(rs))}" if rd else "/* movz $zero */"
        if fn == 0x0B: return f"if ({g(rt)} != 0) {sg(rd, g(rs))}" if rd else "/* movn $zero */"
        if fn == 0x0D: return f"moh_break(ctx, 0x{pc:08X}u, 0x{(w >> 6) & 0xFFFFF:05X}u);"
        if fn == 0x0F: return "/* sync */"
        if fn == 0x10: return sg(rd, E.get(HI))
        if fn == 0x11: return E.set(HI, g(rs))
        if fn == 0x12: return sg(rd, E.get(LO))
        if fn == 0x13: return E.set(LO, g(rs))
        if fn == 0x14: return sg(rd, f"{g(rt)} << ({g32(rs)} & 63)")
        if fn == 0x16: return sg(rd, f"{g(rt)} >> ({g32(rs)} & 63)")
        if fn == 0x17: return sg(rd, f"(uint64_t)({s64(rt)} >> ({g32(rs)} & 63))")
        if fn in (0x18, 0x19):  # mult / multu: rd (optional) = low word
            p = f"int64_t _p = (int64_t){s32(rs)} * (int64_t){s32(rt)};" if fn == 0x18 else f"uint64_t _p = (uint64_t){g32(rs)} * (uint64_t){g32(rt)};"
            w3 = " " + sg32(rd, "_p") if rd else ""
            return f"{{ {p} {E.set(LO, '(uint64_t)(int64_t)(int32_t)_p')} {E.set(HI, '(uint64_t)(int64_t)(int32_t)(_p >> 32)')}{w3} }}"
        if fn == 0x1A: return f"RC_DIV({E.get(LO)}, {E.get(HI)}, {s32(rs)}, {s32(rt)});"
        if fn == 0x1B: return f"RC_DIVU({E.get(LO)}, {E.get(HI)}, {g32(rs)}, {g32(rt)});"
        if fn in (0x20, 0x21): return sg32(rd, f"{g32(rs)} + {g32(rt)}")
        if fn in (0x22, 0x23): return sg32(rd, f"{g32(rs)} - {g32(rt)}")
        if fn == 0x24: return sg(rd, f"{g(rs)} & {g(rt)}")
        if fn == 0x25: return sg(rd, g(rs) if rt == 0 else f"{g(rs)} | {g(rt)}")
        if fn == 0x26: return sg(rd, f"{g(rs)} ^ {g(rt)}")
        if fn == 0x27: return sg(rd, f"~({g(rs)} | {g(rt)})")
        if fn == 0x28: return sg(rd, E.get(SA))
        if fn == 0x29: return E.set(SA, f"{g32(rs)} & 0xFu")
        if fn == 0x2A: return sg(rd, f"({s64(rs)} < {s64(rt)}) ? 1u : 0u")
        if fn == 0x2B: return sg(rd, f"({g(rs)} < {g(rt)}) ? 1u : 0u")
        if fn in (0x2C, 0x2D): return sg(rd, g(rs) if rt == 0 else f"{g(rs)} + {g(rt)}")
        if fn in (0x2E, 0x2F): return sg(rd, f"{g(rs)} - {g(rt)}")
        if fn == 0x38: return sg(rd, f"{g(rt)} << {sa}")
        if fn == 0x3A: return sg(rd, f"{g(rt)} >> {sa}")
        if fn == 0x3B: return sg(rd, f"(uint64_t)({s64(rt)} >> {sa})")
        if fn == 0x3C: return sg(rd, f"{g(rt)} << {sa + 32}")
        if fn == 0x3E: return sg(rd, f"{g(rt)} >> {sa + 32}")
        if fn == 0x3F: return sg(rd, f"(uint64_t)({s64(rt)} >> {sa + 32})")
    elif op == 1:
        if rt == 0x18: return E.set(SA, f"({g32(rs)} ^ {imm}u) & 0xFu")
        if rt == 0x19: return E.set(SA, f"(({g32(rs)} ^ {imm}u) & 0x7u) << 1")
    elif op in (0x08, 0x09): return sg32(rt, f"{g32(rs)} + (uint32_t)({simm})") if rs else sg(rt, f"(uint64_t)(int64_t)({simm})")
    elif op == 0x0A: return sg(rt, f"({s64(rs)} < (int64_t)({simm})) ? 1u : 0u")
    elif op == 0x0B: return sg(rt, f"({g(rs)} < (uint64_t)(int64_t)({simm})) ? 1u : 0u")
    elif op == 0x0C: return sg(rt, f"{g(rs)} & 0x{imm:04X}u")
    elif op == 0x0D: return sg(rt, f"{g(rs)} | 0x{imm:04X}u")
    elif op == 0x0E: return sg(rt, f"{g(rs)} ^ 0x{imm:04X}u")
    elif op == 0x0F: return sg32(rt, f"0x{imm:04X}0000u")
    elif op in (0x18, 0x19): return sg(rt, f"{g(rs)} + (uint64_t)(int64_t)({simm})")
    elif op == 0x10:
        if rs == 0: return sg(rt, "0")  # mfc0 of a register that is not modelled (performance counters)
        if w == 0x42000039: return "g_moh_ei = 0;"
        if w == 0x42000038: return "g_moh_ei = 1;"
        return "/* cop0 */"
    elif op == 0x11:
        if rs == 0x00: return sg32(rt, f"fpu_f2u({E.f(rd)})")
        if rs == 0x02: return sg32(rt, f"0x01000001u | ((uint32_t){E.get(FCC)} << 23)" if rd >= 16 else "0x2E30")
        if rs == 0x04: return E.sf(rd, f"fpu_u2f({g32(rt)})")
        if rs == 0x06: return E.set(FCC, f"(int)(({g32(rt)} >> 23) & 1u)") if rd >= 16 else "/* ctc1 to read-only FCR */"
        if rs == 0x14 and fn == 0x20: return E.sf(sa, f"rc_cvtsw({E.f(rd)})")
        if rs == 0x10:
            s, t, A = (lambda: fin(E, rd, clean)), (lambda: fin(E, rt, clean)), E.get(FACC)
            if not (clean >> FACC) & 1: A = f"rc_fc({A})"
            if fn == 0x00: return E.sf(sa, f"{s()} + {t()}")
            if fn == 0x01: return E.sf(sa, f"{s()} - {t()}")
            if fn == 0x02: return E.sf(sa, f"{s()} * {t()}")
            if fn == 0x03: return E.sf(sa, f"rc_fdiv({s()}, {t()})")
            if fn == 0x04: return E.sf(sa, f"rc_fsqrt({t()})")
            if fn == 0x05: return E.sf(sa, f"rc_fabs({E.f(rd)})")
            if fn == 0x06: return E.sf(sa, E.f(rd))
            if fn == 0x07: return E.sf(sa, f"rc_fneg({E.f(rd)})")
            if fn == 0x16: return E.sf(sa, f"rc_frsqrt({s()}, {t()})")
            if fn == 0x18: return E.set(FACC, f"{s()} + {t()}")
            if fn == 0x19: return E.set(FACC, f"{s()} - {t()}")
            if fn == 0x1A: return E.set(FACC, f"{s()} * {t()}")
            if fn in (0x1C, 0x1E, 0x1D, 0x1F):
                e = f"{A} {'+' if fn in (0x1C, 0x1E) else '-'} (float)({s()} * {t()})"
                return E.sf(sa, e) if fn in (0x1C, 0x1D) else E.set(FACC, e)
            if fn == 0x24: return E.sf(sa, f"rc_cvtws({E.f(rd)})")
            if fn == 0x28: return E.sf(sa, f"rc_fmax({E.f(rd)}, {E.f(rt)})")
            if fn == 0x29: return E.sf(sa, f"rc_fmin({E.f(rd)}, {E.f(rt)})")
            if fn == 0x30: return E.set(FCC, "0")
            if fn == 0x32: return E.set(FCC, f"{s()} == {t()}")
            if fn == 0x34: return E.set(FCC, f"{s()} < {t()}")
            if fn == 0x36: return E.set(FCC, f"{s()} <= {t()}")
    elif op == 0x12:
        r = emit_cop2(w, E, clean, mac)
        if r: return r
    elif op == 0x1C:
        if fn in MMI_SHIFTS:
            o, mask = MMI_SHIFTS[fn]
            return E.sq(rd, f"{o}({E.q(rt)}, {sa & mask})")
        if (fn, sa) in MMI_INLINE:
            e = MMI_INLINE[(fn, sa)]
            if "qfsrv" in e: e = f"rc_qfsrv(S, T, {E.get(SA)})"
            return E.sq(rd, re.sub(r"\b[ST]\b", lambda m: E.q(rs if m.group() == "S" else rt), e))
        if fn == 0x18:
            w3 = " " + sg32(rd, "_p") if rd else ""
            return f"{{ int64_t _p = (int64_t){s32(rs)} * (int64_t){s32(rt)}; {E.set(LO1, '(uint64_t)(int64_t)(int32_t)_p')} {E.set(HI1, '(uint64_t)(int64_t)(int32_t)(_p >> 32)')}{w3} }}"
        if fn in (0x10, 0x12): return sg(rd, E.get(HI1 if fn == 0x10 else LO1))
        if fn in (0x11, 0x13): return E.set(HI1 if fn == 0x11 else LO1, g(rs))
    else:
        a = f"{g32(rs)} + (uint32_t)({simm})" if rs else f"(uint32_t)({simm})"
        if op == 0x1E:
            if rt == 0: return "/* lq $zero */"
            if rt in (28, 29, 31): return f"{{ uint64_t _x, _y; RC_LQ(_x, _y, {a}); {sg(rt, '_x')} {E.sgh(rt, '_y')} }}"
            return f"RC_LQ({g(rt)}, {E.gh(rt)}, {a});"
        if op == 0x1F: return f"rc_sq(ctx, M, {a}, {g(rt)}, {E.gh(rt)});"
        if op == 0x20: return sg(rt, f"(uint64_t)(int64_t)(int8_t)rc_rd8(ctx, M, {a})")
        if op == 0x21: return sg(rt, f"(uint64_t)(int64_t)(int16_t)rc_rd16(ctx, M, {a})")
        if op == 0x23: return sg32(rt, f"rc_rd32(ctx, M, {a})")
        if op == 0x24: return sg(rt, f"rc_rd8(ctx, M, {a})")
        if op == 0x25: return sg(rt, f"rc_rd16(ctx, M, {a})")
        if op == 0x27: return sg(rt, f"rc_rd32(ctx, M, {a})")
        if op == 0x37: return sg(rt, f"rc_rd64(ctx, M, {a})")
        if op == 0x28: return f"rc_wr8(ctx, M, {a}, (uint8_t){g(rt)});"
        if op == 0x29: return f"rc_wr16(ctx, M, {a}, (uint16_t){g(rt)});"
        if op == 0x2B: return f"rc_wr32(ctx, M, {a}, {g32(rt)});"
        if op == 0x3F: return f"rc_wr64(ctx, M, {a}, {g(rt)});"
        if op in (0x1A, 0x1B, 0x22, 0x26):
            h = {0x1A: "ldl", 0x1B: "ldr", 0x22: "lwl", 0x26: "lwr"}[op]
            return sg(rt, f"rc_{h}(ctx, M, {g(rt)}, {a})")
        if op in (0x2C, 0x2D): return f"rc_{'sdl' if op == 0x2C else 'sdr'}(ctx, M, {g(rt)}, {a});"
        if op in (0x2A, 0x2E): return f"rc_{'swl' if op == 0x2A else 'swr'}(ctx, M, {g32(rt)}, {a});"
        if op in (0x2F, 0x33): return "/* cache / pref */"
        if op == 0x31: return E.sf(rt, f"rc_rdf(ctx, M, {a})")
        if op == 0x39: return f"rc_wrf(ctx, M, {a}, {E.f(rt)});"
        if op == 0x36: return E.sv(rt, f"rc_lqv(ctx, M, {a})")
        if op == 0x3E: return f"rc_sqv(ctx, M, {a}, {E.v(rt)});"
    return f"ee_unimpl(ctx, 0x{pc:08X}u, 0x{w:08X}u);"


def emit_cop2(w, E, clean, mac):
    _, rs, ft, fs, fd, fn = fields(w)
    if rs == 1:
        if ft == 0: return "/* qmfc2 $zero */"
        if ft in (28, 29, 31): return f"{{ uint64_t _x, _y; RC_V2G(_x, _y, {E.v(fs)}); {E.sg(ft, '_x')} {E.sgh(ft, '_y')} }}"
        return f"RC_V2G({E.g(ft)}, {E.gh(ft)}, {E.v(fs)});"
    if rs == 5: return E.sv(fs, f"RC_G2V({E.g(ft)}, {E.gh(ft)})")
    if rs == 2: return E.sg(ft, f"{E.vi(fs)} & 0xFFFFu")
    if rs == 6: return E.svi(fs, E.g32(ft))
    dest = rs & 15
    op, s2 = cop2_op(w)
    if cop2_arith(op, s2):
        k, src = vuf_kind(op), vuf_src(op)
        if k == "OPM": dest &= 14
        minmax = k in ("MAX", "MINI")
        vi_ = (lambda n: E.v(n)) if minmax else (lambda n: vin(E, n, clean))
        if src == "BC": b = f"RC_SPLAT({vi_(ft)}, {op & 3})"
        elif src == "FT": b = vi_(ft)
        elif src == "Q":
            q = E.get(VQ)
            b = f"_mm_set1_ps({q if (clean >> VQ) & 1 or minmax else f'rc_fc({q})'})"
        else: b = "vuf_bits(g_vu0_ctl[21])" if minmax else "rc_vc(vuf_bits(g_vu0_ctl[21]))"
        a = vi_(fs)
        acc = E.get(VACC)
        ac = acc if (clean >> VACC) & 1 else f"rc_vc({acc})"
        if k == "ADD": e = f"_mm_add_ps({a}, {b})"
        elif k == "SUB": e = f"_mm_sub_ps({a}, {b})"
        elif k == "MUL": e = f"_mm_mul_ps({a}, {b})"
        elif k == "MADD": e = f"_mm_add_ps({ac}, _mm_mul_ps({a}, {b}))"
        elif k == "MSUB": e = f"_mm_sub_ps({ac}, _mm_mul_ps({a}, {b}))"
        elif k == "OPM": e = f"rc_cross({a}, {b})" if s2 else f"_mm_sub_ps({ac}, rc_cross({a}, {b}))"
        elif k == "MAX": e = f"vuf_max({a}, {b})"
        else: e = f"vuf_mini({a}, {b})"
        pre = post = ""
        if mac and not minmax:
            pre, post = f"{{ __m128 _r = {e}; {E.set(VMAC, f'vuf_mac(_r, {dest})')} ", " }"
            e = "_r"
        if s2:
            st = E.set(VACC, e if dest == 15 else f"RC_MERGE({acc}, {e}, {dest})") if dest else f"(void)({e});"
        else:
            st = E.sv(fd, e, dest)
        return pre + st + post
    if not s2:
        if fn == 0x30: return E.svi(fd & 15, f"{E.vi(fs & 15)} + {E.vi(ft & 15)}")
        if fn == 0x31: return E.svi(fd & 15, f"{E.vi(fs & 15)} - {E.vi(ft & 15)}")
        if fn == 0x32: return E.svi(ft & 15, f"{E.vi(fs & 15)} + (uint32_t)({((fd ^ 16) - 16)})")
        if fn == 0x34: return E.svi(fd & 15, f"{E.vi(fs & 15)} & {E.vi(ft & 15)}")
        if fn == 0x35: return E.svi(fd & 15, f"{E.vi(fs & 15)} | {E.vi(ft & 15)}")
        return None
    fsf, ftf = dest & 3, dest >> 2
    lane = lambda n, l: f"RC_LANE({vin(E, n, clean)}, {l})"
    if op in (0x10, 0x11, 0x12, 0x13): return E.sv(ft, f"vuf_itof({E.v(fs)}, {op & 3})", dest)
    if op in (0x14, 0x15, 0x16, 0x17): return E.sv(ft, f"vuf_ftoi({E.v(fs)}, {op & 3})", dest)
    if op == 0x1D: return E.sv(ft, f"_mm_and_ps({E.v(fs)}, vuf_bits(0x7FFFFFFFu))", dest)
    if op in (0x2F, 0x3B): return "/* vnop / vwaitq */"
    if op == 0x30: return E.sv(ft, E.v(fs), dest)
    if op == 0x31: return E.sv(ft, f"_mm_shuffle_ps({E.v(fs)}, {E.v(fs)}, _MM_SHUFFLE(0, 3, 2, 1))", dest)
    if op == 0x38: return E.set(VQ, f"rc_fdiv({lane(fs, fsf)}, {lane(ft, ftf)})")
    if op == 0x39: return E.set(VQ, f"rc_vsqrt({lane(ft, ftf)})")
    if op == 0x3A: return E.set(VQ, f"rc_vrsqrt({lane(fs, fsf)}, {lane(ft, ftf)})")
    if op == 0x3C: return E.svi(ft & 15, f"fpu_f2u(RC_LANE({E.v(fs)}, {fsf}))")
    if op == 0x3D: return E.sv(ft, f"_mm_castsi128_ps(_mm_set1_epi32((int16_t){E.vi(fs & 15)}))", dest)
    return None


def ctx_call(w, pc):
    """The helper call of an instruction that decode() marks 'x'."""
    op, rs, rt, rd, sa, fn = fields(w)
    if op == 0: return f"moh_syscall(ctx, 0x{pc:08X}u);"
    if op == 0x10: return f"ee_exec_cop0(ctx, 0x{pc:08X}u, 0x{w:08X}u);"
    if op == 0x12: return f"ee_exec_cop2(ctx, 0x{pc:08X}u, 0x{w:08X}u);"
    return f"ee_exec_mmi(ctx, 0x{pc:08X}u, 0x{w:08X}u);"


# ---------------------------------------------------------------------------------------------
# Branches
# ---------------------------------------------------------------------------------------------
def classify_branch(word, pc):
    """Describe a branch/jump, or None. cond = (kind, rs, rt)."""
    op, rs, rt, rd, _, fn = fields(word)
    if op == 0 and fn == 8:
        return {"kind": "jr", "rs": rs}
    if op == 0 and fn == 9:
        return {"kind": "jalr", "rs": rs, "rd": rd}
    if op in (2, 3):
        return {"kind": "j" if op == 2 else "jal", "target": ((pc + 4) & 0xF0000000) | ((word & 0x03FFFFFF) << 2)}
    tgt = (pc + 4 + (s16(word & 0xFFFF) << 2)) & 0xFFFFFFFF
    cond = None
    likely = False
    if op == 1 and rt in (0, 1, 2, 3, 0x10, 0x11, 0x12, 0x13):
        cond, likely = ("ge" if rt & 1 else "lt", rs, 0), bool(rt & 2)
        if rt & 0x10:
            return {"kind": "cond", "cond": cond, "target": tgt, "likely": likely, "link": True}
    elif op in (4, 5, 6, 7, 20, 21, 22, 23):
        cond, likely = (("eq", "ne", "le", "gt")[op & 3], rs, rt), op >= 20
    elif op in (16, 17, 18) and rs == 8 and rt < 4:
        cond, likely = ({16: "cp0", 17: "fc", 18: "cp2"}[op], rt & 1, 0), rt >= 2
    if cond is None:
        return None
    return {"kind": "cond", "cond": cond, "target": tgt, "likely": likely, "link": False}


def cond_uses(c):
    k, a, b = c
    if k == "fc":
        return bit(FCC)
    if k in ("cp0", "cp2"):
        return 0
    return (bit(a, b) if k in ("eq", "ne") else bit(a)) & ~UNTRACKED


def cond_expr(c, E):
    k, a, b = c
    if k == "fc":
        return E.get(FCC) if a else f"!({E.get(FCC)})"
    if k in ("cp0", "cp2"):
        return f"ee_{'cop0' if k == 'cp0' else 'cop2'}_cond(ctx) {'!=' if a else '=='} 0"
    if k in ("eq", "ne"):
        if a == b:
            return "1" if k == "eq" else "0"
        return f"{E.g(a)} {'==' if k == 'eq' else '!='} {E.g(b)}"
    return f"{E.s64(a)} {({'lt': '<', 'ge': '>=', 'le': '<=', 'gt': '>'})[k]} 0"


# ---------------------------------------------------------------------------------------------
# Functions
# ---------------------------------------------------------------------------------------------
class Block:
    """Plain statements [(pc, word)] and a terminator:
    ('goto', L) ('cond', cond, taken, else, pc) ('switch', rs, {value: L}, pc) ('call', callee, next, pc)
    ('tail', callee) ('ret',) ('end',). A label L is a block key; a callee is a function address,
    ('ind', rs) or ('ext', address)."""
    __slots__ = ("key", "stmts", "term", "succ", "use", "df", "steps", "pre", "poll", "x")

    def __init__(self, key):
        self.key, self.stmts, self.term, self.succ = key, [], None, ()


def join_unaligned(st):
    """Join ldl/ldr, sdl/sdr, lwl/lwr and swl/swr pairs into one unaligned ld / sd / lw / sw."""
    PAIR = {0x1A: (0x1B, 7, 0x37), 0x1B: (0x1A, 7, 0x37), 0x22: (0x26, 3, 0x23), 0x26: (0x22, 3, 0x23),
            0x2C: (0x2D, 7, 0x3F), 0x2D: (0x2C, 7, 0x3F), 0x2A: (0x2E, 3, 0x2B), 0x2E: (0x2A, 3, 0x2B)}
    left = (0x1A, 0x22, 0x2C, 0x2A)
    i = 0
    while i < len(st):
        w = st[i][1]
        op = -1 if isinstance(w, tuple) else w >> 26
        if op not in PAIR:
            i += 1
            continue
        other, d, plain = PAIR[op]
        rs, rt, off = (w >> 21) & 31, (w >> 16) & 31, s16(w & 0xFFFF)
        load = op < 0x28
        want = off - d if op in left else off + d
        if rt == 0 or (load and rs == rt):
            i += 1
            continue
        for j in range(i + 1, min(i + 12, len(st))):
            v = st[j][1]
            if isinstance(v, tuple):
                break
            if v >> 26 == other and (v >> 21) & 31 == rs and (v >> 16) & 31 == rt and s16(v & 0xFFFF) == want:
                st[j] = (st[j][0], (plain << 26) | (rs << 21) | (rt << 16) | (min(off, want) & 0xFFFF))
                del st[i]
                i -= 1
                break
            u, de, f = decode(v)
            if "x" in f or "n" in f or "s" in f or de & bit(rs, rt) or (load and u & bit(rt)) or (not load and "l" in f):
                break
        i += 1
    return st


class Func:
    def __init__(self, prog, addr, name):
        self.p, self.addr, self.name = prog, addr, name
        self.hook = ENTRY_HOOKS.get(addr) or SKIP_HOOKS.get(addr)
        self.hle = HLE_OVERRIDES.get(addr)
        self.ctx_mode = ALL_CTX_MODE or addr in CTX_FUNCS
        self.setjmp = False
        self.blocks, self.order, self.covered = {}, [], set()
        self.drop = set()        # pcs of removed callee-saved saves and restores
        self.kept = 0            # registers unchanged on return (callee-saved, restored)
        self.IN, self.MUST, self.CLOB, self.OUT = 0, ALL, 0, 0
        if not self.hle:
            self.build()

    # -- control flow graph -----------------------------------------------------------------
    def build(self):
        p, W = self.p, self.p.word
        todo, blocks = [self.addr], {}
        self.callees = []

        def target(t):
            """Block key for a jump inside the function, or a block that tail-calls t."""
            if t == self.addr or (p.in_text(t) and t not in p.entries):
                todo.append(t)
                return t
            k = ("tail", t)
            if k not in blocks:
                b = blocks[k] = Block(k)
                b.term = ("tail", t if t in p.entries else ("ext", t))
                self.callees.append(b.term[1])
            return k

        while todo:
            start = todo.pop()
            if start in blocks:
                continue
            b = blocks[start] = Block(start)
            pc = start
            while True:
                if pc != start and pc in blocks:       # ran into a known block
                    b.term, b.succ = ("goto", pc), (pc,)
                    break
                if pc != start and pc in p.leaders and pc not in p.entries:
                    todo.append(pc)
                    b.term, b.succ = ("goto", pc), (pc,)
                    break
                if pc != self.addr and pc in p.entries and pc != start:
                    k = target(pc)
                    b.term, b.succ = ("goto", k), (k,)
                    break
                if not p.in_text(pc):
                    b.term = ("end",)
                    break
                w = W(pc)
                br = classify_branch(w, pc)
                self.covered.add(pc)
                if pc in MID_HOOKS:
                    hook, rd, wr = MID_HOOKS[pc]
                    wr = hook_regs(wr)
                    # what it may write is also read: it can leave the register alone
                    b.stmts.append((pc, ("hook", hook, hook_regs(rd) | wr, wr)))
                if not br:
                    b.stmts.append((pc, w))
                    pc += 4
                    continue
                dw = W(pc + 4) if p.in_text(pc + 4) else 0
                if classify_branch(dw, pc + 4):
                    dw = 0  # a branch in a delay slot is undefined
                delay = (pc + 4, dw)
                self.covered.add(pc + 4)
                k = br["kind"]
                if k == "cond":
                    c = br["cond"]
                    always = c[0] == "eq" and c[1] == c[2]
                    if br["link"]:
                        b.stmts.append((pc, ("ra", pc + 8)))
                    nxt = pc + 8
                    if always:
                        b.stmts.append(delay)
                        t = target(br["target"])
                        b.term, b.succ = ("goto", t), (t,)
                    elif br["likely"]:
                        t = target(br["target"])
                        e = ("likely", pc)
                        eb = blocks[e] = Block(e)
                        eb.stmts.append(delay)
                        eb.term, eb.succ = ("goto", t), (t,)
                        n = target(nxt)
                        b.term, b.succ = ("cond", c, e, n, pc), (e, n)
                    else:
                        t, n = target(br["target"]), target(nxt)
                        b.stmts.append((pc, ("cond", c)))
                        b.stmts.append(delay)
                        b.term, b.succ = ("cond", None, t, n, pc), (t, n)
                elif k == "j":
                    b.stmts.append(delay)
                    t = target(br["target"])
                    b.term, b.succ = ("goto", t), (t,)
                elif k in ("jal", "jalr"):
                    if k == "jalr":
                        b.stmts.append((pc, ("jt", br["rs"])))
                        g = ("ind", br["rs"])
                    else:
                        g = br["target"]
                        if g not in p.entries:
                            g = ("ext", g)
                        if g in SETJMP_FUNCS:
                            self.ctx_mode = self.setjmp = True
                    b.stmts.append((pc, ("ra", pc + 8)))
                    b.stmts.append(delay)
                    self.callees.append(g)
                    if g in NORETURN_FUNCS:
                        n = ("end", pc)
                        blocks[n] = Block(n)
                        blocks[n].term = ("end",)
                    else:
                        n = target(pc + 8)
                    b.term, b.succ = ("call", g, n, pc), (n,)
                elif br["rs"] == 31:
                    b.stmts.append(delay)
                    b.term = ("ret",)
                else:
                    b.stmts.append((pc, ("jt", br["rs"])))
                    b.stmts.append(delay)
                    tab = p.tables.get(pc)
                    if tab:
                        m = {t: target(t) for t in sorted(set(tab))}
                        b.term, b.succ = ("switch", m), tuple(dict.fromkeys(m.values()))
                    else:
                        b.term = ("tail", ("ind", br["rs"]))
                    self.callees.append(("ind", br["rs"]))
                break
        self.blocks = blocks
        keyf = lambda k: (k, 0) if isinstance(k, int) else (k[1], 1) if k[0] in ("likely", "end") else (1 << 33, k[1])
        self.order = sorted(blocks, key=keyf)
        self.order.remove(self.addr)
        self.order.insert(0, self.addr)
        for b in blocks.values():
            join_unaligned(b.stmts)

    # -- callee-saved registers -------------------------------------------------------------
    def effects(self):
        """Per block: the steps that matter for $sp, callee-saved registers and stack slots."""
        for b in self.blocks.values():
            st = []
            for pc, w in b.stmts:
                if isinstance(w, tuple):
                    if w[0] == "cond":
                        u = cond_uses(w[1])
                        if u & (SAVED | bit(29)): st.append(("u", u))
                    elif w[0] == "jt" and w[1] != 31:
                        st.append(("u", bit(w[1])))
                    elif w[0] == "hook":
                        st.append(("d", w[2], w[3]))
                    continue
                op, rs, rt = w >> 26, (w >> 21) & 31, (w >> 16) & 31
                off = s16(w & 0xFFFF)
                u, d, f = decode(w)
                if op in (0x1F, 0x3F, 0x39, 0x1E, 0x37, 0x31, 0x23):   # sq sd swc1 lq ld lwc1 lw
                    c = 1 if op in (0x39, 0x31) else 0
                    size = {0x1F: 16, 0x1E: 16, 0x3F: 8, 0x37: 8}.get(op, 4)
                    st.append(("S" if op in (0x1F, 0x3F, 0x39) else "L", rs, off, size, (rt, c), pc, u, d))
                    continue
                if rs != 0 and ("s" in f or "l" in f):
                    size = {0x28: 1, 0x29: 2, 0x2B: 4, 0x3E: 16, 0x36: 16, 0x20: 1, 0x24: 1, 0x21: 2, 0x25: 2}.get(op, 8)
                    st.append(("S" if "s" in f else "L", rs, off - (8 if op in (0x2C, 0x2D, 0x2A, 0x2E, 0x1A, 0x1B, 0x22, 0x26) else 0),
                               size * (2 if size == 8 else 1), None, pc, u, d))
                    continue
                if op in (0x08, 0x09, 0x18, 0x19) and rt in (29, 30) and rs in (29, 30):
                    st.append(("A", rt, rs, off, u, d))
                    continue
                if op == 0 and (w & 63) in (0x2D, 0x25, 0x21) and (w >> 11) & 31 in (29, 30) and ((rs in (29, 30) and rt == 0) or (rt in (29, 30) and rs == 0)):
                    st.append(("A", (w >> 11) & 31, rs or rt, 0, u, d))
                    continue
                if (u | d) & (SAVED | bit(29)) or w == 0:
                    if w: st.append(("d", u, d))
            b.steps = st

    def saved_regs(self):
        """Forward data-flow. Sets self.kept (callee-saved registers and $sp that hold their entry
        value at every exit) and self.drop (saves/restores that become unnecessary)."""
        p = self.p
        # state: (sp delta or None, fp delta or None, orig mask, slots {off: (reg, size)})
        ORIG0 = SAVED | bit(29)
        states = {self.addr: (0, None, ORIG0, {})}
        work = [self.addr]
        exits_ok = ORIG0
        guard = 0

        def run(b, s, rec):
            sp, fp, orig, slots = s
            slots = dict(slots)
            for e in b.steps:
                t = e[0]
                if t == "u":
                    if rec is not None: rec["use"] |= e[1] & orig
                    continue
                if t == "d":
                    if rec is not None: rec["use"] |= e[1] & orig
                    orig &= ~e[2]
                    if e[2] & bit(29): sp = None
                    if e[2] & bit(30): fp = None
                    continue
                if t == "A":
                    base = sp if e[2] == 29 else fp
                    if e[2] == 30 and rec is not None and orig >> 30 & 1: rec["use"] |= bit(30)
                    v = None if base is None else base + e[3]
                    if e[1] == 29:
                        sp = v
                        orig = orig | bit(29) if v == 0 else orig & ~bit(29)
                    else:
                        fp = v
                        orig &= ~bit(30)
                    continue
                _, rs, off, size, reg, pc, u, d = e
                base = sp if rs == 29 else fp if rs == 30 else None
                if t == "S":
                    if base is None:
                        if rec is not None: rec["use"] |= u & orig
                        continue
                    a = base + off
                    data = None
                    if reg is not None:
                        n, c = reg
                        if c == 0 and n in SAVED_GPR and orig >> n & 1 and size >= 8: data = GPR + n
                        elif c == 1 and n >= 20 and orig >> (FPR + n) & 1: data = FPR + n
                        elif c == 0 and n == 31: data = 31
                    for o in [o for o, (r, z) in slots.items() if o < a + size and a < o + z and not (o == a and r == data)]:
                        if rec is not None: rec["bad"] |= bit(slots[o][0])
                        del slots[o]
                    if data is not None:
                        slots[a] = (data, size)
                        if rec is not None: rec["save"].setdefault(data, set()).add(pc)
                    elif rec is not None:
                        rec["use"] |= u & orig
                    if rec is not None and data is not None: rec["use"] |= u & orig & ~bit(data) & ~bit(GPH + data if data < 32 else data)
                else:
                    if rs == 30 and orig >> 30 & 1 and rec is not None: rec["use"] |= bit(30)
                    hit = None
                    if base is not None:
                        a = base + off
                        for o, (r, z) in slots.items():
                            if o < a + size and a < o + z:
                                if reg is not None and o == a and r == (FPR + reg[0] if reg[1] else reg[0]) and size <= z:
                                    hit = (r, z)
                                elif rec is not None: rec["bad"] |= bit(r)
                    if base is None and rs not in (29,) and rec is not None: rec["use"] |= bit(rs) & orig
                    orig &= ~d
                    if d & bit(30): fp = None
                    if d & bit(29): sp = None
                    if hit and hit[0] == 31:
                        if rec is not None: rec["rest"].setdefault(31, set()).add(pc)
                    elif hit and hit[0] < 64:
                        r = hit[0]
                        if size == 16 or not self.hi_defs >> (GPH + r) & 1:
                            orig |= bit(r, GPH + r)
                            if rec is not None: rec["rest"].setdefault(r, set()).add(pc)
                    elif hit:
                        orig |= bit(hit[0])
                        if rec is not None: rec["rest"].setdefault(hit[0], set()).add(pc)
            tm = b.term
            g = tm[1] if tm[0] in ("call", "tail") else None
            if g is not None:
                s_in, clob = p.site_in(g), p.site_clob(g)
                if rec is not None:
                    rec["use"] |= s_in & orig & SAVED
                    rec["callin"] |= s_in & SAVED
                orig &= ~(clob & (SAVED | bit(29)))
                if clob & bit(29): sp = None
                if clob & bit(30): fp = None
            return sp, fp, orig, slots

        self.hi_defs = 0
        for b in self.blocks.values():
            for pc, w in b.stmts:
                if not isinstance(w, tuple) and w >> 26 not in (0x1E,):
                    self.hi_defs |= decode(w)[1]
        while work:
            guard += 1
            k = work.pop()
            b = self.blocks[k]
            o = run(b, states[k], None)
            for n in b.succ:
                s = states.get(n)
                if s is None:
                    states[n] = o
                    work.append(n)
                    continue
                m = (o[0] if o[0] == s[0] else None, o[1] if o[1] == s[1] else None, o[2] & s[2],
                     {a: v for a, v in s[3].items() if o[3].get(a) == v})
                if m != s:
                    states[n] = m
                    work.append(n)
        rec = {"use": 0, "bad": 0, "save": {}, "rest": {}, "callin": 0}
        for k, s in states.items():
            b = self.blocks[k]
            o = run(b, s, rec)
            if b.term[0] in ("ret", "tail"):
                exits_ok &= o[2]
            elif b.term[0] == "switch":
                exits_ok &= o[2] | SAVED | bit(29)  # the default case is unreachable
        kept = exits_ok
        lifted = 0
        drop = set()
        if not self.ctx_mode:
            for r, pcs in rec["save"].items():
                # A function that saves the register itself and still reads it before writing it
                # (typically movz/movn on an unset variable) reads garbage: ignore that use.
                if r == 31 or not kept >> r & 1 or (rec["bad"] | rec["callin"]) >> r & 1:
                    continue
                lifted |= bit(r) | (bit(GPH + r) if r < 32 else 0)
                drop |= pcs | rec["rest"].get(r, set())
            if 31 in rec["save"] and not rec["bad"] >> 31 & 1 and not KEEP_RA:
                drop |= rec["save"][31] | rec["rest"].get(31, set())
        # a register stored to EEContext for a callee is no longer the caller's copy
        kept &= ~(rec["callin"] & self.all_defs)
        for r in SAVED_GPR:
            if not kept >> r & 1: kept &= ~bit(GPH + r)
        changed = (kept, drop) != (self.kept, self.drop)
        self.kept, self.drop, self.lifted = kept, drop, lifted
        return changed

    # -- liveness ---------------------------------------------------------------------------
    def summarize(self):
        """use/df of every block, without the dropped statements."""
        for b in self.blocks.values():
            use = df = xs = 0
            for pc, w in b.stmts:
                if isinstance(w, tuple) and w[0] == "hook":
                    u, d = w[2], w[3]
                    xs |= u  # stored to EEContext for it
                elif isinstance(w, tuple):
                    u, d = (cond_uses(w[1]) if w[0] == "cond" else bit(w[1]) & ~UNTRACKED if w[0] == "jt" else 0), 0
                else:
                    if pc in self.drop:
                        continue
                    u, d, f = decode(w)
                    if "x" in f: xs |= u
                use |= u & ~df
                df |= d
            t = b.term
            if t[0] == "cond" and t[1] is not None:
                use |= cond_uses(t[1]) & ~df
            b.use, b.df, b.x = use, df, xs
        self.defs = 0
        self.refs = 0
        self.xstores = 0
        for b in self.blocks.values():
            self.defs |= b.df
            self.refs |= b.df | b.use
            self.xstores |= b.x

    def live(self, exit_live):
        """Live-in of every block (dict), given what is live after the function returns."""
        p = self.p
        L = {k: 0 for k in self.blocks}
        pred = {k: [] for k in self.blocks}
        for k, b in self.blocks.items():
            for s in b.succ: pred[s].append(k)
        work = list(reversed(self.order))
        inw = set(work)
        while work:
            k = work.pop(0)
            inw.discard(k)
            b = self.blocks[k]
            n = b.use | (self.after(b, L, exit_live, True) & ~b.df)
            if n != L[k]:
                L[k] = n
                for q in pred[k]:
                    if q not in inw:
                        inw.add(q)
                        work.append(q)
        return L

    def after(self, b, L, exit_live, before_call=False):
        """Live registers at the end of b's statements (before_call), or after its call returns."""
        t = b.term
        o = 0
        for s in b.succ: o |= L[s]
        if t[0] in ("ret", "tail"):
            o = exit_live
        if t[0] in ("call", "tail") and before_call:
            o = (o & ~self.p.site_must(t[1])) | self.p.site_in(t[1])
        return o

    def must(self):
        """Registers assigned on every path from entry to return (statements and callees)."""
        p = self.p
        S = {self.addr: 0}
        work = [self.addr]
        res = ALL
        while work:
            k = work.pop()
            b = self.blocks[k]
            o = S[k] | b.df
            if b.term[0] in ("call", "tail"):
                o |= p.site_must(b.term[1])
            for n in b.succ:
                s = S.get(n)
                m = o if s is None else s & o
                if m != s:
                    S[n] = m
                    work.append(n)
        for k, s in S.items():
            b = self.blocks[k]
            if b.term[0] in ("ret", "tail"):
                res &= s | b.df | (p.site_must(b.term[1]) if b.term[0] == "tail" else 0)
        return res


KEEP_RA = os.environ.get("MOH_RECOMP_KEEP_RA", "0") != "0"  # keep `sd $ra`: guest back traces


class Program:
    def __init__(self, text, base, starts, tables, addressed, names):
        """starts: function addresses, entries first considered real; see main()."""
        self.text, self.base, self.end = text, base, base + len(text)
        self.W = struct.unpack(f"<{len(text) // 4}I", text[: len(text) & ~3])
        self.tables, self.addressed, self.names = tables, addressed, names
        self.entries = set(starts)
        self.leaders = set()
        for i, w in enumerate(self.W):
            op = w >> 26
            if 1 <= op <= 7 or 16 <= op <= 23:
                br = classify_branch(w, base + 4 * i)
                if br and "target" in br and br["kind"] != "jal":
                    self.leaders.add(br["target"])
        for t in tables.values(): self.leaders.update(t)
        self.funcs = {}
        self.ind_in = self.ind_clob = self.ind_out = 0

    def in_text(self, a):
        return self.base <= a < self.end

    def word(self, a):
        return self.W[(a - self.base) >> 2]

    # Summaries at a call site
    def site_in(self, g):
        if isinstance(g, tuple):
            return self.ind_in
        return self.funcs[g].IN

    def site_clob(self, g):
        if isinstance(g, tuple):
            return self.ind_clob
        return self.funcs[g].CLOB

    def site_must(self, g):
        if isinstance(g, tuple):
            return CALLER & ~UNTRACKED
        return self.funcs[g].MUST

    def add(self, addr):
        f = self.funcs[addr] = Func(self, addr, self.names.get(addr, f"fn_{addr:08X}"))
        return f

    def analyze(self, log=print):
        F = self.funcs
        callers = {a: set() for a in F}
        ind_sites = set()
        for a, f in F.items():
            if f.hle:
                continue
            for g in f.callees:
                if isinstance(g, tuple): ind_sites.add(a)
                else: callers[g].add(a)
        # callees first
        order, seen = [], set()
        for a in F:
            st = [(a, 0)]
            while st:
                x, i = st.pop()
                if i == 0:
                    if x in seen: continue
                    seen.add(x)
                cs = [] if F[x].hle else [g for g in F[x].callees if not isinstance(g, tuple)]
                while i < len(cs) and cs[i] in seen: i += 1
                if i < len(cs):
                    st.append((x, i + 1))
                    st.append((cs[i], 0))
                else:
                    order.append(x)
        IND_BASE = CALLER & ~UNTRACKED
        for f in F.values():
            if f.hle:
                # Host function: reads argument registers, may run guest callbacks on this context.
                f.IN, f.MUST, f.CLOB = ARGS & ~UNTRACKED, 0, IND_BASE
                continue
            f.effects()
            f.all_defs = 0
            for b in f.blocks.values():
                for pc, w in b.stmts:
                    if not isinstance(w, tuple): f.all_defs |= decode(w)[1]
                    elif w[0] == "hook": f.all_defs |= w[3]
            f.kept = SAVED | bit(29)
        self.ind_clob = IND_BASE
        self.ind_in = ARGS & ~UNTRACKED
        # 1. fixpoint over (kept/drop, IN, MUST, CLOB)
        rank = {a: i for i, a in enumerate(order)}
        import heapq
        work = [(rank[a], a) for a in order if not F[a].hle]
        heapq.heapify(work)
        queued = {a for _, a in work}
        n = 0
        while work or queued:
            if not work: break
            _, a = heapq.heappop(work)
            queued.discard(a)
            f = F[a]
            n += 1
            f.saved_regs()
            f.summarize()
            flush = 0
            for b in f.blocks.values():
                if b.term[0] in ("call", "tail"): flush |= self.site_in(b.term[1])
            clob = (f.all_defs | f.xstores | (flush & f.defs)) & ~f.kept
            for b in f.blocks.values():
                if b.term[0] in ("call", "tail"): clob |= self.site_clob(b.term[1])
            clob &= ~(f.kept & (SAVED | bit(29)))
            must = f.must() & ~SAVED
            live = f.live(0)[f.addr] & ~f.lifted
            if f.hook:
                live |= ARGS & ~UNTRACKED
                clob |= (ARGS | RESULTS) & ~UNTRACKED & ~bit(29)
                must = 0 if must == ALL else must
            if f.setjmp:
                # It saves and restores the callee-saved registers whatever they hold, also when
                # longjmp comes back to it. Callers need not store theirs.
                live &= ~SAVED
                clob &= ~SAVED
            new = (live, must & f.MUST, clob | f.CLOB)
            if new != (f.IN, f.MUST, f.CLOB):
                f.IN, f.MUST, f.CLOB = new[0] | f.IN, new[1], new[2]
                for c in callers[a]:
                    if c not in queued:
                        queued.add(c)
                        heapq.heappush(work, (rank[c], c))
                if a in self.addressed:
                    ci = self.ind_clob | (f.CLOB & ~(SAVED | bit(29)))  # see abi_thunk
                    if ci != self.ind_clob:
                        self.ind_clob = ci
                        for c in ind_sites:
                            if c not in queued:
                                queued.add(c)
                                heapq.heappush(work, (rank[c], c))
        log(f"  summaries: {n} evaluations")
        # 2. OUT: what callers read after the call
        self.ind_out = bit(2)
        work = list(reversed(order))
        queued = set(work)
        while work:
            a = work.pop(0)
            queued.discard(a)
            f = F[a]
            if f.hle: continue
            out = f.OUT | (self.ind_out if a in self.addressed else 0)
            f.OUT = out
            L = f.live(out)
            for b in f.blocks.values():
                if b.term[0] not in ("call", "tail"): continue
                g = b.term[1]
                af = f.after(b, L, out)
                if isinstance(g, tuple):
                    m = af & RESULTS & self.ind_clob
                    if m & ~self.ind_out:
                        self.ind_out |= m
                        for x in self.addressed:
                            if x in F and x not in queued:
                                queued.add(x); work.append(x)
                else:
                    m = af & F[g].CLOB
                    if m & ~F[g].OUT:
                        F[g].OUT |= m
                        if g not in queued:
                            queued.add(g); work.append(g)
        log(f"  indirect calls: OUT={names(self.ind_out)}")


def names(m):
    return ",".join(lname(r) for r in bits(m)) or "-"


# ---------------------------------------------------------------------------------------------
# C output
# ---------------------------------------------------------------------------------------------
def is_spin(f, b, E):
    """True for a block that loops to itself and only waits for memory to change."""
    if b.term[0] != "cond":
        return False
    stmts = b.stmts
    if b.key not in (b.term[2], b.term[3]):
        lk = b.term[2]  # branch likely: the delay slot is a block of its own
        if not (isinstance(lk, tuple) and lk[0] == "likely" and f.blocks[lk].term == ("goto", b.key)):
            return False
        stmts = stmts + f.blocks[lk].stmts
    use = df = 0
    load = False
    for pc, w in stmts:
        if isinstance(w, tuple):
            if w[0] == "hook":
                return False
            u, d, fl = (cond_uses(w[1]) if w[0] == "cond" else 0), 0, ""
        else:
            u, d, fl = decode(w)
        if fl not in ("", "l"):
            return False
        load |= fl == "l"
        use |= u & ~df
        df |= d
    if b.term[1] is not None: use |= cond_uses(b.term[1]) & ~df
    return load and not (use & df)


def call_on_ctx(call, before, after, own):
    """A host helper called with its registers in EEContext. A callee-saved register there (own) still
    belongs to a caller: this function counts as leaving it alone (its save/restore may be gone)."""
    s = " ".join(x for x in (before, call, after) if x)
    if own:
        s = ("{ " + " ".join(f"{ctype(r)} s_{r} = {ctx_get(r)};" for r in bits(own)) + " " + s + " "
             + " ".join(f"{ctx_get(r)} = s_{r};" for r in bits(own)) + " }")
    return s


def emit_function(f):
    p = f.p
    if f.hle:
        return f"void {f.hle}(EEContext *ctx);\nvoid {f.name}(EEContext *ctx) {{ {f.hle}(ctx); }}"
    E = CTX if f.ctx_mode else LOCAL
    L = f.live(f.OUT)
    loc = f.refs & ~UNTRACKED
    # $sp is loaded at entry like an argument
    live0 = L[f.addr] & loc
    if loc >> 29 & 1: live0 |= bit(29)
    # Exponent-255-free registers per block (forward, all paths)
    clean = {f.addr: 0}
    work = [f.addr]
    while work:
        k = work.pop()
        b = f.blocks[k]
        c = clean[k]
        for pc, w in b.stmts:
            if not isinstance(w, tuple) and pc not in f.drop:
                op = w >> 26
                if op in (0x11, 0x12, 0x31, 0x36): c = clean_after(w, c)
            elif isinstance(w, tuple) and w[0] == "hook": c &= ~w[3]
        if b.term[0] == "call": c &= ~p.site_clob(b.term[1])
        for s in b.succ:
            n = c if s not in clean else clean[s] & c
            if clean.get(s) != n:
                clean[s] = n
                work.append(s)
    index = {k: i for i, k in enumerate(f.order)}
    label = lambda k: f"L_{k:08X}" if isinstance(k, int) else f"L_{k[0]}_{k[1]:08X}" if k[0] != "tail" else f"L_to_{k[1]:08X}"
    used = set()
    out = []

    def goto(k, frm, pos):
        """Jump from address frm; a jump back delivers pending interrupts (MOH_IRQ_POLL)."""
        if isinstance(k, int) and frm is not None and k <= frm:
            used.add(k)
            return f"{'moh_spin_wait(ctx)' if frm in WAIT_EDGES else 'RC_POLL()'}; goto {label(k)};"
        if pos is not None and pos + 1 < len(f.order) and f.order[pos + 1] == k:
            return ""
        used.add(k)
        return f"goto {label(k)};"

    def store(m):
        m &= loc & ~bit(29)
        return " ".join(ctx_set(r, lname(r)) for r in bits(m)) if not f.ctx_mode else ""

    def load(m):
        m &= loc
        return " ".join(f"{lname(r)} = {ctx_get(r)};" for r in bits(m)) if not f.ctx_mode else ""

    def callee(g):
        if isinstance(g, tuple):
            return "RC_CALL(_jt);" if g[0] == "ind" else f"moh_dispatch(ctx, 0x{g[1]:08X}u);"
        return f"{p.funcs[g].name}(ctx);"

    dirty = f.defs | f.CLOB      # EEContext may be stale for these
    exit_store = f.OUT & f.CLOB & (f.all_defs | f.xstores) if not f.ctx_mode else 0
    need_jt = need_c = False
    hooks = []
    for i, k in enumerate(f.order):
        b = f.blocks[k]
        body = []
        c = clean.get(k, 0)
        spin = is_spin(f, b, E)
        # MAC flags wanted after each statement
        maclive = (f.after(b, L, f.OUT, True) >> VMAC) & 1
        want = [False] * len(b.stmts)
        for j in range(len(b.stmts) - 1, -1, -1):
            w = b.stmts[j][1]
            if isinstance(w, tuple): continue
            if w >> 26 == 0x12:
                u, d, _ = decode(w)
                want[j] = bool(maclive)
                if d >> VMAC & 1: maclive = 0
                if u >> VMAC & 1: maclive = 1
        for j, (pc, w) in enumerate(b.stmts):
            if pc in TRACE_ADDRS and not isinstance(w, tuple):
                body.append('{ extern int printf(const char *, ...); printf("[TRACE] pc=0x%08X' % pc + "".join(f" {n}=0x%08X" for n in ("a0", "a1", "v0", "v1", "s0", "s1"))
                            + '\\n"' + "".join(f", {E.g32(n) if (loc >> n & 1) or f.ctx_mode else '0u'}" for n in (4, 5, 2, 3, 16, 17)) + "); }")
            if isinstance(w, tuple):
                if w[0] == "hook":
                    own = w[2] & SAVED & ~f.CLOB if not f.ctx_mode else 0
                    hooks.append(w[1])
                    body.append(call_on_ctx(f"{w[1]}(ctx);", store(w[2]), load(w[3]), own))
                    c &= ~w[3]
                elif w[0] == "ra": body.append(f"ctx->r[31].u64[0] = 0x{w[1]:08X}u;")
                elif w[0] == "jt":
                    need_jt = True
                    body.append(f"_jt = {E.g32(w[1])};")
                else:
                    need_c = True
                    body.append(f"_c = {cond_expr(w[1], E)};")
                continue
            if pc in f.drop:
                continue
            op = w >> 26
            u, d, fl = decode(w)
            if w == 0: continue
            if "x" in fl:
                own = (u | d) & gprs(*SAVED_GPR) & ~f.CLOB if not f.ctx_mode else 0
                s = call_on_ctx(ctx_call(w, pc), store(u), load(d), own)
            else:
                s = emit(w, pc, E, c, want[j])
            if not s.startswith("/*"): body.append(s)
            if op in (0x11, 0x12, 0x31, 0x36): c = clean_after(w, c)
        t = b.term
        at = b.stmts[-1][0] if b.stmts else None
        if t[0] == "goto":
            frm = k[1] if isinstance(k, tuple) else at
            body.append(goto(t[1], frm, i))
        elif t[0] == "cond":
            need_c |= t[1] is None
            ce = "_c" if t[1] is None else cond_expr(t[1], E)
            tk, el, pc = t[2], t[3], t[4]
            if spin and k not in (tk, el):
                spin = False
                used.add(k)
                lk = " ".join(emit(w, pc_, E, 0) for pc_, w in f.blocks[tk].stmts if w and pc_ not in f.drop)
                body.append(f"if ({ce}) {{ {lk} moh_spin_wait(ctx); goto {label(k)}; }} " + goto(el, None, i))
            elif spin:
                used.add(k)
                s = f"{{ moh_spin_wait(ctx); goto {label(k)}; }}"
                body.append((f"if ({ce}) {s} " if tk == k else f"if (!({ce})) {s} ") + goto(el if tk == k else tk, None, i))
            else:
                a, e = goto(tk, pc, i), goto(el, None, i)
                if a: body.append(f"if ({ce}) {{ {a} }} {e}")
                else: body.append(f"if (!({ce})) {{ {e} }}" if e else "")
        elif t[0] in ("call", "tail"):
            g = t[1]
            af = f.after(b, L, f.OUT)
            pre = (p.site_in(g) | (af & p.site_clob(g) & ~p.site_must(g))) & dirty
            if t[0] == "tail":
                pre |= exit_store & ~p.site_must(g)
                body.append(store(pre))
                body.append(callee(g) + " return;")
            elif g in SETJMP_FUNCS:
                # Host setjmp from <setjmp.h> (mingw: SEH-unwinding longjmp). clang's
                # __builtin_setjmp/__builtin_longjmp restores a wrong frame on win64: locals read
                # after the resume are garbage (crash right after the first Lua error).
                body.append(f"{{ jmp_buf _jb; if (setjmp(_jb) == 0) {{ moh_setjmp_register(ctx, ctx->r[4].u32[0], (void *)_jb); {callee(g)} }} }}")
                body.append(goto(t[2], None, i))
            else:
                body.append(store(pre))
                body.append(callee(g))
                body.append(load(af & p.site_clob(g)))
                body.append(goto(t[2], None, i))
        elif t[0] == "switch":
            body.append("switch (_jt) {")
            for v, n in t[1].items():
                used.add(n)
                poll = "RC_POLL(); " if isinstance(n, int) and at is not None and n <= at else ""
                body.append(f"case 0x{v:08X}u: {poll}goto {label(n)};")
            body.append(f"default: {store(exit_store | p.ind_in)} RC_CALL(_jt); return; }}")
        elif t[0] == "ret":
            body.append(store(exit_store))
            body.append("return;")
        else:
            body.append("return;")
        out.append((k, [x for x in body if x]))
    lines = []
    skip = f.addr in SKIP_HOOKS
    if f.hook: lines.append(f"{'int' if skip else 'void'} {f.hook}(EEContext *ctx);")
    lines += [f"void {h}(EEContext *ctx);" for h in dict.fromkeys(hooks)]
    lines.append(f"void {f.name}(EEContext *restrict ctx) {{")
    if f.addr in COUNT_FUNCS: lines.append(f"    {{ void moh_count_call(uint32_t, uint32_t); moh_count_call(0x{f.addr:08X}u, ctx->r[31].u32[0]); }}")
    if f.hook: lines.append(f"    if ({f.hook}(ctx)) return;" if skip else f"    {f.hook}(ctx);")
    text = []
    for k, body in out:
        if k in used: text.append(f"{label(k)}:;")
        text.extend("    " + x for x in body)
    joined = "\n".join(text)
    if re.search(r"\bM\b|\bRC_LQ\b", joined): lines.append("    uint8_t *const M = ctx->ram;")
    if not f.ctx_mode:
        for r in bits(loc):
            init = ctx_get(r) if live0 >> r & 1 else "_mm_setzero_ps()" if ctype(r) == "__m128" else "0"
            lines.append(f"    {ctype(r)} {lname(r)} = {init};")
    if need_jt: lines.append("    uint32_t _jt;")
    if need_c: lines.append("    int _c;")
    return "\n".join(lines) + "\n" + joined + "\n}"


def find_noreturn(p):
    """Add functions without a way out to NORETURN_FUNCS and rebuild their callers."""
    while True:
        new = {a for a, f in p.funcs.items() if not f.hle and a in p.entries and a not in NORETURN_FUNCS
               and any(b.term[0] == "end" for b in f.blocks.values())
               and not any(b.term[0] in ("ret", "switch") or (b.term[0] == "tail" and b.term[1] not in NORETURN_FUNCS)
                           for b in f.blocks.values())}
        if not new:
            return
        NORETURN_FUNCS.update(new)
        for f in p.funcs.values():
            if not f.hle and not new.isdisjoint(f.callees):
                f.covered = set()
                f.build()


def abi_thunk(f):
    """Entry used for indirect calls. Their callers only count on the calling convention, so a
    function that changes the EEContext copy of a callee-saved register (it hands that register to
    a piece of code the analysis had to treat as another function) gets that copy put back.
    Returns (name, C text), text None when the function can be called as it is."""
    m = f.CLOB & (SAVED | bit(29)) if not f.hle else 0
    if not m:
        return f.name, None
    name = f.name + "_abi"
    sv = " ".join(f"{ctype(r)} {lname(r)} = {ctx_get(r)};" for r in bits(m))
    return name, f"void {name}(EEContext *ctx) {{ {sv} {f.name}(ctx); {' '.join(ctx_set(r, lname(r)) for r in bits(m))} }}"


def program_from_analysis(analysis, text, text_base):
    fns = analysis["functions"]
    names_ = {fn["addr"]: fn["name"] for fn in fns}
    real = {fn["addr"] for fn in fns if fn["direct"] or fn["addressed"]} | set(HLE_OVERRIDES) | set(ENTRY_HOOKS) | set(SKIP_HOOKS)
    addressed = {fn["addr"] for fn in fns if fn["addressed"]}
    tables = {int(k, 16): v for k, v in analysis["jump_tables"].items()}
    # Only called functions end the function that runs into them. An address that is merely loaded
    # somewhere can be a chance match (0x00200000 + small offset); such code is compiled a second
    # time as an entry of its own, in case the address is a function pointer after all.
    p = Program(text, text_base, {fn["addr"] for fn in fns if fn["direct"]} | set(HLE_OVERRIDES) | set(ENTRY_HOOKS) | set(SKIP_HOOKS),
                tables, addressed, names_)
    for a in sorted(real):
        p.add(a)
    find_noreturn(p)  # first: code after a call that never returns is not covered by the caller
    covered = set()
    for f in p.funcs.values():
        covered |= f.covered
    # Guessed starts that no real function runs through: maybe reached by a pointer nobody saw.
    extra = 0
    for fn in fns:
        a = fn["addr"]
        if a in p.funcs or a in covered:
            continue
        f = p.add(a)
        p.addressed.add(a)
        extra += 1
    print(f"Functions: {len(real):,} real, {extra:,} guessed, {len(fns) - len(real) - extra:,} boundaries dropped")
    return p


def snippet(name, words, base=0x00200000):
    """C function for a list of instruction words with every result left in EEContext (tests)."""
    text = b"".join(struct.pack("<I", w) for w in words)
    p = Program(text, base, {base}, {}, {base}, {base: name})
    f = p.add(base)
    p.analyze(lambda *_: None)
    f.kept, f.drop = 0, set()
    f.summarize()
    f.CLOB = f.all_defs | f.xstores
    f.OUT = ALL & ~UNTRACKED
    return emit_function(f)


PRELUDE = ('#include "ee_rc.h"\n#include "recomp_decls.h"\n\n')


def write_if_changed(path, content):
    if os.path.isfile(path):
        with open(path, "r", encoding="utf-8") as f:
            if f.read() == content:
                return
    with open(path, "w", encoding="utf-8", newline="\n") as f:
        f.write(content)


def main():
    with open(ELF_PATH, "rb") as f:
        elf = f.read()
    with open(ANALYSIS_PATH, "r", encoding="utf-8") as f:
        analysis = json.load(f)
    text_sec = analysis["sections"][".text"]
    text_base = text_sec["addr"]
    text = elf[text_sec["offset"] : text_sec["offset"] + text_sec["size"]]

    prog = program_from_analysis(analysis, text, text_base)
    prog.analyze()
    emitted = [{"addr": a, "name": prog.funcs[a].name} for a in sorted(prog.funcs)]
    os.makedirs(OUT_DIR, exist_ok=True)

    # 1. Header with all declarations
    decls = ["#pragma once\n#include <setjmp.h>\n#include \"ee_ctx.h\"\n\n",
             "void moh_dispatch(EEContext *ctx, uint32_t pc);\n",
             "void moh_setjmp_register(EEContext *ctx, uint32_t guest_buf, void *host_jb);\n\n",
             f"#define RC_TEXT_BASE 0x{text_base:08X}u\n#define RC_TEXT_WORDS {len(text) // 4}u\n\n"]
    decls += [f"void {fn['name']}(EEContext *ctx);\n" for fn in emitted]
    write_if_changed(os.path.join(OUT_DIR, "recomp_decls.h"), "".join(decls))

    # 2. Chunked C files
    num_chunks = (len(emitted) + CHUNK_SIZE - 1) // CHUNK_SIZE
    spins = 0
    thunks = []
    for ci in range(num_chunks):
        parts = [PRELUDE]
        for fn in emitted[ci * CHUNK_SIZE : (ci + 1) * CHUNK_SIZE]:
            f = prog.funcs[fn["addr"]]
            parts.append(emit_function(f))
            parts.append("\n\n")
            if f.addr in prog.addressed:
                fn["name"], thunk = abi_thunk(f)
                if thunk:
                    thunks.append(fn["name"])
                    parts.append(thunk + "\n\n")
        content = "".join(parts)
        spins += content.count("moh_spin_wait(")
        write_if_changed(os.path.join(OUT_DIR, f"recomp_{ci:03d}.c"), content)
    for name in os.listdir(OUT_DIR):  # chunks of an earlier, larger output
        m = re.fullmatch(r"recomp_(\d+)\.c", name)
        if m and int(m.group(1)) >= num_chunks:
            os.remove(os.path.join(OUT_DIR, name))
    dropped = sum(len(f.drop) for f in prog.funcs.values())
    missing = set(MID_HOOKS) - {pc for f in prog.funcs.values() if not f.hle for b in f.blocks.values()
                                for pc, w in b.stmts if isinstance(w, tuple) and w[0] == "hook"}
    if missing:
        sys.exit("MID_HOOKS not reached: " + ", ".join(f"0x{a:08X}" for a in sorted(missing)))
    print(f"  {dropped:,} register saves/restores removed, {spins} wait loops, {len(thunks)} thunks")

    # 3. Sorted indirect-call dispatch table
    table_path = os.path.join(OUT_DIR, "recomp_table.c")
    with open(table_path, "w", encoding="utf-8", newline="\n") as tf:
        tf.write("#include <stdio.h>\n")
        tf.write("#include <stdlib.h>\n")
        tf.write("#include \"ee_ctx.h\"\n")
        tf.write("#include \"ee_mem.h\"\n")
        tf.write("#include \"recomp_decls.h\"\n\n")
        for t in thunks:
            tf.write(f"void {t}(EEContext *ctx);\n")
        tf.write("typedef struct { uint32_t addr; void (*fn)(EEContext *); } MohFnEntry;\n\n")
        tf.write("static const MohFnEntry g_moh_funcs[] = {\n")
        for fn in emitted:
            tf.write(f"    {{ 0x{fn['addr']:08X}u, {fn['name']} }},\n")
        tf.write("};\n\n")
        tf.write(f"static const size_t g_moh_func_count = {len(emitted)}u;\n")
        tf.write(f"static const uint32_t g_moh_text_base = 0x{text_base:08X}u;\n")
        tf.write(f"static const uint32_t g_moh_text_end = 0x{text_base + len(text):08X}u;\n\n")
        tf.write("""static int moh_is_branch_word(uint32_t w) {
    uint32_t op = w >> 26, rs = (w >> 21) & 31u, rt = (w >> 16) & 31u;
    if (op == 1) return rt <= 3u || (rt >= 0x10u && rt <= 0x13u);
    if ((op >= 2 && op <= 7) || (op >= 20 && op <= 23)) return 1;
    if (op == 0 && ((w & 0x3Fu) == 8u || (w & 0x3Fu) == 9u)) return 1;
    if (op >= 16 && op <= 18 && rs == 8u) return 1;
    return 0;
}

/* Name the recompiled function that holds addr, for unmapped-call diagnostics. */
static void moh_dispatch_describe(EEContext *ctx, const char *what, uint32_t addr) {
    if (addr < g_moh_text_base || addr >= g_moh_text_end) {
        fprintf(stderr, "  %s 0x%08X: outside .text (0x%08X..0x%08X)\\n", what, addr, g_moh_text_base, g_moh_text_end);
        return;
    }
    size_t lo = 0, hi = g_moh_func_count;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (g_moh_funcs[mid].addr <= addr) lo = mid + 1;
        else hi = mid;
    }
    if (lo == 0) {
        fprintf(stderr, "  %s 0x%08X: before the first function\\n", what, addr);
        return;
    }
    uint32_t fa = g_moh_funcs[lo - 1].addr;
    uint32_t fe = (lo < g_moh_func_count) ? g_moh_funcs[lo].addr : g_moh_text_end;
    uint32_t a = addr & ~3u;
    uint32_t w = ee_rd32(ctx, a);
    uint32_t prev = (a > g_moh_text_base) ? ee_rd32(ctx, a - 4u) : 0;
    uint32_t prev2 = (a > g_moh_text_base + 4u) ? ee_rd32(ctx, a - 8u) : 0;
    int ds = moh_is_branch_word(prev) && !moh_is_branch_word(prev2);
    fprintf(stderr, "  %s 0x%08X: inside fn_%08X+0x%X (fn size 0x%X) insn=%08X prev=%08X%s%s\\n",
            what, addr, fa, addr - fa, fe - fa, w, prev,
            ds ? " [in a delay slot: not a call target]" : "",
            (addr & 3u) ? " [misaligned]" : "");
}
""")
        by_addr = {fn["addr"]: fn["name"] for fn in emitted}
        words = len(text) // 4
        tf.write("/* One slot per instruction word of .text: RC_CALL (ee_rc.h) indexes it directly. */\n")
        tf.write(f"void (*const g_moh_fn[{words}])(EEContext *) = {{\n")
        for a in sorted(by_addr):
            tf.write(f"    [{(a - text_base) >> 2}] = {by_addr[a]},\n")
        tf.write("};\n\n")
        tf.write("""void moh_dispatch(EEContext *ctx, uint32_t pc) {
    if (pc >= g_moh_text_base && pc < g_moh_text_end && !(pc & 3u)) {
        void (*fn)(EEContext *) = g_moh_fn[(pc - g_moh_text_base) >> 2];
        if (fn) { fn(ctx); return; }
    }
    /* Fast-path for tiny unpartitioned C++ leaf virtual stubs (jr $ra + nop / li $v0, imm) */
    if (pc >= 0x0010A000u && pc < 0x004ED870u && (pc & 3u) == 0) {
        uint32_t w0 = ee_rd32(ctx, pc);
        uint32_t w1 = ee_rd32(ctx, pc + 4u);
        if (w0 == 0x03E00008u) { /* jr $ra */
            if (w1 == 0x00000000u || w1 == 0x0000102Du || w1 == 0x00001021u) {
                if (w1 != 0) ctx->r[2].u64[0] = 0;
                return;
            }
            if ((w1 & 0xFFFF0000u) == 0x24020000u) { /* addiu $v0, $zero, imm */
                ctx->r[2].s64[0] = (int64_t)(int16_t)(w1 & 0xFFFFu);
                return;
            }
        }
    }
    {
        /* MOH_DISPATCH_FALLBACK=1 (debug aid, off by default, NOT safe): skip the call with v0=0
           and keep running instead of exiting, so one run can list several bad targets. */
        static int fallback = -1;
        static int skipped = 0;
        if (fallback < 0) {
            const char *e = getenv("MOH_DISPATCH_FALLBACK");
            fallback = (e && *e && *e != '0') ? 1 : 0;
        }
        if (fallback) {
            if (skipped < 64)
                fprintf(stderr, "[MOH] DISPATCH_FALLBACK: skipped unmapped call 0x%08X (ra=0x%08X)\\n",
                        pc, ctx->r[31].u32[0]);
            skipped++;
            ctx->r[2].u64[0] = 0;
            return;
        }
    }
    fprintf(stderr, "[MOH] FATAL: unmapped indirect call target 0x%08X (ra=0x%08X)\\n",
            pc, ctx->r[31].u32[0]);
    moh_dispatch_describe(ctx, "target", pc);
    moh_dispatch_describe(ctx, "caller", ctx->r[31].u32[0] - 8u);
    if (pc >= g_moh_text_base && pc < g_moh_text_end && (pc & 3u) == 0)
        fprintf(stderr, "  hint: if 0x%08X is a real entry, add it to tools/extra_entries.txt and rerun "
                        "analyze_elf.py, recomp.py, build.py\\n", pc);
    else
        fprintf(stderr, "  hint: target is not code in .text: a corrupt function pointer, not a missing entry\\n");
    for (int i = 0; i < 32; i++)
        fprintf(stderr, "  r%-2d=0x%08X%s", i, ctx->r[i].u32[0], (i % 4 == 3) ? "\\n" : "");
    {
        static const int dump_regs[] = { 4, 16, 17, 18, 19, 20, 21, 22, 23 };
        for (size_t k = 0; k < sizeof(dump_regs) / sizeof(dump_regs[0]); k++) {
            uint32_t a = ctx->r[dump_regs[k]].u32[0] & ~3u;
            if (a < 0x00100000u || a >= 0x02000000u) continue;
            fprintf(stderr, "  mem[r%d=0x%08X]:", dump_regs[k], a);
            for (int w = 0; w < 32; w++)
                fprintf(stderr, "%s%08X", (w % 8 == 0) ? "\\n    " : " ", ee_rd32(ctx, a + (uint32_t)w * 4u));
            fprintf(stderr, "\\n");
        }
    }
    {
        extern void moh_write_crash_log(const char *, uint32_t, uint32_t, void *, uint64_t);
        moh_write_crash_log("UNMAPPED_INDIRECT_CALL", pc, 0, 0, 0);
    }
    fflush(stderr);
    exit(2);
}
""")

    print(f"Recompiled {len(emitted):,} functions into {num_chunks} C files + recomp_table.c in {OUT_DIR}")


if __name__ == "__main__":
    main()
