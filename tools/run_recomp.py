#!/usr/bin/env python3
"""Generate XenonRecomp TOML config and run static PPC -> C++ recompilation."""

from __future__ import annotations

import argparse
import subprocess
import sys
from pathlib import Path


ERROR_MARKERS = (
    "ERROR:",
    "with no switch table entry present",
    "Unable to decode instruction",
    "Unrecognized instruction",
    "has RC bit enabled",
)


def main() -> int:
    parser = argparse.ArgumentParser(description="Run XenonRecomp for Islands of Wakfu.")
    parser.add_argument("--regen-config", action="store_true", help="Regenerate TOML configs before recompiling.")
    args = parser.parse_args()

    toml_path = Path("tools/wakfu_recomp.toml").resolve()
    sw_path = Path("tools/wakfu_switch_tables.toml").resolve()
    if args.regen_config or not toml_path.is_file() or not sw_path.is_file():
        r = subprocess.run([sys.executable, "tools/generate_recomp_config.py"], check=False)
        if r.returncode != 0:
            return r.returncode

    recomp_exe = Path("third_party/XenonRecomp/build/XenonRecomp/XenonRecomp.exe").resolve()
    ppc_ctx_hdr = Path("third_party/XenonRecomp/XenonUtils/ppc_context.h").resolve()
    out_dir = Path("src/recomp/generated")
    out_dir.mkdir(parents=True, exist_ok=True)

    proc = subprocess.run(
        [str(recomp_exe), str(toml_path), str(ppc_ctx_hdr)],
        capture_output=True,
        text=True,
        check=False,
    )

    combined = (proc.stdout or "") + ("\n" + proc.stderr if proc.stderr else "")
    problems: list[str] = []
    for line in combined.splitlines():
        if any(m in line for m in ERROR_MARKERS):
            problems.append(line)

    shards = sorted(out_dir.glob("ppc_recomp.*.cpp"))
    for shard in shards:
        for lineno, line in enumerate(shard.read_text(encoding="utf-8", errors="replace").splitlines(), 1):
            if "// ERROR" in line:
                problems.append(f"{shard.name}:{lineno}: {line.strip()}")

    total_bytes = sum(p.stat().st_size for p in out_dir.iterdir() if p.is_file())
    print(f"XenonRecomp rc={proc.returncode}, shards={len(shards)}, generated_bytes={total_bytes:,}, issues={len(problems)}")

    if problems:
        for line in problems[:25]:
            print(f"  [ISSUE] {line}", file=sys.stderr)
        if len(problems) > 25:
            print(f"  ... ({len(problems) - 25} more issues)", file=sys.stderr)
        return 1

    return proc.returncode


if __name__ == "__main__":
    sys.exit(main())
