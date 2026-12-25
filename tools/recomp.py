"""Phase-1 MIPS R5900 -> C11 Static Recompiler for MOH5RDVD.ELF.

Reads build/extracted/MOH5RDVD.ELF and build/analysis/functions.json,
emits chunked C11 source files in build/generated/ plus an indirect-call
dispatch table (recomp_table.c).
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
    # libc longjmp: restores the guest registers saved by setjmp, then jumps back to the host
    # frame of the setjmp call site (see SETJMP_FUNCS and hle/kernel.c hle_longjmp).
    0x00472AAC: "hle_longjmp",
    # Makes a display current; hle/widescreen.c sets the 2D scale for the picture's shape.
    0x0012E618: "hle_ws_set_display",
}

# Host calls made on entry to a guest function, which then runs unchanged.
ENTRY_HOOKS = {
    # Per-frame input update of a local player: runs in gameplay only, not in menus or pause.
    # The host uses it to capture the mouse and to hand over one frame of mouse motion.
    0x001EE670: "hle_player_input_tick",
    # View angle integrators of the player: the mouse is added here.
    0x001DBB58: "hle_look_yaw",
    0x001DBEB0: "hle_look_pitch",
    # Menu input poll (front end, pause menu, dialogues).
    0x002AB4E8: "hle_menu_input_tick",
    # Widescreen (hle/widescreen.c): camera field of view.
    0x00130880: "hle_ws_fov",
    0x00130580: "hle_ws_perspective",
    0x002B2F68: "hle_ws_menu_view",
    0x00291D20: "hle_ws_hud_layout",
    0x002B0F28: "hle_ws_menu_matrix",
    0x002B1870: "hle_ws_menu_shape",
    0x002B4600: "hle_ws_menu_text",
    0x00317780: "hle_ws_movie_text",
    0x0013AA90: "hle_ws_poly",
}

# Host calls made before the instruction at an address inside a function (not in a delay slot).
MID_HOOKS = {
    # 2D element layout: position from the screen anchor known, offset not yet added.
    0x00291FD8: "hle_ws_hud_anchor",
    # Scripted on-screen text: absolute X just multiplied by the 2D scale.
    0x002505D8: "hle_ws_script_text",
    0x002506BC: "hle_ws_script_text",
    # Flash text: baseline offset, measured width.
    0x002B4494: "hle_ws_menu_text_base",
    0x002B454C: "hle_ws_menu_text_width",
    # Movie start: scale and offset of the picture known. $s4 = 1 for the menu's backdrop.
    0x002C054C: "hle_ws_movie_place",
    # Cinematic bars: height in $s0.
    0x002A5DC8: "hle_ws_letterbox",
    # Sniper scope: texture coordinates of the scope picture.
    0x0015B0DC: "hle_ws_scope",
    0x0028DC80: "hle_ws_scope_frame",
    # Loading screen: before the picture tiles, the emblem and the progress bar are drawn.
    0x002BF290: "hle_ws_load_picture",
    0x002BF6D4: "hle_ws_load_emblem",
    0x002BF87C: "hle_ws_load_bar",
}

# libc setjmp. A recompiled function cannot resume in the middle of its C body after the guest
# longjmp, so every `jal setjmp` site also takes a host setjmp in that C frame and
# registers it for the guest jmp_buf address. Lua's luaD_rawrunprotected (0x004173F8) relies on
# this: without it a Lua error "returns" from longjmp and luaD_throw calls a NULL panic handler.
SETJMP_FUNCS = {0x00472A44}


# Debug: MOH_RECOMP_TRACE="0x0036CD04,0x0036CD50" prints registers when those instructions run.
TRACE_ADDRS = {int(a, 16) for a in os.environ.get("MOH_RECOMP_TRACE", "").split(",") if a.strip()}


def s16(x):
    return x - 0x10000 if (x & 0x8000) else x


def emit_wr_gpr(reg, expr):
    if reg == 0:
        return f"(void)({expr});"
    return f"r[{reg}].u64[0] = (uint64_t)(int64_t)({expr});"


def emit_wr_gpr_u64(reg, expr):
    if reg == 0:
        return f"(void)({expr});"
    return f"r[{reg}].u64[0] = (uint64_t)({expr});"


def emit_wr_gpr_s32(reg, expr):
    if reg == 0:
        return f"(void)({expr});"
    return f"r[{reg}].s64[0] = (int64_t)(int32_t)({expr});"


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


def translate_mmi(pc, word):
    rs, rt, rd, sa, fn = (word >> 21) & 31, (word >> 16) & 31, (word >> 11) & 31, (word >> 6) & 31, word & 63
    reg = lambda n: f"mmi_ld(ctx, {n})" if n else "_mm_setzero_si128()"
    expr = None
    if fn in MMI_SHIFTS:
        op, mask = MMI_SHIFTS[fn]
        expr = f"{op}({reg(rt)}, {sa & mask})"
    elif (fn, sa) in MMI_INLINE:
        expr = re.sub(r"\b[ST]\b", lambda m: reg(rs if m.group() == "S" else rt), MMI_INLINE[(fn, sa)])
    elif fn == 0x18:
        return f"mmi_mult1(ctx, {rd}, {rs}, {rt});"
    if expr is None:
        return f"ee_exec_mmi(ctx, 0x{pc:08X}u, 0x{word:08X}u);"
    return f"mmi_st(ctx, {rd}, {expr});" if rd else "/* mmi op to $zero */"


def translate_nonbranch(word, pc):
    """Translate a non-branch MIPS R5900 instruction to a single C statement string."""
    if word == 0:
        return "/* nop */"

    op = (word >> 26) & 0x3F
    rs = (word >> 21) & 0x1F
    rt = (word >> 16) & 0x1F
    rd = (word >> 11) & 0x1F
    sa = (word >> 6) & 0x1F
    fn = word & 0x3F
    imm = word & 0xFFFF
    simm = s16(imm)

    # SPECIAL (op == 0)
    if op == 0:
        if fn == 0x00:  # sll
            return emit_wr_gpr_s32(rd, f"(uint32_t)r[{rt}].u32[0] << {sa}")
        if fn == 0x02:  # srl
            return emit_wr_gpr_s32(rd, f"(uint32_t)r[{rt}].u32[0] >> {sa}")
        if fn == 0x03:  # sra
            return emit_wr_gpr_s32(rd, f"(int32_t)r[{rt}].s32[0] >> {sa}")
        if fn == 0x04:  # sllv
            return emit_wr_gpr_s32(rd, f"(uint32_t)r[{rt}].u32[0] << (r[{rs}].u32[0] & 31)")
        if fn == 0x06:  # srlv
            return emit_wr_gpr_s32(rd, f"(uint32_t)r[{rt}].u32[0] >> (r[{rs}].u32[0] & 31)")
        if fn == 0x07:  # srav
            return emit_wr_gpr_s32(rd, f"(int32_t)r[{rt}].s32[0] >> (r[{rs}].u32[0] & 31)")
        if fn == 0x0A:  # movz
            return f"if (r[{rt}].u64[0] == 0) {{ {emit_wr_gpr_u64(rd, f'r[{rs}].u64[0]')} }}"
        if fn == 0x0B:  # movn
            return f"if (r[{rt}].u64[0] != 0) {{ {emit_wr_gpr_u64(rd, f'r[{rs}].u64[0]')} }}"
        if fn == 0x0C:  # syscall
            return f"moh_syscall(ctx, 0x{pc:08X}u);"
        if fn == 0x0D:  # break
            return f"moh_break(ctx, 0x{pc:08X}u, 0x{(word >> 6) & 0xFFFFF:05X}u);"
        if fn == 0x0F:  # sync
            return "/* sync */"
        if fn == 0x10:  # mfhi
            return emit_wr_gpr_u64(rd, "ctx->hi")
        if fn == 0x11:  # mthi
            return f"ctx->hi = r[{rs}].u64[0];"
        if fn == 0x12:  # mflo
            return emit_wr_gpr_u64(rd, "ctx->lo")
        if fn == 0x13:  # mtlo
            return f"ctx->lo = r[{rs}].u64[0];"
        if fn == 0x14:  # dsllv
            return emit_wr_gpr_u64(rd, f"r[{rt}].u64[0] << (r[{rs}].u32[0] & 63)")
        if fn == 0x16:  # dsrlv
            return emit_wr_gpr_u64(rd, f"r[{rt}].u64[0] >> (r[{rs}].u32[0] & 63)")
        if fn == 0x17:  # dsrav
            return emit_wr_gpr_u64(rd, f"(uint64_t)(r[{rt}].s64[0] >> (r[{rs}].u32[0] & 63))")
        if fn == 0x18:  # mult (EE 3-op: optional rd gets low 32-bit sign-extended)
            w_rd = f" {emit_wr_gpr_s32(rd, '(int32_t)_p')}" if rd != 0 else ""
            return f"{{ int64_t _p = (int64_t)r[{rs}].s32[0] * (int64_t)r[{rt}].s32[0]; ctx->lo = (uint64_t)(int64_t)(int32_t)_p; ctx->hi = (uint64_t)(int64_t)(int32_t)(_p >> 32);{w_rd} }}"
        if fn == 0x19:  # multu
            w_rd = f" {emit_wr_gpr_s32(rd, '(int32_t)_p')}" if rd != 0 else ""
            return f"{{ uint64_t _p = (uint64_t)r[{rs}].u32[0] * (uint64_t)r[{rt}].u32[0]; ctx->lo = (uint64_t)(int64_t)(int32_t)_p; ctx->hi = (uint64_t)(int64_t)(int32_t)(_p >> 32);{w_rd} }}"
        if fn == 0x1A:  # div
            return f"ee_div(ctx, r[{rs}].s32[0], r[{rt}].s32[0]);"
        if fn == 0x1B:  # divu
            return f"ee_divu(ctx, r[{rs}].u32[0], r[{rt}].u32[0]);"
        if fn in (0x20, 0x21):  # add / addu
            return emit_wr_gpr_s32(rd, f"r[{rs}].u32[0] + r[{rt}].u32[0]")
        if fn in (0x22, 0x23):  # sub / subu
            return emit_wr_gpr_s32(rd, f"r[{rs}].u32[0] - r[{rt}].u32[0]")
        if fn == 0x24:  # and
            return emit_wr_gpr_u64(rd, f"r[{rs}].u64[0] & r[{rt}].u64[0]")
        if fn == 0x25:  # or
            return emit_wr_gpr_u64(rd, f"r[{rs}].u64[0] | r[{rt}].u64[0]")
        if fn == 0x26:  # xor
            return emit_wr_gpr_u64(rd, f"r[{rs}].u64[0] ^ r[{rt}].u64[0]")
        if fn == 0x27:  # nor
            return emit_wr_gpr_u64(rd, f"~(r[{rs}].u64[0] | r[{rt}].u64[0])")
        if fn == 0x28:  # mfsa
            return emit_wr_gpr_u64(rd, "ctx->sa")
        if fn == 0x29:  # mtsa
            return f"ctx->sa = r[{rs}].u32[0] & 0xF;"
        if fn == 0x2A:  # slt
            return emit_wr_gpr_u64(rd, f"(r[{rs}].s64[0] < r[{rt}].s64[0]) ? 1u : 0u")
        if fn == 0x2B:  # sltu
            return emit_wr_gpr_u64(rd, f"(r[{rs}].u64[0] < r[{rt}].u64[0]) ? 1u : 0u")
        if fn in (0x2C, 0x2D):  # dadd / daddu
            return emit_wr_gpr_u64(rd, f"r[{rs}].u64[0] + r[{rt}].u64[0]")
        if fn in (0x2E, 0x2F):  # dsub / dsubu
            return emit_wr_gpr_u64(rd, f"r[{rs}].u64[0] - r[{rt}].u64[0]")
        if fn == 0x38:  # dsll
            return emit_wr_gpr_u64(rd, f"r[{rt}].u64[0] << {sa}")
        if fn == 0x3A:  # dsrl
            return emit_wr_gpr_u64(rd, f"r[{rt}].u64[0] >> {sa}")
        if fn == 0x3B:  # dsra
            return emit_wr_gpr_u64(rd, f"(uint64_t)(r[{rt}].s64[0] >> {sa})")
        if fn == 0x3C:  # dsll32
            return emit_wr_gpr_u64(rd, f"r[{rt}].u64[0] << {sa + 32}")
        if fn == 0x3E:  # dsrl32
            return emit_wr_gpr_u64(rd, f"r[{rt}].u64[0] >> {sa + 32}")
        if fn == 0x3F:  # dsra32
            return emit_wr_gpr_u64(rd, f"(uint64_t)(r[{rt}].s64[0] >> {sa + 32})")
        return f"ee_unimpl(ctx, 0x{pc:08X}u, 0x{word:08X}u);"

    # REGIMM non-branch (mtsab / mtsah)
    if op == 0x01:
        if rt == 0x18:  # mtsab
            return f"ctx->sa = ((r[{rs}].u32[0] ^ {imm}u) & 0xF);"
        if rt == 0x19:  # mtsah
            return f"ctx->sa = (((r[{rs}].u32[0] ^ {imm}u) & 0x7) << 1);"
        return f"ee_unimpl(ctx, 0x{pc:08X}u, 0x{word:08X}u);"

    # Immediate ALU
    if op in (0x08, 0x09):  # addi / addiu
        return emit_wr_gpr_s32(rt, f"r[{rs}].u32[0] + (uint32_t)({simm})")
    if op == 0x0A:  # slti
        return emit_wr_gpr_u64(rt, f"(r[{rs}].s64[0] < (int64_t)({simm})) ? 1u : 0u")
    if op == 0x0B:  # sltiu
        return emit_wr_gpr_u64(rt, f"(r[{rs}].u64[0] < (uint64_t)(int64_t)({simm})) ? 1u : 0u")
    if op == 0x0C:  # andi
        return emit_wr_gpr_u64(rt, f"r[{rs}].u64[0] & 0x{imm:04X}u")
    if op == 0x0D:  # ori
        return emit_wr_gpr_u64(rt, f"r[{rs}].u64[0] | 0x{imm:04X}u")
    if op == 0x0E:  # xori
        return emit_wr_gpr_u64(rt, f"r[{rs}].u64[0] ^ 0x{imm:04X}u")
    if op == 0x0F:  # lui
        return emit_wr_gpr_s32(rt, f"(int32_t)(0x{imm:04X}u << 16)")
    if op in (0x18, 0x19):  # daddi / daddiu
        return emit_wr_gpr_u64(rt, f"r[{rs}].u64[0] + (uint64_t)(int64_t)({simm})")

    # COP0 (op == 0x10)
    if op == 0x10:
        return f"ee_exec_cop0(ctx, 0x{pc:08X}u, 0x{word:08X}u);"

    # COP1 FPU (op == 0x11)
    if op == 0x11:
        if rs == 0x00:  # mfc1
            return emit_wr_gpr_s32(rt, f"(int32_t)ctx->f[{rd}].u")
        if rs == 0x02:  # cfc1 (FCR16..31 read as FCR31, FCR0..15 as FCR0 = 0x2E30, like PCSX2)
            return emit_wr_gpr_s32(rt, f"(int32_t)ctx->fcr31" if rd >= 16 else "(int32_t)0x2E30")
        if rs == 0x04:  # mtc1
            return f"ctx->f[{rd}].u = r[{rt}].u32[0];"
        if rs == 0x06:  # ctc1
            return f"ctx->fcr31 = r[{rt}].u32[0];" if rd >= 16 else "/* ctc1 to read-only FCR */"
        if rs == 0x10:  # S-format: PS2 non-IEEE semantics in runtime/ee_fpu.h
            fs, ft, fd = rd, rt, sa
            s_ops = {
                0x00: f"fpu_add(ctx, {fd}, {fs}, {ft});",
                0x01: f"fpu_sub(ctx, {fd}, {fs}, {ft});",
                0x02: f"fpu_mul(ctx, {fd}, {fs}, {ft});",
                0x03: f"fpu_div(ctx, {fd}, {fs}, {ft});",
                0x04: f"fpu_sqrt(ctx, {fd}, {ft});",
                0x05: f"fpu_abs(ctx, {fd}, {fs});",
                0x06: f"ctx->f[{fd}].u = ctx->f[{fs}].u;",
                0x07: f"fpu_neg(ctx, {fd}, {fs});",
                0x16: f"fpu_rsqrt(ctx, {fd}, {fs}, {ft});",
                0x18: f"fpu_adda(ctx, {fs}, {ft});",
                0x19: f"fpu_suba(ctx, {fs}, {ft});",
                0x1A: f"fpu_mula(ctx, {fs}, {ft});",
                0x1C: f"fpu_madd(ctx, {fd}, {fs}, {ft});",
                0x1D: f"fpu_msub(ctx, {fd}, {fs}, {ft});",
                0x1E: f"fpu_madda(ctx, {fs}, {ft});",
                0x1F: f"fpu_msuba(ctx, {fs}, {ft});",
                0x24: f"fpu_cvt_w_s(ctx, {fd}, {fs});",
                0x28: f"fpu_max(ctx, {fd}, {fs}, {ft});",
                0x29: f"fpu_min(ctx, {fd}, {fs}, {ft});",
                0x30: "ctx->fcr31 &= ~0x00800000u;",  # c.f
                0x32: f"fpu_c_eq(ctx, {fs}, {ft});",
                0x34: f"fpu_c_lt(ctx, {fs}, {ft});",
                0x36: f"fpu_c_le(ctx, {fs}, {ft});",
            }
            if fn in s_ops:
                return s_ops[fn]
        if rs == 0x14 and fn == 0x20:  # cvt.s.w
            return f"fpu_cvt_s_w(ctx, {sa}, {rd});"
        return f"ee_unimpl(ctx, 0x{pc:08X}u, 0x{word:08X}u);"

    # COP2 (VU0 macro mode, op == 0x12)
    if op == 0x12:
        return f"ee_exec_cop2(ctx, 0x{pc:08X}u, 0x{word:08X}u);"

    # MMI (op == 0x1C)
    if op == 0x1C:
        return translate_mmi(pc, word)

    # Loads & Stores
    addr_expr = f"(uint32_t)(r[{rs}].u32[0] + ({simm}))"
    if op == 0x1A: return f"ee_ldl(ctx, {rt}, {addr_expr});"
    if op == 0x1B: return f"ee_ldr(ctx, {rt}, {addr_expr});"
    if op == 0x1E: return f"ee_lq(ctx, {rt}, {addr_expr});"
    if op == 0x1F: return f"ee_sq(ctx, {rt}, {addr_expr});"
    if op == 0x20: return emit_wr_gpr_s32(rt, f"(int8_t)ee_rd8(ctx, {addr_expr})")
    if op == 0x21: return emit_wr_gpr_s32(rt, f"(int16_t)ee_rd16(ctx, {addr_expr})")
    if op == 0x22: return f"ee_lwl(ctx, {rt}, {addr_expr});"
    if op == 0x23: return emit_wr_gpr_s32(rt, f"(int32_t)ee_rd32(ctx, {addr_expr})")
    if op == 0x24: return emit_wr_gpr_u64(rt, f"(uint64_t)ee_rd8(ctx, {addr_expr})")
    if op == 0x25: return emit_wr_gpr_u64(rt, f"(uint64_t)ee_rd16(ctx, {addr_expr})")
    if op == 0x26: return f"ee_lwr(ctx, {rt}, {addr_expr});"
    if op == 0x27: return emit_wr_gpr_u64(rt, f"(uint64_t)ee_rd32(ctx, {addr_expr})")
    if op == 0x28: return f"ee_wr8(ctx, {addr_expr}, r[{rt}].u8[0]);"
    if op == 0x29: return f"ee_wr16(ctx, {addr_expr}, r[{rt}].u16[0]);"
    if op == 0x2A: return f"ee_swl(ctx, {rt}, {addr_expr});"
    if op == 0x2B: return f"ee_wr32(ctx, {addr_expr}, r[{rt}].u32[0]);"
    if op == 0x2C: return f"ee_sdl(ctx, {rt}, {addr_expr});"
    if op == 0x2D: return f"ee_sdr(ctx, {rt}, {addr_expr});"
    if op == 0x2E: return f"ee_swr(ctx, {rt}, {addr_expr});"
    if op == 0x2F: return "/* cache */"
    if op == 0x31: return f"ctx->f[{rt}].u = ee_rd32(ctx, {addr_expr});"
    if op == 0x33: return "/* pref */"
    if op == 0x36: return f"ee_lqc2(ctx, {rt}, {addr_expr});"
    if op == 0x37: return emit_wr_gpr_u64(rt, f"ee_rd64(ctx, {addr_expr})")
    if op == 0x39: return f"ee_wr32(ctx, {addr_expr}, ctx->f[{rt}].u);"
    if op == 0x3E: return f"ee_sqc2(ctx, {rt}, {addr_expr});"
    if op == 0x3F: return f"ee_wr64(ctx, {addr_expr}, r[{rt}].u64[0]);"

    return f"ee_unimpl(ctx, 0x{pc:08X}u, 0x{word:08X}u);"


def classify_branch(word, pc):
    """If word is a branch/jump, return dict describing it; else None."""
    op = (word >> 26) & 0x3F
    rs = (word >> 21) & 0x1F
    rt = (word >> 16) & 0x1F
    rd = (word >> 11) & 0x1F
    fn = word & 0x3F
    imm = s16(word & 0xFFFF)

    if op == 0x00 and fn == 0x08:  # jr
        return {"kind": "jr", "rs": rs}
    if op == 0x00 and fn == 0x09:  # jalr
        return {"kind": "jalr", "rs": rs, "rd": rd}
    if op == 0x02:  # j
        tgt = ((pc + 4) & 0xF0000000) | ((word & 0x03FFFFFF) << 2)
        return {"kind": "j", "target": tgt}
    if op == 0x03:  # jal
        tgt = ((pc + 4) & 0xF0000000) | ((word & 0x03FFFFFF) << 2)
        return {"kind": "jal", "target": tgt}

    btgt = (pc + 4 + (imm << 2)) & 0xFFFFFFFF
    if op == 0x01:
        if rt == 0x00: return {"kind": "cond", "cond": f"r[{rs}].s64[0] < 0", "target": btgt, "likely": False}
        if rt == 0x01: return {"kind": "cond", "cond": f"r[{rs}].s64[0] >= 0", "target": btgt, "likely": False}
        if rt == 0x02: return {"kind": "cond", "cond": f"r[{rs}].s64[0] < 0", "target": btgt, "likely": True}
        if rt == 0x03: return {"kind": "cond", "cond": f"r[{rs}].s64[0] >= 0", "target": btgt, "likely": True}
        if rt == 0x10: return {"kind": "cond_link", "cond": f"r[{rs}].s64[0] < 0", "target": btgt, "likely": False}
        if rt == 0x11: return {"kind": "cond_link", "cond": f"r[{rs}].s64[0] >= 0", "target": btgt, "likely": False}
        if rt == 0x12: return {"kind": "cond_link", "cond": f"r[{rs}].s64[0] < 0", "target": btgt, "likely": True}
        if rt == 0x13: return {"kind": "cond_link", "cond": f"r[{rs}].s64[0] >= 0", "target": btgt, "likely": True}
    if op == 0x04: return {"kind": "cond", "cond": f"r[{rs}].u64[0] == r[{rt}].u64[0]", "target": btgt, "likely": False}
    if op == 0x05: return {"kind": "cond", "cond": f"r[{rs}].u64[0] != r[{rt}].u64[0]", "target": btgt, "likely": False}
    if op == 0x06: return {"kind": "cond", "cond": f"r[{rs}].s64[0] <= 0", "target": btgt, "likely": False}
    if op == 0x07: return {"kind": "cond", "cond": f"r[{rs}].s64[0] > 0", "target": btgt, "likely": False}
    if op == 0x14: return {"kind": "cond", "cond": f"r[{rs}].u64[0] == r[{rt}].u64[0]", "target": btgt, "likely": True}
    if op == 0x15: return {"kind": "cond", "cond": f"r[{rs}].u64[0] != r[{rt}].u64[0]", "target": btgt, "likely": True}
    if op == 0x16: return {"kind": "cond", "cond": f"r[{rs}].s64[0] <= 0", "target": btgt, "likely": True}
    if op == 0x17: return {"kind": "cond", "cond": f"r[{rs}].s64[0] > 0", "target": btgt, "likely": True}
    if op == 0x11 and rs == 0x08:  # BC1
        if rt == 0x00: return {"kind": "cond", "cond": "(ctx->fcr31 & 0x00800000u) == 0", "target": btgt, "likely": False}
        if rt == 0x01: return {"kind": "cond", "cond": "(ctx->fcr31 & 0x00800000u) != 0", "target": btgt, "likely": False}
        if rt == 0x02: return {"kind": "cond", "cond": "(ctx->fcr31 & 0x00800000u) == 0", "target": btgt, "likely": True}
        if rt == 0x03: return {"kind": "cond", "cond": "(ctx->fcr31 & 0x00800000u) != 0", "target": btgt, "likely": True}
    if op == 0x10 and rs == 0x08:  # BC0 (DMA/COP0 status)
        if rt in (0x00, 0x02): return {"kind": "cond", "cond": "ee_cop0_cond(ctx) == 0", "target": btgt, "likely": rt == 0x02}
        if rt in (0x01, 0x03): return {"kind": "cond", "cond": "ee_cop0_cond(ctx) != 0", "target": btgt, "likely": rt == 0x03}
    if op == 0x12 and rs == 0x08:  # BC2 (VU0 status)
        if rt in (0x00, 0x02): return {"kind": "cond", "cond": "ee_cop2_cond(ctx) == 0", "target": btgt, "likely": rt == 0x02}
        if rt in (0x01, 0x03): return {"kind": "cond", "cond": "ee_cop2_cond(ctx) != 0", "target": btgt, "likely": rt == 0x03}
    return None


def recompile_function(fn_info, text, text_base, known_funcs):
    start = fn_info["addr"]
    end = fn_info["end"]
    name = fn_info["name"]

    if start in HLE_OVERRIDES:
        hle_fn = HLE_OVERRIDES[start]
        return f"void {hle_fn}(EEContext *ctx);\nvoid {name}(EEContext *ctx) {{ {hle_fn}(ctx); }}"

    # First pass: collect internal branch targets & detect non-$ra jr (switch tables)
    labels = set()
    has_indirect_jr = False
    pc = start
    while pc < end:
        off = pc - text_base
        w = struct.unpack_from("<I", text, off)[0]
        br = classify_branch(w, pc)
        if br:
            if br["kind"] in ("j", "cond", "cond_link"):
                tgt = br["target"]
                if start <= tgt < end:
                    labels.add(tgt)
            elif br["kind"] == "jr" and br["rs"] != 31:
                has_indirect_jr = True
            pc += 8  # skip delay slot in target scan
        else:
            pc += 4

    # If function has an indirect jr (switch table), allow jumping to any instruction start
    if has_indirect_jr:
        pc = start
        while pc < end:
            off = pc - text_base
            w = struct.unpack_from("<I", text, off)[0]
            labels.add(pc)
            if classify_branch(w, pc):
                pc += 8
            else:
                pc += 4

    ds_split = False
    lines = [f"void {name}(EEContext *ctx) {{", "    EEU128 *r = ctx->r;"]
    if start in ENTRY_HOOKS:
        hook = ENTRY_HOOKS[start]
        lines.insert(0, f"void {hook}(EEContext *ctx);")
        lines.append(f"    {hook}(ctx);")
    if has_indirect_jr:
        lines.append("    uint32_t _jt;")

    def emit_jump_target(tgt, from_pc=None):
        if start <= tgt < end and tgt in labels:
            if from_pc is not None and tgt <= from_pc:
                return f"MOH_IRQ_POLL(); goto L_{tgt:08X};"  # loop back-edge
            return f"goto L_{tgt:08X};"
        if tgt in known_funcs:
            return f"{known_funcs[tgt]}(ctx); return;"
        return f"moh_dispatch(ctx, 0x{tgt:08X}u); return;"

    pc = start
    while pc < end:
        if pc in labels:
            lines.append(f"L_{pc:08X}:;")
        if pc in MID_HOOKS:
            lines.insert(0, f"void {MID_HOOKS[pc]}(EEContext *ctx);")
            lines.append(f"    {MID_HOOKS[pc]}(ctx);")
        if pc in TRACE_ADDRS:
            lines.append(f'    {{ extern int printf(const char *, ...); printf("[TRACE] pc=0x{pc:08X} a0=0x%08X v0=0x%08X v1=0x%08X s0=0x%08X s2=0x%08X ra=0x%08X\\n", '
                         f'r[4].u32[0], r[2].u32[0], r[3].u32[0], r[16].u32[0], r[18].u32[0], r[31].u32[0]); }}')
        off = pc - text_base
        w = struct.unpack_from("<I", text, off)[0]
        br = classify_branch(w, pc)
        if not br:
            lines.append("    " + translate_nonbranch(w, pc))
            pc += 4
            continue

        # Read delay slot. It can lie past `end` when the analysis started the next partition at
        # this delay slot (analyze_elf.py step 7 now drops such heuristic starts, but JAL targets
        # are kept, e.g. 0x0049D7C0): it still executes here, and the fallthrough continues after
        # it (see ds_split below).
        if pc + 4 < end:
            dw = struct.unpack_from("<I", text, off + 4)[0]
            dstmt = translate_nonbranch(dw, pc + 4)
        elif pc + 4 - text_base < len(text):
            dw = struct.unpack_from("<I", text, off + 4)[0]
            dstmt = translate_nonbranch(dw, pc + 4) + " /* delay slot in next partition */"
            ds_split = True
        else:
            dstmt = "/* eof delay */"

        kind = br["kind"]
        if kind == "jr":
            rs = br["rs"]
            if rs == 31:
                lines.append(f"    {dstmt}")
                lines.append("    return;")
            else:
                lines.append(f"    _jt = r[{rs}].u32[0];")
                lines.append(f"    {dstmt}")
                lines.append("    switch (_jt) {")
                for lb in sorted(labels):
                    lines.append(f"        case 0x{lb:08X}u: goto L_{lb:08X};")
                lines.append("        default: moh_dispatch(ctx, _jt); return;")
                lines.append("    }")
        elif kind == "jalr":
            rs, rd = br["rs"], br["rd"]
            lines.append("    {")
            lines.append(f"        uint32_t _tgt = r[{rs}].u32[0];")
            if rd != 0:
                lines.append(f"        r[{rd}].u64[0] = 0x{pc + 8:08X}u;")
            lines.append(f"        {dstmt}")
            lines.append("        moh_dispatch(ctx, _tgt);")
            lines.append("    }")
        elif kind == "j":
            lines.append(f"    {dstmt}")
            lines.append("    " + emit_jump_target(br["target"], pc))
        elif kind == "jal":
            tgt = br["target"]
            lines.append(f"    r[31].u64[0] = 0x{pc + 8:08X}u;")
            lines.append(f"    {dstmt}")
            if tgt in SETJMP_FUNCS:
                # Host setjmp from <setjmp.h> (mingw: SEH-unwinding longjmp). clang's
                # __builtin_setjmp/__builtin_longjmp restores a wrong frame on win64: locals read
                # after the resume are garbage (crash right after the first Lua error).
                lines.append("    {")
                lines.append("        jmp_buf _jb;")
                lines.append("        if (setjmp(_jb) == 0) {")
                lines.append("            moh_setjmp_register(ctx, r[4].u32[0], (void *)_jb);")
                lines.append(f"            {known_funcs.get(tgt, 'fn_%08X' % tgt)}(ctx);")
                lines.append("        }")
                lines.append("        r = ctx->r; /* resumed by hle_longjmp: guest registers restored */")
                lines.append("    }")
            elif tgt in known_funcs:
                lines.append(f"    {known_funcs[tgt]}(ctx);")
            else:
                lines.append(f"    moh_dispatch(ctx, 0x{tgt:08X}u);")
        elif kind in ("cond", "cond_link"):
            cond = br["cond"]
            tgt = br["target"]
            link_stmt = f"r[31].u64[0] = 0x{pc + 8:08X}u; " if kind == "cond_link" else ""
            jmp_stmt = emit_jump_target(tgt, pc)
            if br["likely"]:
                # bltzall/bgezall link even when not taken (only the delay slot is annulled)
                if link_stmt:
                    lines.append(f"    {{ int _c = ({cond}); {link_stmt}if (_c) {{ {dstmt} {jmp_stmt} }} }}")
                else:
                    lines.append(f"    if ({cond}) {{ {dstmt} {jmp_stmt} }}")
            else:
                lines.append(f"    {{ int _c = ({cond}); {link_stmt}{dstmt} if (_c) {{ {jmp_stmt} }} }}")

        # Handle rare hand-written asm where another branch targets this branch's delay slot
        if (pc + 4) in labels:
            lines.append(f"    goto L_skip_{pc + 4:08X};")
            lines.append(f"L_{pc + 4:08X}:;")
            lines.append(f"    {dstmt}")
            lines.append(f"L_skip_{pc + 4:08X}:;")

        pc += 8

    # Fallthrough to next function if control reaches end without returning. After a branch whose
    # delay slot opened the next partition, continue past that delay slot (main() adds an entry
    # at end + 4 for this).
    cont = end + 4 if ds_split else end
    if cont in known_funcs:
        lines.append(f"    {known_funcs[cont]}(ctx);")
    lines.append("}")
    return fold_zero_reg("\n".join(lines))


# $zero is never written (every GPR write skips r0), so reads of it fold to a typed constant
# instead of a load from ctx->r[0]: the compiler then drops "+ 0", "| 0" and "== 0" moves/tests.
_ZERO_TYPES = {"u64": "uint64_t", "s64": "int64_t", "u32": "uint32_t", "s32": "int32_t",
               "u16": "uint16_t", "s16": "int16_t", "u8": "uint8_t", "s8": "int8_t"}
_ZERO_RE = re.compile(r"\br\[0\]\.(u64|s64|u32|s32|u16|s16|u8|s8)\[0\](?!\s*=[^=])")


def fold_zero_reg(code):
    return _ZERO_RE.sub(lambda m: f"(({_ZERO_TYPES[m.group(1)]})0)", code)


def main():
    with open(ELF_PATH, "rb") as f:
        elf = f.read()
    with open(ANALYSIS_PATH, "r", encoding="utf-8") as f:
        analysis = json.load(f)

    text_sec = analysis["sections"][".text"]
    text_base = text_sec["addr"]
    text = elf[text_sec["offset"] : text_sec["offset"] + text_sec["size"]]
    functions = analysis["functions"]
    known_funcs = {fn["addr"]: fn["name"] for fn in functions}

    # A partition that ends with a branch whose delay slot is the first instruction of the next
    # partition continues, after that branch, at next + 4. Make sure an entry exists there.
    extra = []
    for idx, fn in enumerate(functions[:-1]):
        pc, end = fn["addr"], fn["end"]
        split = False
        while pc < end:
            if classify_branch(struct.unpack_from("<I", text, pc - text_base)[0], pc):
                split = pc + 4 >= end
                pc += 8
            else:
                pc += 4
        nxt = functions[idx + 1]
        if split and nxt["addr"] == end and end + 4 < nxt["end"] and end + 4 not in known_funcs:
            extra.append({"addr": end + 4, "end": nxt["end"], "size": nxt["end"] - end - 4,
                          "name": f"fn_{end + 4:08X}", "is_indirect": False})
    if extra:
        functions = sorted(functions + extra, key=lambda f: f["addr"])
        for fn in extra:
            known_funcs[fn["addr"]] = fn["name"]
        print(f"Added {len(extra)} continuation entries after split delay slots")

    os.makedirs(OUT_DIR, exist_ok=True)

    # 1. Header with all declarations
    decls_path = os.path.join(OUT_DIR, "recomp_decls.h")
    with open(decls_path, "w", encoding="utf-8", newline="\n") as hf:
        hf.write("#pragma once\n#include <setjmp.h>\n#include \"ee_ctx.h\"\n\n")
        hf.write("void moh_dispatch(EEContext *ctx, uint32_t pc);\n")
        hf.write("void moh_setjmp_register(EEContext *ctx, uint32_t guest_buf, void *host_jb);\n\n")
        for fn in functions:
            hf.write(f"void {fn['name']}(EEContext *ctx);\n")

    # 2. Chunked C files
    num_chunks = (len(functions) + CHUNK_SIZE - 1) // CHUNK_SIZE
    for ci in range(num_chunks):
        chunk = functions[ci * CHUNK_SIZE : (ci + 1) * CHUNK_SIZE]
        cpath = os.path.join(OUT_DIR, f"recomp_{ci:03d}.c")
        parts = [
            "#include <math.h>\n",
            "#include \"ee_ctx.h\"\n",
            "#include \"ee_mem.h\"\n",
            "#include \"ee_fpu.h\"\n",
            "#include \"ee_mmi_inline.h\"\n",
            "#include \"recomp_decls.h\"\n\n",
        ]
        for fn in chunk:
            parts.append(recompile_function(fn, text, text_base, known_funcs))
            parts.append("\n\n")
        content = "".join(parts)
        if os.path.isfile(cpath):
            with open(cpath, "r", encoding="utf-8") as oldf:
                if oldf.read() == content:
                    continue
        with open(cpath, "w", encoding="utf-8", newline="\n") as cf:
            cf.write(content)

    # 3. Sorted indirect-call dispatch table
    table_path = os.path.join(OUT_DIR, "recomp_table.c")
    with open(table_path, "w", encoding="utf-8", newline="\n") as tf:
        tf.write("#include <stdio.h>\n")
        tf.write("#include <stdlib.h>\n")
        tf.write("#include \"ee_ctx.h\"\n")
        tf.write("#include \"ee_mem.h\"\n")
        tf.write("#include \"recomp_decls.h\"\n\n")
        tf.write("typedef struct { uint32_t addr; void (*fn)(EEContext *); } MohFnEntry;\n\n")
        tf.write("static const MohFnEntry g_moh_funcs[] = {\n")
        for fn in functions:
            tf.write(f"    {{ 0x{fn['addr']:08X}u, {fn['name']} }},\n")
        tf.write("};\n\n")
        tf.write(f"static const size_t g_moh_func_count = {len(functions)}u;\n")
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
        hash_bits = max(10, (len(functions) * 2).bit_length())
        tf.write(f"#define MOH_HASH_BITS {hash_bits}u\n")
        tf.write("""/* Open-addressing hash (load <= 1/2) over g_moh_funcs, built on first use: an indirect call
 * costs one or two probes instead of a ~15-step binary search over the whole table. */
static MohFnEntry g_moh_hash[1u << MOH_HASH_BITS];
static int g_moh_hash_ready = 0;

static inline uint32_t moh_hash_slot(uint32_t pc) {
    return (uint32_t)((pc >> 2) * 0x9E3779B1u) >> (32u - MOH_HASH_BITS);
}

static void moh_hash_build(void) {
    const uint32_t mask = (1u << MOH_HASH_BITS) - 1u;
    for (size_t i = 0; i < g_moh_func_count; i++) {
        uint32_t h = moh_hash_slot(g_moh_funcs[i].addr);
        while (g_moh_hash[h].fn && g_moh_hash[h].addr != g_moh_funcs[i].addr) h = (h + 1u) & mask;
        g_moh_hash[h] = g_moh_funcs[i];
    }
    g_moh_hash_ready = 1;
}

void moh_dispatch(EEContext *ctx, uint32_t pc) {
    if (__builtin_expect(!g_moh_hash_ready, 0)) moh_hash_build();
    {
        const uint32_t mask = (1u << MOH_HASH_BITS) - 1u;
        uint32_t h = moh_hash_slot(pc);
        while (g_moh_hash[h].fn) {
            if (g_moh_hash[h].addr == pc) {
                g_moh_hash[h].fn(ctx);
                return;
            }
            h = (h + 1u) & mask;
        }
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

    print(f"Recompiled {len(functions):,} functions into {num_chunks} C files + recomp_table.c in {OUT_DIR}")


if __name__ == "__main__":
    main()
