#!/usr/bin/env python3
"""Generate src/kernel/import_table.inc from extracted/xex_analysis.json."""

from __future__ import annotations

import json
import sys
from pathlib import Path


def main() -> int:
    analysis_path = Path("extracted/xex_analysis.json")
    out_path = Path("src/kernel/import_table.inc")
    data = json.loads(analysis_path.read_text(encoding="utf-8"))

    xkrnl_funcs = [
        item for item in data["imports"]["xboxkrnl.exe"]
        if item.get("thunk_va") is not None
    ]
    xam_funcs = [
        item for item in data["imports"]["xam.xex"]
        if item.get("thunk_va") is not None
    ]

    xkrnl_funcs.sort(key=lambda x: x["ordinal"])
    xam_funcs.sort(key=lambda x: x["ordinal"])

    lines: list[str] = [
        "// Auto-generated from extracted/xex_analysis.json by tools/generate_import_inc.py",
        "#ifndef WAKFU_XBOXKRNL_FUNC",
        "#define WAKFU_XBOXKRNL_FUNC(ordinal, name, iat_va, thunk_va)",
        "#endif",
        "#ifndef WAKFU_XAM_FUNC",
        "#define WAKFU_XAM_FUNC(ordinal, name, iat_va, thunk_va)",
        "#endif",
        "",
        f"// xboxkrnl.exe ({len(xkrnl_funcs)} function imports)",
    ]

    for item in xkrnl_funcs:
        lines.append(
            f"WAKFU_XBOXKRNL_FUNC({item['ordinal']}, {item['name']}, {item['iat_va']}U, {item['thunk_va']}U)"
        )

    lines.append("")
    lines.append(f"// xam.xex ({len(xam_funcs)} function imports)")
    for item in xam_funcs:
        lines.append(
            f"WAKFU_XAM_FUNC({item['ordinal']}, {item['name']}, {item['iat_va']}U, {item['thunk_va']}U)"
        )

    lines.extend([
        "",
        "#undef WAKFU_XBOXKRNL_FUNC",
        "#undef WAKFU_XAM_FUNC",
        "",
    ])

    out_path.parent.mkdir(parents=True, exist_ok=True)
    out_path.write_text("\n".join(lines), encoding="utf-8")
    print(f"Generated {out_path}: {len(xkrnl_funcs)} xboxkrnl + {len(xam_funcs)} xam = {len(xkrnl_funcs) + len(xam_funcs)} function imports")
    return 0


if __name__ == "__main__":
    sys.exit(main())

