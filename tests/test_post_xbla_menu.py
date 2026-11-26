#!/usr/bin/env python3
"""CTest integration test: capture post-XBLA menu frame with Vulkan validation active."""

import argparse
import os
from pathlib import Path
import struct
import subprocess
import sys

from test_first_frame import decode_png_rgba


def main() -> int:
    parser = argparse.ArgumentParser(description="Verify Vulkan validated post-XBLA menu frame capture")
    parser.add_argument("--exe", required=True, help="Path to wakfu_recomp.exe")
    parser.add_argument("--out", required=True, help="Output PNG path")
    parser.add_argument(
        "--frame",
        type=int,
        default=45000,
        help="Frame index to capture after ESRB, XBLA, and Logo.wmv transitions",
    )
    parser.add_argument(
        "--timeout-runner",
        default=str(Path(__file__).resolve().parent.parent / "tools" / "run_with_timeout.py"),
        help="Path to run_with_timeout.py",
    )
    args = parser.parse_args()

    out_path = Path(args.out)
    out_path.parent.mkdir(parents=True, exist_ok=True)
    if out_path.exists():
        out_path.unlink()

    env = os.environ.copy()
    env["WAKFU_VK_VALIDATION"] = "1"
    env.pop("VK_ADD_LAYER_PATH", None)
    env.pop("WAKFU_GPU_TRACE", None)
    env.pop("WAKFU_DUMP_MISSED_SHADERS", None)

    cmd = [
        sys.executable,
        args.timeout_runner,
        "--timeout",
        "25",
        "--",
        args.exe,
        "--gpu",
        "--hide-window",
        "--vk-validation",
        "--capture-frame",
        str(args.frame),
        str(out_path),
        "--max-frames",
        str(args.frame),
    ]
    res = subprocess.run(cmd, env=env, capture_output=True, text=True, timeout=30)
    combined = (res.stdout or "") + (res.stderr or "")
    if res.returncode != 0:
        print(combined, file=sys.stderr)
        print(f"[FAIL] test_post_xbla_menu: wakfu_recomp exited with code {res.returncode}", file=sys.stderr)
        return 1

    if "Vulkan validation summary: errors=0, warnings=0" not in combined:
        print(combined, file=sys.stderr)
        print("[FAIL] Missing zero-error/zero-warning Vulkan validation summary", file=sys.stderr)
        return 1

    if "[ERR" in combined and "VK-VAL" in combined:
        print(combined, file=sys.stderr)
        print("[FAIL] Vulkan validation messages detected", file=sys.stderr)
        return 1

    if "Shader miss" in combined:
        print(combined, file=sys.stderr)
        print("[FAIL] Shader miss warning detected during post-XBLA transition", file=sys.stderr)
        return 1

    if not out_path.is_file():
        print(f"[FAIL] Capture file was not written: {out_path}", file=sys.stderr)
        return 1

    w, h, rgba = decode_png_rgba(out_path)
    if w != 1280 or h != 720:
        print(f"[FAIL] Unexpected frame dimensions {w}x{h} (expected 1280x720)", file=sys.stderr)
        return 1

    non_black = 0
    colors: set[int] = set()
    words = struct.unpack(f"<{w * h}I", memoryview(rgba))
    for px in words:
        if (px & 0x00FFFFFF) != 0:
            non_black += 1
        colors.add(px)

    if non_black < 50000 or len(colors) < 500:
        print(
            f"[FAIL] Post-XBLA menu frame insufficient content (non_black={non_black}, unique_colors={len(colors)})",
            file=sys.stderr,
        )
        return 1

    print(
        f"[PASS] render_post_xbla_menu: {w}x{h} PNG (frame={args.frame}), "
        f"non_black={non_black}/{w * h}, unique_colors={len(colors)}, vk_validation=0/0"
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
