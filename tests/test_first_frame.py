#!/usr/bin/env python3
"""CTest integration test: capture first non-empty Vulkan frame with validation active."""

import argparse
import os
from pathlib import Path
import struct
import subprocess
import sys
import zlib


def decode_png_rgba(path: Path) -> tuple[int, int, bytes]:
    raw = path.read_bytes()
    if len(raw) < 33 or raw[:8] != b"\x89PNG\r\n\x1a\n":
        raise AssertionError(f"Invalid PNG signature in {path}")

    pos = 8
    width = 0
    height = 0
    bit_depth = 0
    color_type = 0
    idat_parts: list[bytes] = []
    saw_ihdr = False
    saw_iend = False

    while pos + 12 <= len(raw):
        length, ctype = struct.unpack(">I4s", raw[pos : pos + 8])
        data_start = pos + 8
        data_end = data_start + length
        if data_end + 4 > len(raw):
            raise AssertionError(f"Truncated PNG chunk {ctype!r}")
        data = raw[data_start:data_end]
        (crc_got,) = struct.unpack(">I", raw[data_end : data_end + 4])
        crc_exp = zlib.crc32(ctype + data) & 0xFFFFFFFF
        if crc_got != crc_exp:
            raise AssertionError(f"CRC mismatch in chunk {ctype!r}: got={crc_got:#x} exp={crc_exp:#x}")

        if ctype == b"IHDR":
            width, height, bit_depth, color_type, comp, filt, interlace = struct.unpack(">IIBBBBB", data)
            if comp != 0 or filt != 0 or interlace != 0:
                raise AssertionError(f"Unsupported PNG IHDR flags ({comp}, {filt}, {interlace})")
            saw_ihdr = True
        elif ctype == b"IDAT":
            idat_parts.append(data)
        elif ctype == b"IEND":
            saw_iend = True
            break
        pos = data_end + 4

    if not saw_ihdr or not saw_iend or not idat_parts:
        raise AssertionError("Missing required IHDR/IDAT/IEND PNG chunks")
    if bit_depth != 8 or color_type != 6:
        raise AssertionError(f"Expected 8-bit RGBA PNG (depth=8, type=6), got depth={bit_depth}, type={color_type}")

    decompressed = zlib.decompress(b"".join(idat_parts))
    bpp = 4
    stride = width * bpp
    expected_len = height * (1 + stride)
    if len(decompressed) != expected_len:
        raise AssertionError(f"Unexpected decompressed PNG payload len={len(decompressed)} exp={expected_len}")

    pixels = bytearray(height * stride)
    prev_row = bytearray(stride)

    def paeth(a: int, b: int, c: int) -> int:
        p = a + b - c
        pa = abs(p - a)
        pb = abs(p - b)
        pc = abs(p - c)
        if pa <= pb and pa <= pc:
            return a
        if pb <= pc:
            return b
        return c

    in_off = 0
    for y in range(height):
        ftype = decompressed[in_off]
        in_off += 1
        row = bytearray(decompressed[in_off : in_off + stride])
        in_off += stride

        if ftype == 1:
            for i in range(bpp, stride):
                row[i] = (row[i] + row[i - bpp]) & 0xFF
        elif ftype == 2:
            for i in range(stride):
                row[i] = (row[i] + prev_row[i]) & 0xFF
        elif ftype == 3:
            for i in range(stride):
                a = row[i - bpp] if i >= bpp else 0
                b = prev_row[i]
                row[i] = (row[i] + ((a + b) >> 1)) & 0xFF
        elif ftype == 4:
            for i in range(stride):
                a = row[i - bpp] if i >= bpp else 0
                b = prev_row[i]
                c = prev_row[i - bpp] if i >= bpp else 0
                row[i] = (row[i] + paeth(a, b, c)) & 0xFF
        elif ftype != 0:
            raise AssertionError(f"Unsupported PNG row filter {ftype}")

        out_off = y * stride
        pixels[out_off : out_off + stride] = row
        prev_row = row

    return width, height, bytes(pixels)


def main() -> int:
    parser = argparse.ArgumentParser(description="Verify Vulkan validated first frame capture")
    parser.add_argument("--exe", required=True, help="Path to wakfu_recomp.exe")
    parser.add_argument("--out", required=True, help="Output PNG path")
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

    cmd = [
        sys.executable,
        args.timeout_runner,
        "--timeout",
        "25",
        "--",
        args.exe,
        "--gpu",
        "--vk-validation",
        "--wait-non-empty",
        "--capture-frame",
        "1",
        str(out_path),
        "--max-frames",
        "60",
    ]
    res = subprocess.run(cmd, env=env, capture_output=True, text=True, timeout=30)
    combined = (res.stdout or "") + (res.stderr or "")
    if res.returncode != 0:
        print(combined, file=sys.stderr)
        print(f"[FAIL] test_first_frame: wakfu_recomp exited with code {res.returncode}", file=sys.stderr)
        return 1

    if "Vulkan validation summary: errors=0, warnings=0" not in combined:
        print(combined, file=sys.stderr)
        print("[FAIL] Missing zero-error/zero-warning Vulkan validation summary", file=sys.stderr)
        return 1

    if "[ERR" in combined and "VK-VAL" in combined:
        print(combined, file=sys.stderr)
        print("[FAIL] Vulkan validation messages detected", file=sys.stderr)
        return 1

    if not out_path.is_file():
        print(f"[FAIL] Capture file was not written: {out_path}", file=sys.stderr)
        return 1

    w, h, rgba = decode_png_rgba(out_path)
    if w != 1280 or h != 720:
        print(f"[FAIL] Unexpected frame dimensions {w}x{h} (expected 1280x720)", file=sys.stderr)
        return 1

    mv = memoryview(rgba)
    non_black = 0
    colors: set[int] = set()
    # Sample every pixel cleanly via 32-bit view
    words = struct.unpack(f"<{w * h}I", mv)
    for px in words:
        if (px & 0x00FFFFFF) != 0:
            non_black += 1
        colors.add(px)

    if non_black < 10000 or len(colors) < 16:
        print(
            f"[FAIL] Captured frame appears empty/uniform (non_black={non_black}, unique_colors={len(colors)})",
            file=sys.stderr,
        )
        return 1

    print(f"[PASS] render_first_frame: {w}x{h} PNG, non_black={non_black}/{w * h}, unique_colors={len(colors)}, vk_validation=0/0")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
