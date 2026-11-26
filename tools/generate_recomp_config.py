#!/usr/bin/env python3
"""Analyze extracted/default.pe and generate wakfu_switch_tables.toml & wakfu_recomp.toml."""

from __future__ import annotations

import bisect
import struct
import sys
from pathlib import Path


TEXT_START = 0x82100000
TEXT_CODE_END = 0x82624DCC  # start of import thunks at tail of .text
PDATA_OFF = 0x0DE600
PDATA_SIZE = 0x015F48

# Millicode & CRT helpers verified in extracted/default.pe
MILLICODE = {
    "savegprlr_14_address": 0x823D6FA0,
    "restgprlr_14_address": 0x823D6FF0,
    "savefpr_14_address": 0x823D7050,
    "restfpr_14_address": 0x823D709C,
    "savevmx_14_address": 0x823D70F0,
    "restvmx_14_address": 0x823D7388,
    "savevmx_64_address": 0x823D7184,
    "restvmx_64_address": 0x823D741C,
    "setjmp_address": 0x823DDD80,
    "longjmp_address": 0x823DE330,
}

SETJMP_FUNC = (0x823DDD80, 0x2CC)


def sign16(x: int) -> int:
    return x - 0x10000 if (x & 0x8000) else x


def main() -> int:
    pe = Path("extracted/default.pe").read_bytes()

    def u32(va: int) -> int:
        off = va - 0x82000000
        return struct.unpack(">I", pe[off : off + 4])[0]

    def u16(va: int) -> int:
        off = va - 0x82000000
        return struct.unpack(">H", pe[off : off + 2])[0]

    def u8(va: int) -> int:
        return pe[va - 0x82000000]

    # 1. Load .pdata intervals and EH handler headers
    pdata_ranges: list[tuple[int, int]] = []
    eh_headers: set[int] = set()
    for i in range(PDATA_SIZE // 8):
        bva, raw = struct.unpack(">II", pe[PDATA_OFF + i * 8 : PDATA_OFF + i * 8 + 8])
        flen = ((raw >> 8) & 0x3FFFFF) * 4
        pdata_ranges.append((bva, bva + flen))
        if raw & 0x80000000:
            hva = u32(bva - 8)
            if TEXT_START <= hva < 0x82625900:
                eh_headers.add(hva)

    pdata_ranges.sort()
    pdata_starts = [s for s, _ in pdata_ranges]

    def enclosing_pdata(va: int) -> tuple[int, int] | None:
        idx = bisect.bisect_right(pdata_starts, va) - 1
        if idx >= 0 and pdata_ranges[idx][0] <= va < pdata_ranges[idx][1]:
            return pdata_ranges[idx]
        return None

    # Collect all direct `bl` targets inside .text for leaf-function boundary detection
    bl_targets: set[int] = set()
    for va in range(TEXT_START, TEXT_CODE_END, 4):
        w = u32(va)
        if (w & 0xFC000003) == 0x48000001:  # bl
            li = w & 0x03FFFFFC
            if li & 0x02000000:
                li -= 0x04000000
            t = (va + li) & 0xFFFFFFFF
            if TEXT_START <= t < TEXT_CODE_END:
                bl_targets.add(t)

    # 2. Recover all switch tables
    switches: list[dict] = []
    unresolved_switches: list[str] = []

    for va in range(TEXT_START, TEXT_CODE_END, 4):
        if u32(va) != 0x4E800420:  # bctr
            continue

        bctr_va = va
        pfn = enclosing_pdata(bctr_va)
        func_floor = pfn[0] if pfn else TEXT_START
        win_start = max(func_floor, bctr_va - 80 * 4)
        win = [(a, u32(a)) for a in range(win_start, bctr_va, 4)]

        # Indexed load within last 10 insns before bctr
        idx_loads = [
            (a, ins) for a, ins in win[-10:]
            if (ins & 0xFC0007FE) in (0x7C00002E, 0x7C0000AE, 0x7C00022E)
        ]
        has_mulli = any((ins >> 26) == 7 for _, ins in win[-8:])
        has_lis_82 = any((ins & 0xFC00FF00) == 0x3C008200 for _, ins in win[-12:])
        if not idx_loads or has_mulli or not has_lis_82:
            continue

        load_va, load_ins = idx_loads[-1]
        xop = (load_ins >> 1) & 0x3FF  # 23=lwzx, 87=lbzx, 279=lhzx
        ra = (load_ins >> 16) & 0x1F
        rb = (load_ins >> 11) & 0x1F
        load_rt = (load_ins >> 21) & 0x1F

        # Determine index register and table/base addresses from instructions around load_va
        reg_hi: dict[int, int] = {}
        reg_val: dict[int, int] = {}
        shift_after_load = 0
        idx_reg: int | None = None

        # Check rlwinm right before load_va that produces ra or rb (lwzx/lhzx scale)
        for a, ins in reversed(win):
            if a >= load_va:
                continue
            if load_va - a > 24:
                break
            if (ins >> 26) == 21:  # rlwinm rA, rS, SH, MB, ME
                dst = (ins >> 16) & 0x1F
                src = (ins >> 21) & 0x1F
                sh = (ins >> 11) & 0x1F
                if dst in (ra, rb) and ((xop == 23 and sh == 2) or (xop == 279 and sh == 1)):
                    idx_reg = src
                    break

        for a, ins in win:
            if a < load_va - 40:
                continue
            op = ins >> 26
            rt = (ins >> 21) & 0x1F
            rai = (ins >> 16) & 0x1F
            if a < load_va:
                if op == 15 and rai == 0:
                    reg_hi[rt] = (ins & 0xFFFF) << 16
                elif op == 14 and rai in reg_hi:
                    reg_val[rt] = (reg_hi[rai] + sign16(ins & 0xFFFF)) & 0xFFFFFFFF
            elif op == 21 and a > load_va:
                shift_after_load = (ins >> 11) & 0x1F

        # Table base is whichever of (ra, rb) received a lis+addi address in [0x82000000..0x82625900)
        tbl_reg = ra if ra in reg_val else (rb if rb in reg_val else None)
        if tbl_reg is None:
            unresolved_switches.append(f"0x{bctr_va:08X} (no tbl_reg)")
            continue
        tbl_addr = reg_val[tbl_reg]
        if tbl_addr < 0x82000000 or tbl_addr >= 0x82625900:
            continue

        if idx_reg is None:
            # lbzx uses unscaled index in the other register of (ra, rb)
            idx_reg = rb if tbl_reg == ra else ra

        # Second address after load_va (for lbzx / lhzx base offset)
        base_add = None
        if xop in (87, 279):
            hi2: dict[int, int] = {}
            val2: dict[int, int] = {}
            for a, ins in win:
                if a <= load_va:
                    continue
                op = ins >> 26
                rt = (ins >> 21) & 0x1F
                rai = (ins >> 16) & 0x1F
                if op == 15 and rai == 0:
                    hi2[rt] = (ins & 0xFFFF) << 16
                elif op == 14 and rai in hi2:
                    val2[rt] = (hi2[rai] + sign16(ins & 0xFFFF)) & 0xFFFFFFFF
            if val2:
                base_add = list(val2.values())[-1]
            if base_add is None:
                unresolved_switches.append(f"0x{bctr_va:08X} (no base_add)")
                continue

        # Find cmpwi/cmplwi on idx_reg (or on an earlier alias if copied via mr/rlwinm)
        bound_count: int | None = None
        search_regs = {idx_reg}
        for a, ins in reversed(win):
            if a >= load_va:
                continue
            op = ins >> 26
            if op == 21 and ((ins >> 16) & 0x1F) in search_regs:
                search_regs.add((ins >> 21) & 0x1F)
            elif op == 31 and ((ins >> 1) & 0x3FF) == 444:
                # or rA, rS, rB (mr when rS == rB)
                mr_dst = (ins >> 16) & 0x1F
                mr_src = (ins >> 21) & 0x1F
                mr_rb = (ins >> 11) & 0x1F
                if mr_src == mr_rb and mr_dst in search_regs:
                    search_regs.add(mr_src)

        for a, ins in reversed(win):
            if a >= load_va:
                continue
            op = ins >> 26
            if op in (10, 11) and ((ins >> 16) & 0x1F) in search_regs:
                imm = ins & 0xFFFF
                if imm < 1024:
                    bound_count = imm + 1
                    break

        labels: list[int] = []
        elem_size = {23: 4, 87: 1, 279: 2}[xop]
        inline_table_end = 0

        if bound_count is not None:
            for k in range(bound_count):
                if xop == 23:
                    tgt = u32(tbl_addr + k * 4)
                elif xop == 87:
                    tgt = (base_add + (u8(tbl_addr + k) << shift_after_load)) & 0xFFFFFFFF
                else:
                    tgt = (base_add + (u16(tbl_addr + k * 2) << shift_after_load)) & 0xFFFFFFFF
                labels.append(tgt)
        elif xop == 23 and tbl_addr == bctr_va + 4:
            # Inline lwzx table whose entries point immediately after the table
            min_tgt = 0xFFFFFFFF
            cur_va = tbl_addr
            while cur_va < min_tgt and len(labels) < 1024:
                tgt = u32(cur_va)
                if not (TEXT_START <= tgt < TEXT_CODE_END):
                    break
                labels.append(tgt)
                min_tgt = min(min_tgt, tgt)
                cur_va += 4
        else:
            unresolved_switches.append(f"0x{bctr_va:08X} (no bound, xop={xop}, tbl=0x{tbl_addr:08X})")
            continue

        if not labels or any(not (TEXT_START <= l < TEXT_CODE_END) for l in labels):
            unresolved_switches.append(f"0x{bctr_va:08X} (invalid label)")
            continue

        if tbl_addr == bctr_va + 4:
            raw_end = tbl_addr + len(labels) * elem_size
            inline_table_end = (raw_end + 3) & ~3
            # Never skip past the earliest code label following bctr
            post_labels = [l for l in labels if l >= tbl_addr]
            if post_labels:
                inline_table_end = min(inline_table_end, min(post_labels))

        switches.append({
            "base": bctr_va,
            "r": idx_reg,
            "table_end": inline_table_end,
            "labels": labels,
            "tbl_addr": tbl_addr,
        })

    if unresolved_switches:
        raise RuntimeError(f"Unresolved switch tables: {unresolved_switches}")

    # 3. Compute exact non-.pdata leaf function definitions for switch tables outside .pdata
    # Pointer-referenced leaf functions in .pdata gaps (never called via direct `bl`)
    PTR_LEAF_FUNCTIONS: dict[int, int] = {
        0x8225ADF8: 0x20,  # .rdata:0x82048C58 indirect virtual dispatch leaf
        0x824BAB88: 0x48,  # qsort comparator loaded via lis+addi at 0x824BF6EC
    }
    extra_functions: dict[int, int] = {SETJMP_FUNC[0]: SETJMP_FUNC[1], 0x822F3998: 0x25C, **PTR_LEAF_FUNCTIONS}
    boundary_targets: set[int] = bl_targets | set(PTR_LEAF_FUNCTIONS.keys())
    gaps_handled: set[tuple[int, int]] = set()

    for sw in switches:
        bctr_va = sw["base"]
        if enclosing_pdata(bctr_va) is not None:
            continue

        idx = bisect.bisect_right(pdata_starts, bctr_va) - 1
        gap_start = pdata_ranges[idx][1] if idx >= 0 else TEXT_START
        gap_end = pdata_ranges[idx + 1][0] if idx + 1 < len(pdata_ranges) else TEXT_CODE_END

        # If gap has internal non-zero bl_targets or zeros separating functions, find exact sub-function
        all_pts = [bctr_va] + sw["labels"]
        min_pt = min(all_pts)
        max_pt = max(all_pts)

        # Start: latest boundary (bl_target or byte after 0x00000000 / blr) <= min_pt within gap
        fn_start = gap_start
        for a in range(gap_start, min_pt + 4, 4):
            if a in bl_targets and a <= min_pt:
                fn_start = max(fn_start, a)
        # Also trim leading 0x00000000 padding
        while fn_start < min_pt and u32(fn_start) == 0:
            fn_start += 4
        # Check if an earlier blr + padding precedes fn_start
        for a in range(min_pt - 4, gap_start - 4, -4):
            w = u32(a)
            if w == 0 or w == 0x4E800020:  # 0 or blr belonging to previous leaf
                # Only treat as boundary if not targeted by any label in sw
                cand = a + 4
                if cand <= min_pt and all(l >= cand for l in sw["labels"]) and cand > fn_start:
                    # Wait: blr could be an early return inside this same function if a label jumps after it!
                    # Safe boundary if previous word is 0x00000000 OR cand is a bl_target.
                    if w == 0 or cand in bl_targets:
                        fn_start = cand
                        break

        # End: walk forward from max(max_pt, sw["table_end"]) up to gap_end until next bl_target or trailing 0 or gap_end
        fn_end = max(max_pt + 4, sw["table_end"])
        cur = fn_end - 4
        while cur < gap_end:
            if cur >= fn_end and (cur in boundary_targets or u32(cur) == 0):
                break
            w = u32(cur)
            cur += 4
            fn_end = max(fn_end, cur)
            # Stop right after unconditional blr/b if we are past max_pt and no label jumps further inside gap
            if cur > max_pt and w in (0x4E800020,) and all(l < cur for l in sw["labels"]):
                # Check if next instruction belongs to another sub-function (e.g. gap 0x825A91D0)
                if cur < gap_end and (cur in boundary_targets or u32(cur) == 0):
                    break
                # Also check if there is another switch in the same gap starting >= cur
                next_sw = [s["base"] for s in switches if gap_start <= s["base"] < gap_end and s["base"] >= cur]
                if next_sw and cur >= fn_end - 4:
                    # Peek: if current function is purely tiny return stubs ending in blr, break once past max_pt
                    if cur in [l + 8 for l in sw["labels"] if l >= sw["base"]]:
                        break
        # Trim trailing zeros
        while fn_end > fn_start and u32(fn_end - 4) == 0:
            fn_end -= 4

        extra_functions[fn_start] = max(extra_functions.get(fn_start, 0), fn_end - fn_start)

    # Check if any extra_functions overlap each other
    sorted_extras = sorted(extra_functions.items())
    for k in range(len(sorted_extras) - 1):
        a1, s1 = sorted_extras[k]
        a2, s2 = sorted_extras[k + 1]
        if a1 + s1 > a2:
            raise RuntimeError(f"Overlapping extra functions: 0x{a1:08X}+0x{s1:X} vs 0x{a2:08X}+0x{s2:X}")

    # 4. Write tools/wakfu_switch_tables.toml
    sw_lines = ["# Auto-generated by tools/generate_recomp_config.py"]
    for sw in sorted(switches, key=lambda x: x["base"]):
        sw_lines.append("")
        sw_lines.append("[[switch]]")
        sw_lines.append(f"base = 0x{sw['base']:08X}")
        sw_lines.append(f"r = {sw['r']}")
        if sw["table_end"] > 0:
            sw_lines.append(f"table_end = 0x{sw['table_end']:08X}")
        sw_lines.append("labels = [")
        for lbl in sw["labels"]:
            sw_lines.append(f"    0x{lbl:08X},")
        sw_lines.append("]")

    Path("tools/wakfu_switch_tables.toml").write_text("\n".join(sw_lines) + "\n", encoding="utf-8")

    # 5. Write tools/wakfu_recomp.toml
    cfg_lines = [
        "[main]",
        'file_path = "../extracted/default.xex"',
        'out_directory_path = "../src/recomp/generated"',
        'switch_table_file_path = "wakfu_switch_tables.toml"',
        "",
        "skip_lr = true",
        "skip_msr = true",
        "ctr_as_local = true",
        "xer_as_local = true",
        "reserved_as_local = true",
        "cr_as_local = true",
        "non_argument_as_local = false",
        "non_volatile_as_local = false",
        "",
    ]
    for k, v in MILLICODE.items():
        cfg_lines.append(f"{k} = 0x{v:08X}")

    cfg_lines.append("")
    cfg_lines.append("functions = [")
    for addr, sz in sorted_extras:
        cfg_lines.append(f"    {{ address = 0x{addr:08X}, size = 0x{sz:X} }},")
    cfg_lines.append("]")

    cfg_lines.append("")
    cfg_lines.append("invalid_instructions = [")
    cfg_lines.append("    { data = 0x00000000, size = 4 },")
    for hva in sorted(eh_headers):
        cfg_lines.append(f"    {{ data = 0x{hva:08X}, size = 8 }},")
    cfg_lines.append("]")
    cfg_lines.append("")

    Path("tools/wakfu_recomp.toml").write_text("\n".join(cfg_lines), encoding="utf-8")

    print(
        f"Config generated: {len(switches)} switch tables "
        f"({sum(1 for s in switches if s['table_end'] > 0)} inline), "
        f"{len(sorted_extras)} extra functions, {len(eh_headers)} EH header patterns"
    )
    return 0


if __name__ == "__main__":
    sys.exit(main())
