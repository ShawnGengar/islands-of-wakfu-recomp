#!/usr/bin/env python3
"""Extract an Xbox 360 STFS (LIVE/PIRS/CON) container into an output directory."""

from __future__ import annotations

import argparse
import os
import struct
import sys
import time
from pathlib import Path


DEFAULT_CONTAINER = Path(
    "Islands of Wakfu (World) (XBLA)/584109AA/000D0000/"
    "B3B621777223B7687094B7D47E4F67C4B5E861A558"
)
BLOCK_SIZE = 0x1000
L0_GROUP = 0xAA
L1_GROUP = 0x70E4
L2_GROUP = 0x4AF768


def extract_stfs(container_path: Path, output_dir: Path) -> tuple[int, int, int]:
    t0 = time.perf_counter()
    if not container_path.is_file():
        raise FileNotFoundError(f"Container not found: {container_path}")

    with container_path.open("rb") as f:
        hdr = f.read(0xB000)
        magic = hdr[:4]
        if magic not in (b"LIVE", b"PIRS", b"CON "):
            raise ValueError(f"Unsupported container magic: {magic!r}")

        hdr_size = struct.unpack(">I", hdr[0x340:0x344])[0]
        base_offset = ((hdr_size + 0xFFF) // BLOCK_SIZE) * BLOCK_SIZE
        vol = hdr[0x379 : 0x379 + 0x24]
        desc_size = vol[0]
        flags = vol[2]
        ft_cnt = struct.unpack("<H", vol[3:5])[0]
        ft_start = vol[5] | (vol[6] << 8) | (vol[7] << 16)
        alloc = struct.unpack(">I", vol[0x1C:0x20])[0]
        per_t = 1 if (flags & 1) else 2
        has_l1 = alloc > L0_GROUP
        has_l2 = alloc > L1_GROUP

        def data_raw_block(b: int) -> int:
            l0 = (b // L0_GROUP) + 1
            l1 = (b // L1_GROUP) + (1 if (b >= L0_GROUP and has_l1) else 0)
            l2 = (b // L2_GROUP) + (1 if (b >= L1_GROUP and has_l2) else 0)
            return b + (l0 + l1 + l2) * per_t

        def data_block_offset(b: int) -> int:
            return base_offset + data_raw_block(b) * BLOCK_SIZE

        def next_block_in_chain(b: int) -> int:
            first_b = (b // L0_GROUP) * L0_GROUP
            ht_off = base_offset + (data_raw_block(first_b) - per_t) * BLOCK_SIZE
            f.seek(ht_off + (b % L0_GROUP) * 0x18 + 0x15)
            nb = f.read(3)
            return (nb[0] << 16) | (nb[1] << 8) | nb[2]

        def read_chain_blocks(start_b: int, max_blocks: int) -> bytes:
            out = bytearray()
            b = start_b
            seen: set[int] = set()
            while b != 0xFFFFFF and b < alloc and b not in seen and len(seen) < max_blocks:
                seen.add(b)
                f.seek(data_block_offset(b))
                out.extend(f.read(BLOCK_SIZE))
                b = next_block_in_chain(b)
            return bytes(out)

        def write_file_data(out_file: Path, start_b: int, fsize: int, is_consec: bool) -> None:
            out_file.parent.mkdir(parents=True, exist_ok=True)
            if fsize == 0:
                out_file.write_bytes(b"")
                return

            total_blocks = (fsize + BLOCK_SIZE - 1) // BLOCK_SIZE
            remaining_bytes = fsize
            b = start_b

            with out_file.open("wb") as wf:
                if is_consec:
                    rem_blocks = total_blocks
                    while rem_blocks > 0:
                        if b >= alloc:
                            raise ValueError(f"Block {b} out of range for {out_file}")
                        l0_rem = L0_GROUP - (b % L0_GROUP)
                        chunk_blocks = min(rem_blocks, l0_rem)
                        f.seek(data_block_offset(b))
                        to_read = min(chunk_blocks * BLOCK_SIZE, remaining_bytes)
                        data = f.read(to_read)
                        if len(data) != to_read:
                            raise IOError(f"Short read at block {b} for {out_file}")
                        wf.write(data)
                        remaining_bytes -= to_read
                        rem_blocks -= chunk_blocks
                        b += chunk_blocks
                else:
                    seen: set[int] = set()
                    while remaining_bytes > 0 and b != 0xFFFFFF and b < alloc:
                        if b in seen:
                            raise ValueError(f"Cycle in block chain at {b} for {out_file}")
                        seen.add(b)
                        f.seek(data_block_offset(b))
                        to_read = min(BLOCK_SIZE, remaining_bytes)
                        wf.write(f.read(to_read))
                        remaining_bytes -= to_read
                        if remaining_bytes > 0:
                            b = next_block_in_chain(b)

            if remaining_bytes != 0:
                raise IOError(f"Incomplete extraction for {out_file}: missing {remaining_bytes} B")

        ft_raw = read_chain_blocks(ft_start, ft_cnt)
        entries: list[tuple[int, str, bool, bool, int, int, int]] = []
        for idx in range(len(ft_raw) // 0x40):
            e = ft_raw[idx * 0x40 : (idx + 1) * 0x40]
            if e[0] == 0:
                break
            name_flag = e[0x28]
            name_len = name_flag & 0x3F
            is_consec = bool(name_flag & 0x40)
            is_dir = bool(name_flag & 0x80)
            name = e[:name_len].decode("ascii", errors="strict")
            start_blk = e[0x2F] | (e[0x30] << 8) | (e[0x31] << 16)
            path_ind = struct.unpack(">H", e[0x32:0x34])[0]
            fsize = struct.unpack(">I", e[0x34:0x38])[0]
            entries.append((idx, name, is_dir, is_consec, start_blk, path_ind, fsize))

        idx_map = {e[0]: e for e in entries}

        def build_rel_path(entry: tuple[int, str, bool, bool, int, int, int]) -> Path:
            parts = [entry[1]]
            p = entry[5]
            guard = 0
            while p != 0xFFFF:
                if p not in idx_map or guard > 64:
                    raise ValueError(f"Invalid path indicator {p} for {entry[1]}")
                parent = idx_map[p]
                parts.append(parent[1])
                p = parent[5]
                guard += 1
            return Path(*reversed(parts))

        output_dir.mkdir(parents=True, exist_ok=True)
        dir_count = 0
        file_count = 0
        total_bytes = 0

        for entry in entries:
            rel_path = build_rel_path(entry)
            target = output_dir / rel_path
            if entry[2]:
                target.mkdir(parents=True, exist_ok=True)
                dir_count += 1
            else:
                write_file_data(target, entry[4], entry[6], entry[3])
                file_count += 1
                total_bytes += entry[6]

    elapsed = time.perf_counter() - t0
    print(
        f"STFS extraction OK: magic={magic.decode('ascii')} desc={desc_size} "
        f"dirs={dir_count} files={file_count} bytes={total_bytes:,} time={elapsed:.2f}s"
    )
    return dir_count, file_count, total_bytes


def main() -> int:
    parser = argparse.ArgumentParser(description="Extract STFS container to extracted/")
    parser.add_argument("--input", type=Path, default=DEFAULT_CONTAINER)
    parser.add_argument("--output", type=Path, default=Path("extracted"))
    args = parser.parse_args()
    extract_stfs(args.input, args.output)
    return 0


if __name__ == "__main__":
    sys.exit(main())
