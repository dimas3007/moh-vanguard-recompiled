"""Analyze MOH5RDVD.ELF to discover all function boundaries, indirect targets,
jump tables, and EE syscall stubs.

Outputs build/analysis/functions.json for tools/recomp.py.
"""
import json
import os
import struct
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
ELF_PATH = os.path.join(ROOT, "build", "extracted", "MOH5RDVD.ELF")
OUT_DIR = os.path.join(ROOT, "build", "analysis")

SYSCALL_NAMES = {
    0x01: "ResetEE", 0x02: "SetGsCrt", 0x04: "Exit", 0x06: "LoadExecPS2", 0x07: "ExecPS2",
    0x10: "AddIntcHandler", 0x11: "RemoveIntcHandler",
    0x12: "AddDmacHandler", 0x13: "RemoveDmacHandler",
    0x14: "_EnableIntc", 0x15: "_DisableIntc", 0x16: "_EnableDmac", 0x17: "_DisableDmac",
    0x18: "_SetAlarm", 0x19: "_ReleaseAlarm",
    0x20: "CreateThread", 0x21: "DeleteThread", 0x22: "StartThread", 0x23: "ExitThread",
    0x24: "ExitDeleteThread", 0x25: "TerminateThread", 0x29: "ChangeThreadPriority",
    0x2B: "RotateThreadReadyQueue", 0x2D: "ReleaseWaitThread", 0x2F: "GetThreadId",
    0x30: "ReferThreadStatus", 0x32: "SleepThread", 0x33: "WakeupThread",
    0x35: "CancelWakeupThread", 0x37: "SuspendThread", 0x39: "ResumeThread",
    0x3C: "SetupThread", 0x3D: "SetupHeap", 0x3E: "EndOfHeap",
    0x40: "CreateSema", 0x41: "DeleteSema", 0x42: "SignalSema", 0x44: "WaitSema",
    0x45: "PollSema", 0x47: "ReferSemaStatus", 0x4A: "SetOsdConfigParam",
    0x4B: "GetOsdConfigParam", 0x5A: "kCopy", 0x5B: "kCopyBytes", 0x64: "FlushCache",
    0x70: "GsGetIMR", 0x71: "GsPutIMR", 0x73: "SetVSyncFlag", 0x74: "SetSyscall",
    0x76: "SifDmaStat", 0x77: "SifSetDma", 0x78: "SifSetDChain",
    0x79: "SifSetReg", 0x7A: "SifGetReg", 0x7B: "ExecOSD", 0x7C: "Deci2Call",
    0x7E: "MachineType", 0x7F: "GetMemorySize",
}


def parse_elf(data):
    if data[:4] != b"\x7fELF":
        raise RuntimeError("Not an ELF file")
    (
        e_type, e_machine, e_version, e_entry, e_phoff, e_shoff, e_flags,
        e_ehsize, e_phentsize, e_phnum, e_shentsize, e_shnum, e_shstrndx,
    ) = struct.unpack("<HHIIIIIHHHHHH", data[16:52])

    shstr_off = e_shoff + e_shstrndx * e_shentsize
    sf = struct.unpack("<I", data[shstr_off + 16 : shstr_off + 20])[0]
    ss = struct.unpack("<I", data[shstr_off + 20 : shstr_off + 24])[0]
    shstr = data[sf : sf + ss]

    sections = {}
    for i in range(e_shnum):
        o = e_shoff + i * e_shentsize
        sh_name, sh_type, sh_flags, sh_addr, sh_offset, sh_size = struct.unpack("<IIIIII", data[o : o + 24])
        name = shstr[sh_name : shstr.find(b"\x00", sh_name)].decode("ascii", errors="replace")
        if name:
            sections[name] = {
                "addr": sh_addr,
                "offset": sh_offset,
                "size": sh_size,
                "type": sh_type,
            }

    # .reginfo holds initial $gp at offset +20
    gp_val = 0
    if ".reginfo" in sections:
        ri_off = sections[".reginfo"]["offset"]
        gp_val = struct.unpack("<I", data[ri_off + 20 : ri_off + 24])[0]

    return e_entry, gp_val, sections


def main():
    if not os.path.isfile(ELF_PATH):
        print(f"ERROR: {ELF_PATH} not found. Run tools/extract_iso.py first.", file=sys.stderr)
        sys.exit(1)

    with open(ELF_PATH, "rb") as f:
        data = f.read()

    entry, gp_val, sections = parse_elf(data)
    text_sec = sections[".text"]
    text_base = text_sec["addr"]
    text_end = text_base + text_sec["size"]
    text = data[text_sec["offset"] : text_sec["offset"] + text_sec["size"]]

    print(f"MOH5RDVD.ELF: entry=0x{entry:08X}, gp=0x{gp_val:08X}, .text=0x{text_base:08X}..0x{text_end:08X}")

    func_starts = set()
    func_starts.add(text_base)
    func_starts.add(entry)
    func_names = {entry: "moh_entry"}

    def word_at(addr):
        return struct.unpack_from("<I", text, addr - text_base)[0]

    def is_branch_insn(w):
        op = w >> 26
        if op in (1, 2, 3, 4, 5, 6, 7, 20, 21, 22, 23):
            return op != 1 or ((w >> 16) & 31) in (0, 1, 2, 3, 0x10, 0x11, 0x12, 0x13)
        if op == 0 and (w & 0x3F) in (8, 9):  # jr / jalr
            return True
        if op in (16, 17, 18) and ((w >> 21) & 31) == 8:  # bc0/bc1/bc2
            return True
        return False

    def in_delay_slot(addr):
        # recomp.py gives a branch at the end of a function the delay slot that follows it, so a
        # function must never start in a delay slot (it would split `jr $ra; addiu $sp,..` apart).
        if addr - 4 < text_base or not is_branch_insn(word_at(addr - 4)):
            return False
        return not (addr - 8 >= text_base and is_branch_insn(word_at(addr - 8)))

    # 0. Compute intra-function branch spans so heuristics NEVER split a function in half!
    # Any conditional branch from pc -> tgt means addresses strictly inside (min(pc,tgt), max(pc,tgt)]
    # belong to the same function and must not be treated as heuristic function starts.
    raw_spans = []
    for i in range(0, len(text), 4):
        w = struct.unpack_from("<I", text, i)[0]
        op = w >> 26
        rs = (w >> 21) & 31
        rt = (w >> 16) & 31
        is_cond = (
            op in (4, 5, 6, 7, 20, 21, 22, 23)
            or (op == 1 and rt in (0, 1, 2, 3))
            or (op in (16, 17, 18) and rs == 8 and rt in (0, 1, 2, 3))
        )
        if is_cond:
            imm = w & 0xFFFF
            if imm >= 0x8000:
                imm -= 0x10000
            pc = text_base + i
            tgt = (pc + 4 + (imm << 2)) & 0xFFFFFFFF
            if text_base <= tgt < text_end and abs(tgt - pc) < 0x10000:
                lo, hi = (pc, tgt) if pc < tgt else (tgt, pc)
                raw_spans.append((lo, hi))
    raw_spans.sort()
    merged_spans = []
    for lo, hi in raw_spans:
        if merged_spans and lo <= merged_spans[-1][1]:
            if hi > merged_spans[-1][1]:
                merged_spans[-1] = (merged_spans[-1][0], hi)
        else:
            merged_spans.append((lo, hi))

    import bisect
    span_starts = [s[0] for s in merged_spans]

    def inside_branch_span(addr):
        idx = bisect.bisect_right(span_starts, addr) - 1
        if idx >= 0:
            lo, hi = merged_spans[idx]
            return lo < addr <= hi
        return False

    # 1. Direct JAL targets (and tail-call J targets that land right after jr $ra + pad)
    jal_targets = set()
    j_targets = set()
    for i in range(0, len(text), 4):
        w = struct.unpack_from("<I", text, i)[0]
        op = w >> 26
        if op == 3:  # JAL
            tgt = ((text_base + i + 4) & 0xF0000000) | ((w & 0x03FFFFFF) << 2)
            if text_base <= tgt < text_end:
                jal_targets.add(tgt)
        elif op == 2:  # J
            tgt = ((text_base + i + 4) & 0xF0000000) | ((w & 0x03FFFFFF) << 2)
            if text_base <= tgt < text_end:
                j_targets.add(tgt)
    func_starts |= jal_targets
    print(f"  JAL targets discovered         : {len(jal_targets):,}")

    # 2. Syscall stubs (addiu $v1, $zero, imm; syscall)
    syscall_addrs = {}
    for i in range(0, len(text) - 8, 4):
        w = struct.unpack_from("<I", text, i)[0]
        if w == 0x0000000C:  # syscall
            prev = struct.unpack_from("<I", text, i - 4)[0] if i >= 4 else 0
            if (prev & 0xFFFF0000) == 0x24030000:
                imm = prev & 0xFFFF
                addr = text_base + i - 4
                func_starts.add(addr)
                if imm >= 0x8000:
                    num = 0x10000 - imm
                    sname = f"sys_i_{SYSCALL_NAMES.get(num, f'0x{num:02X}')}_{addr:08X}"
                else:
                    sname = f"sys_{SYSCALL_NAMES.get(imm, f'0x{imm:02X}')}_{addr:08X}"
                syscall_addrs[addr] = (imm, sname)
    print(f"  EE syscall stubs discovered    : {len(syscall_addrs):,}")

    # 3. Function pointers in .data and .rodata (vtables, callbacks)
    # Filter: 4-byte aligned value inside .text whose instruction looks like a real function start
    # (either already a jal target, or starts with addiu $sp,-N, or follows jr $ra + delay slot + optional nops)
    def looks_like_func_start(addr):
        off = addr - text_base
        if off == 0:
            return True
        w = struct.unpack_from("<I", text, off)[0]
        # addiu $sp, $sp, -N (at +0 or +4 when GCC schedules 1 insn before prologue)
        if (w & 0xFFFF8000) == 0x27BD8000:
            return True
        if off + 4 < len(text) and (struct.unpack_from("<I", text, off + 4)[0] & 0xFFFF8000) == 0x27BD8000:
            return True
        # Check if preceded by nop padding or jr $ra + delay slot
        if off >= 8:
            prev1 = struct.unpack_from("<I", text, off - 4)[0]
            prev2 = struct.unpack_from("<I", text, off - 8)[0]
            if prev2 == 0x03E00008:  # jr $ra + delay slot
                return True
            if prev1 == 0x00000000:  # nop alignment pad before function
                # walk back past nops to see if preceded by jr $ra (+ delay slot)
                p = off - 4
                while p >= 8 and struct.unpack_from("<I", text, p)[0] == 0:
                    p -= 4
                if (
                    struct.unpack_from("<I", text, p)[0] == 0x03E00008
                    or (p >= 4 and struct.unpack_from("<I", text, p - 4)[0] == 0x03E00008)
                    or (p >= 8 and struct.unpack_from("<I", text, p - 8)[0] == 0x03E00008)
                ):
                    return True
        return False

    data_fptrs = set()
    for sec_name in (".data", ".rodata"):
        if sec_name not in sections:
            continue
        s = sections[sec_name]
        blob = data[s["offset"] : s["offset"] + s["size"]]
        for o in range(0, len(blob) - 3, 4):
            val = struct.unpack_from("<I", blob, o)[0]
            if (val & 3) == 0 and text_base <= val < text_end:
                # .data holds vtables, .ctors/.dtors, and callbacks (never switch jump tables).
                # .rodata holds switch jump tables, so filter .rodata with looks_like_func_start.
                if not inside_branch_span(val) and (sec_name == ".data" or val in jal_targets or looks_like_func_start(val)):
                    data_fptrs.add(val)
    func_starts |= data_fptrs
    print(f"  Data/vtable func ptrs found    : {len(data_fptrs):,}")

    # 3b. Tail-call J targets that look like function starts
    tail_j = {t for t in j_targets if t not in func_starts and not inside_branch_span(t) and looks_like_func_start(t)}
    func_starts |= tail_j
    print(f"  Tail-call J targets found      : {len(tail_j):,}")

    # 3c. Code-loaded function pointers / callbacks (lui + addiu/ori into .text)
    lui_ptrs = set()
    code_addrs = set()  # every text address some code computes, whatever it looks like
    for i in range(0, len(text) - 4, 4):
        w = struct.unpack_from("<I", text, i)[0]
        if (w >> 26) == 0x0F:  # lui
            rt = (w >> 16) & 31
            hi = (w & 0xFFFF) << 16
            if not (0x00100000 <= hi <= 0x004F0000):
                continue
            for j in range(1, 7):
                if i + j * 4 >= len(text):
                    break
                w2 = struct.unpack_from("<I", text, i + j * 4)[0]
                op2 = w2 >> 26
                rs2 = (w2 >> 21) & 31
                rt2 = (w2 >> 16) & 31
                if op2 == 0x09 and rs2 == rt:
                    lo = w2 & 0xFFFF
                    if lo >= 0x8000:
                        lo -= 0x10000
                    addr = (hi + lo) & 0xFFFFFFFF
                    code_addrs.add(addr)
                    if (addr & 3) == 0 and text_base <= addr < text_end and not inside_branch_span(addr) and looks_like_func_start(addr):
                        lui_ptrs.add(addr)
                    if rt2 == rt:
                        break
                elif op2 == 0x0D and rs2 == rt:
                    addr = hi | (w2 & 0xFFFF)
                    code_addrs.add(addr)
                    if (addr & 3) == 0 and text_base <= addr < text_end and not inside_branch_span(addr) and looks_like_func_start(addr):
                        lui_ptrs.add(addr)
                    if rt2 == rt:
                        break
                elif rt2 == rt and op2 in (0x0F, 0x20, 0x21, 0x23, 0x24, 0x25, 0x27):
                    break
    lui_new = lui_ptrs - func_starts
    func_starts |= lui_new
    print(f"  Code-loaded callbacks found    : {len(lui_new):,}")

    # 4. Also detect functions that start with addiu $sp, $sp, -N right after a jr $ra + delay slot (tail-called / unreferenced)
    prologue_starts = set()
    for i in range(8, len(text), 4):
        w = struct.unpack_from("<I", text, i)[0]
        if (w & 0xFFFF8000) == 0x27BD8000:
            addr = text_base + i
            if addr not in func_starts and not inside_branch_span(addr) and looks_like_func_start(addr):
                # ensure previous instruction isn't a branch (in case addiu $sp is a delay slot)
                prev = struct.unpack_from("<I", text, i - 4)[0]
                op = prev >> 26
                if op not in (1, 2, 3, 4, 5, 6, 7, 17, 20, 21, 22, 23):
                    prologue_starts.add(addr)
    func_starts |= prologue_starts
    print(f"  Extra prologue starts found    : {len(prologue_starts):,}")

    # 5. Post-return boundaries: the first non-nop instruction after `jr $ra` + delay slot starts
    # a function unless a branch spans over it. This catches GCC prologues that schedule an
    # instruction (often `lui`) before `addiu $sp,$sp,-N`, where step 4 would split one insn late.
    # Splitting is safe: a function that runs off its end tail-calls the next one.
    post_ret = set()
    for i in range(0, len(text) - 8, 4):
        if struct.unpack_from("<I", text, i)[0] != 0x03E00008:  # jr $ra
            continue
        o = i + 8
        while o < len(text) and struct.unpack_from("<I", text, o)[0] == 0:
            o += 4
        if o >= len(text):
            continue
        addr = text_base + o
        if addr not in func_starts and not inside_branch_span(addr):
            post_ret.add(addr)
    func_starts |= post_ret
    print(f"  Post-return starts found       : {len(post_ret):,}")

    # 5b. Post-padding boundaries: the first non-nop after a nop that is not a delay slot, outside
    # any branch span. Catches leaf functions reached only through runtime-computed pointers that
    # follow dead-stripped fragments (e.g. 0x00415F78 after `addiu $sp,$sp,0x470; nop`).
    BRANCH_OPS = (1, 2, 3, 4, 5, 6, 7, 20, 21, 22, 23)
    def is_branch_word(w):
        op = w >> 26
        if op in BRANCH_OPS:
            return True
        if op == 0 and (w & 0x3F) in (8, 9):  # jr / jalr
            return True
        if op in (16, 17, 18) and ((w >> 21) & 31) == 8:  # bc0/bc1/bc2
            return True
        return False
    post_pad = set()
    for i in range(4, len(text) - 4, 4):
        if struct.unpack_from("<I", text, i)[0] != 0:
            continue
        if is_branch_word(struct.unpack_from("<I", text, i - 4)[0]):
            continue  # nop in a delay slot
        o = i + 4
        while o < len(text) and struct.unpack_from("<I", text, o)[0] == 0:
            o += 4
        if o >= len(text):
            continue
        addr = text_base + o
        if addr not in func_starts and not inside_branch_span(addr):
            post_pad.add(addr)
    func_starts |= post_pad
    print(f"  Post-padding starts found      : {len(post_pad):,}")

    # 6. Entries found at runtime ([MOH] unmapped indirect call target), one hex address per line.
    extra_path = os.path.join(ROOT, "tools", "extra_entries.txt")
    extra = set()
    if os.path.isfile(extra_path):
        with open(extra_path, "r", encoding="utf-8") as ef:
            for line in ef:
                line = line.split("#", 1)[0].strip()
                if line:
                    a = int(line, 16)
                    if text_base <= a < text_end and (a & 3) == 0:
                        extra.add(a)
    func_starts |= extra
    print(f"  Extra runtime entries          : {len(extra):,}")

    # 7. Drop heuristic starts that sit in a branch delay slot. They come from .data words that
    # happen to point into .text (UTF-16 text, fixed-point tables) and would cut the delay slot off
    # the branch before them. JAL targets, syscall stubs and runtime entries are kept as they are.
    keep = jal_targets | set(syscall_addrs) | extra | {text_base, entry}
    ds_drop = {a for a in func_starts if a not in keep and in_delay_slot(a)}
    func_starts -= ds_drop
    print(f"  Delay-slot starts dropped      : {len(ds_drop):,}")

    # 8. Close the partition: every static j/branch target and every jump-table target that lands
    # outside the function holding the jump must be a function entry, else recomp.py emits
    # moh_dispatch() on an address that is not in the dispatch table ("unmapped indirect call").
    def jump_tables():
        """Yield (jr_pc, [targets]) for `jr rX` fed by `lw rX, lo(rB)` with rB = idx + table."""
        sections_rw = [sections[n] for n in (".rodata", ".data") if n in sections]

        def rd_data(a):
            for s in sections_rw:
                if s["addr"] <= a < s["addr"] + s["size"] - 3:
                    return struct.unpack_from("<I", data, s["offset"] + a - s["addr"])[0]
            return None

        found, unresolved = [], []
        starts = sorted(jal_targets)
        for pc in range(text_base, text_end, 4):
            w = word_at(pc)
            if not ((w >> 26) == 0 and (w & 0x3F) == 8) or ((w >> 21) & 31) == 31:
                continue
            rs = (w >> 21) & 31
            i = bisect.bisect_right(starts, pc)
            fs = starts[i - 1] if i else text_base
            consts, tbl, bound = {}, None, None
            for q in range(max(text_base, pc - 96), pc, 4):
                x = word_at(q)
                op, xs, xt, xd = x >> 26, (x >> 21) & 31, (x >> 16) & 31, (x >> 11) & 31
                lo = (x & 0xFFFF) - 0x10000 if x & 0x8000 else x & 0xFFFF
                if op == 0x09 and xs not in consts and xs != 29:
                    # The compiler moves the lui of a table address out of loops: the last lui of
                    # this register since the start of the function will do, if the result is a table.
                    for b in range(q - 4, fs - 4, -4):
                        y = word_at(b)
                        if (y >> 26) == 0x0F and ((y >> 16) & 31) == xs:
                            t = rd_data((((y & 0xFFFF) << 16) + lo) & 0xFFFFFFFF)
                            if t is not None and not (t & 3) and fs <= t < fs + 0x10000:
                                consts[xs] = (y & 0xFFFF) << 16
                            break
                if op == 0x0F:  # lui
                    consts[xt] = (x & 0xFFFF) << 16
                elif op == 0x09 and xs in consts:  # addiu on a constant or on (index + constant)
                    v = consts[xs]
                    consts[xt] = ("idx", (v[1] + lo) & 0xFFFFFFFF) if isinstance(v, tuple) else (v + lo) & 0xFFFFFFFF
                elif op == 0 and (x & 0x3F) in (0x21, 0x2D) and (isinstance(consts.get(xs), int) or isinstance(consts.get(xt), int)):
                    consts[xd] = ("idx", consts[xs] if isinstance(consts.get(xs), int) else consts[xt])
                elif op == 0x23 and xt == rs and isinstance(consts.get(xs), tuple):
                    tbl = (consts[xs][1] + lo) & 0xFFFFFFFF
                    consts.pop(xt, None)
                else:
                    if op == 0x0B:  # sltiu: the bound check
                        bound = x & 0xFFFF
                    if op in (0, 0x1C):
                        consts.pop(xd, None)
                    elif op in (0x08, 0x0A, 0x0B, 0x0C, 0x0D, 0x0E, 0x18, 0x19, 0x1A, 0x1B, 0x1E,
                                0x20, 0x21, 0x22, 0x23, 0x24, 0x25, 0x26, 0x27, 0x37):
                        consts.pop(xt, None)
            if tbl is not None:
                found.append((pc, tbl, bound if bound and bound <= 4096 else 0))
            else:
                unresolved.append(pc)
        # The sltiu found above may belong to another test (the compiler can put the bound check in
        # an earlier block). So a table goes on past `bound` while its words still point into the
        # function around the jump, up to the next table.
        if unresolved:
            print(f"  Computed jumps without a table : {len(unresolved):,} (" + " ".join(f"{a:X}" for a in unresolved[:60]) + ")")
        bases = {t for _, t, _ in found}
        for pc, tbl, bound in found:
            i = bisect.bisect_right(starts, pc)
            fs = starts[i - 1] if i else text_base
            fe = starts[i] if i < len(starts) else text_end
            tgts = []
            for k in range(4096):
                if k and tbl + 4 * k in bases:
                    break
                v = rd_data(tbl + 4 * k)
                if v is None or (v & 3) or not (text_base <= v < text_end) or abs(v - pc) > 0x40000:
                    break
                if k >= bound and bound and not fs <= v < fe:
                    break
                tgts.append(v)
            if tgts:
                yield pc, tgts

    tables = list(jump_tables())
    closure_added = set()
    for _ in range(16):
        order = sorted(func_starts)

        def fn_range(a):
            k = bisect.bisect_right(order, a) - 1
            return order[k], (order[k + 1] if k + 1 < len(order) else text_end)

        add = set()
        for k, start in enumerate(order):
            end = order[k + 1] if k + 1 < len(order) else text_end
            pc = start
            while pc < end:  # same walk as recomp.py: delay slots are skipped
                w = word_at(pc)
                if not is_branch_insn(w):
                    pc += 4
                    continue
                op = w >> 26
                tgt = None
                if op == 2:  # j (jal targets are entries already)
                    tgt = ((pc + 4) & 0xF0000000) | ((w & 0x03FFFFFF) << 2)
                elif not (op == 0 or op == 3):
                    imm = w & 0xFFFF
                    tgt = (pc + 4 + ((imm - 0x10000 if imm & 0x8000 else imm) << 2)) & 0xFFFFFFFF
                if tgt is not None and text_base <= tgt < text_end and not (start <= tgt < end) and tgt not in func_starts:
                    add.add(tgt)
                pc += 8
        for jr_pc, tgts in tables:
            s, e = fn_range(jr_pc)
            add |= {t for t in tgts if not (s <= t < e) and t not in func_starts}
        add = {a for a in add if not in_delay_slot(a)}
        if not add:
            break
        func_starts |= add
        closure_added |= add
    print(f"  Jump tables found              : {len(tables):,}")
    print(f"  Out-of-function jump targets   : {len(closure_added):,}")

    addressed = data_fptrs | lui_ptrs | extra | set(syscall_addrs) | {entry} | (code_addrs & func_starts)
    for name in (".rodata", ".data"):
        rodata = sections.get(name)
        if not rodata:
            continue
        blob = data[rodata["offset"] : rodata["offset"] + rodata["size"]]
        in_tables = {t for _, tg in tables for t in tg}
        for o in range(0, len(blob) - 3, 4):
            val = struct.unpack_from("<I", blob, o)[0]
            if val in func_starts and val not in in_tables:
                addressed.add(val)
    addressed |= tail_j  # reached by j: keep them as entries

    sorted_starts = sorted(func_starts)
    functions = []
    for idx, start in enumerate(sorted_starts):
        end = sorted_starts[idx + 1] if idx + 1 < len(sorted_starts) else text_end
        # Trim trailing zero/nop padding only if needed? Keep exact range so internal branches never miss.
        name = func_names.get(start, f"fn_{start:08X}")
        functions.append({
            "addr": start,
            "end": end,
            "size": end - start,
            "name": name,
            "is_indirect": start in data_fptrs or start == entry,
            # direct: target of a jal. addressed: its address is stored or loaded somewhere, so it
            # can be called through a pointer. Neither: a guess (recomp.py emits it only when no
            # other function runs through it).
            "direct": start in jal_targets,
            "addressed": start in addressed,
        })

    print(f"Total functions partitioned      : {len(functions):,}")

    os.makedirs(OUT_DIR, exist_ok=True)
    out = {
        "entry": entry,
        "gp": gp_val,
        "sections": sections,
        "functions": functions,
        "jump_tables": {f"0x{jr:08X}": tg for jr, tg in tables},
    }
    out_path = os.path.join(OUT_DIR, "functions.json")
    with open(out_path, "w", encoding="utf-8") as f:
        json.dump(out, f)
    print(f"Analysis written to: {out_path}")


if __name__ == "__main__":
    main()
