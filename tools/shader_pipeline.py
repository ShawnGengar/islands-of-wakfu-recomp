#!/usr/bin/env python3
"""Extract, cross-validate, translate (XenosRecomp -> HLSL -> Vulkan 1.3 SPIR-V),
validate (spirv-val), and serialize all Islands of Wakfu Xenos shaders."""

from __future__ import annotations

import argparse
from concurrent.futures import ThreadPoolExecutor, as_completed
import hashlib
import json
import os
from pathlib import Path
import re
import struct
import subprocess
import sys
import xml.etree.ElementTree as ET

DXC_EXE = Path(r"C:\VulkanSDK\1.4.363.0\Bin\dxc.exe")
SPIRV_VAL_EXE = Path(r"C:\VulkanSDK\1.4.363.0\Bin\spirv-val.exe")

# Mirrors USAGE_LOCATIONS in third_party/XenosRecomp/XenosRecomp/shader_recompiler.cpp
USAGE_LOCATIONS: dict[tuple[int, int], int] = {
    (0, 0): 0,   # Position0
    (3, 0): 1,   # Normal0
    (6, 0): 2,   # Tangent0
    (7, 0): 3,   # Binormal0
    (5, 0): 4,   # TexCoord0
    (5, 1): 5,   # TexCoord1
    (5, 2): 6,   # TexCoord2
    (5, 3): 7,   # TexCoord3
    (10, 0): 8,  # Color0
    (2, 0): 9,   # BlendIndices0
    (1, 0): 10,  # BlendWeight0
    (10, 1): 11, # Color1
    (5, 4): 12,  # TexCoord4
    (5, 5): 13,  # TexCoord5
    (5, 6): 14,  # TexCoord6
    (5, 7): 15,  # TexCoord7
    (0, 1): 15,  # Position1
}

USAGE_NAMES = [
    "Position", "BlendWeight", "BlendIndices", "Normal", "PointSize",
    "TexCoord", "Tangent", "Binormal", "TessFactor", "PositionT",
    "Color", "Fog", "Depth", "Sample",
]

USAGE_SEMANTICS = [
    "POSITION", "BLENDWEIGHT", "BLENDINDICES", "NORMAL", "PSIZE",
    "TEXCOORD", "TANGENT", "BINORMAL", "TESSFACTOR", "POSITIONT",
    "COLOR", "FOG", "DEPTH", "SAMPLE",
]


def _rotl64(x: int, r: int) -> int:
    x &= 0xFFFFFFFFFFFFFFFF
    return ((x << r) | (x >> (64 - r))) & 0xFFFFFFFFFFFFFFFF


def xxh64(data: bytes, seed: int = 0) -> int:
    """Standard XXH64 hash matching C++ ShaderCache::hash_microcode."""
    p1 = 0x9E3779B185EBCA87
    p2 = 0xC2B2AE3D27D4EB4F
    p3 = 0x165667B19E3779F9
    p4 = 0x85EBCA77C2B2AE63
    p5 = 0x27D4EB2F165667C5
    m64 = 0xFFFFFFFFFFFFFFFF

    def rnd(acc: int, lane: int) -> int:
        acc = (acc + lane * p2) & m64
        acc = _rotl64(acc, 31)
        return (acc * p1) & m64

    def merge_round(acc: int, val: int) -> int:
        val = rnd(0, val)
        acc ^= val
        return ((acc * p1) + p4) & m64

    n = len(data)
    pos = 0
    if n >= 32:
        v1 = (seed + p1 + p2) & m64
        v2 = (seed + p2) & m64
        v3 = seed & m64
        v4 = (seed - p1) & m64
        limit = n - 32
        while pos <= limit:
            k1, k2, k3, k4 = struct.unpack_from("<4Q", data, pos)
            v1 = rnd(v1, k1)
            v2 = rnd(v2, k2)
            v3 = rnd(v3, k3)
            v4 = rnd(v4, k4)
            pos += 32
        h = (_rotl64(v1, 1) + _rotl64(v2, 7) + _rotl64(v3, 12) + _rotl64(v4, 18)) & m64
        h = merge_round(h, v1)
        h = merge_round(h, v2)
        h = merge_round(h, v3)
        h = merge_round(h, v4)
    else:
        h = (seed + p5) & m64

    h = (h + n) & m64
    while pos + 8 <= n:
        k1 = struct.unpack_from("<Q", data, pos)[0]
        h ^= rnd(0, k1)
        h = ((_rotl64(h, 27) * p1) + p4) & m64
        pos += 8
    while pos + 4 <= n:
        k1 = struct.unpack_from("<I", data, pos)[0]
        h ^= (k1 * p1) & m64
        h = ((_rotl64(h, 23) * p2) + p3) & m64
        pos += 4
    while pos < n:
        h ^= (data[pos] * p5) & m64
        h = (_rotl64(h, 11) * p1) & m64
        pos += 1

    h ^= h >> 33
    h = (h * p2) & m64
    h ^= h >> 29
    h = (h * p3) & m64
    h ^= h >> 32
    return h


assert xxh64(b"") == 0xEF46DB3751D8E999
assert xxh64(b"abc") == 0x44BC2CF5AD770999


def _normalize_vs_microcode_impl(ucode_be: bytes, strip_exports: bool) -> bytes:
    """Zero runtime-patched vfetch fields (and optionally stripped exports) in VS microcode."""
    n = len(ucode_be)
    if n < 12:
        return ucode_be
    buf = bytearray(ucode_be)
    cf_limit = n - (n % 12)
    off = 0
    while off + 12 <= cf_limit:
        w0, w1, w2 = struct.unpack_from(">3I", buf, off)
        cf_lo = (w0, (w1 >> 16) | ((w2 & 0xFFFF) << 16))
        cf_hi = (w1 & 0xFFFF, w2 >> 16)
        for s in range(2):
            op = (cf_hi[s] >> 12) & 0xF
            if (1 <= op <= 6) or op in (13, 14):
                addr = cf_lo[s] & 0xFFF
                if addr != 0:
                    cf_limit = min(cf_limit, addr * 12)
        off += 12

    off = 0
    while off + 12 <= cf_limit:
        w0, w1, w2 = struct.unpack_from(">3I", buf, off)
        cf_lo = (w0, (w1 >> 16) | ((w2 & 0xFFFF) << 16))
        cf_hi = (w1 & 0xFFFF, w2 >> 16)
        for s in range(2):
            op = (cf_hi[s] >> 12) & 0xF
            if not ((1 <= op <= 6) or op in (13, 14)):
                continue
            addr = cf_lo[s] & 0xFFF
            cnt = (cf_lo[s] >> 12) & 0x7
            seq = (cf_lo[s] >> 16) & 0xFFF
            for i in range(cnt):
                f_off = (addr + i) * 12
                if f_off + 12 > n:
                    continue
                is_fetch = ((seq >> (2 * i)) & 0x1) != 0
                fw0, fw1, fw2 = struct.unpack_from(">3I", buf, f_off)
                if is_fetch:
                    if (fw0 & 0x1F) == 0:  # FetchOpcode.VertexFetch
                        fw0 &= 0x0003F01F
                        fw1 &= 0x80000000
                        fw2 &= 0x80000000
                        struct.pack_into(">3I", buf, f_off, fw0, fw1, fw2)
                elif strip_exports:
                    # Normalize VS interpolator exports (e0..e15) and D3D9 stripped export NOPs
                    export_data = (fw0 >> 15) & 0x1
                    vdest = fw0 & 0x3F
                    is_alu_nop = (fw0 == 0xC8000000 and fw1 == 0 and fw2 == 0x02000000)
                    if is_alu_nop or (export_data == 1 and vdest < 16):
                        struct.pack_into(">3I", buf, f_off, 0xC8000000, 0, 0x02000000)
        off += 12
    return bytes(buf)


def normalize_vs_microcode(ucode_be: bytes) -> bytes:
    """Zero runtime-patched vfetch fields and stripped exports so patched VS resolves."""
    return _normalize_vs_microcode_impl(ucode_be, True)


def normalize_vs_vfetch_only(ucode_be: bytes) -> bytes:
    """Zero only runtime-patched vfetch fields while preserving export ALU operations."""
    return _normalize_vs_microcode_impl(ucode_be, False)


def parse_xenos_container(shader_id: str, name: str, source_kind: int, is_aux: bool,
                          guest_va: int, blob: bytes, pdb_path: str = "") -> dict:
    flags, vsize, psize, _fC, ctab_off, dtab_off, sh_off, _f1C, _f20 = struct.unpack(">9I", blob[:36])
    is_ps = (flags & 1) == 0
    stage = 1 if is_ps else 0

    sh = struct.unpack(">6I", blob[sh_off : sh_off + 24])
    ucode_phys_off = sh[0]
    ucode_size = sh[1]
    ucode = blob[vsize + ucode_phys_off : vsize + ucode_phys_off + ucode_size]
    ucode_hash = xxh64(ucode)
    container_hash = xxh64(blob)
    norm_ucode_hash = xxh64(normalize_vs_microcode(ucode)) if stage == 0 else 0
    vfetch_norm_ucode_hash = xxh64(normalize_vs_vfetch_only(ucode)) if stage == 0 else 0

    constants: list[tuple[str, int, int, int]] = []
    samplers: list[tuple[str, int, int]] = []
    if ctab_off != 0:
        ct_hdr = struct.unpack(">8I", blob[ctab_off : ctab_off + 32])
        ct_base = ctab_off + 4
        num_consts = ct_hdr[4]
        cinfo_off = ct_hdr[5]
        for i in range(num_consts):
            off = ct_base + cinfo_off + i * 20
            n_off, rset, ridx, rcnt, _resv, _tinfo, _defv = struct.unpack(">IHHHHII", blob[off : off + 20])
            end = blob.find(b"\x00", ct_base + n_off)
            cname = blob[ct_base + n_off : end].decode("ascii", errors="replace")
            if rset == 3:
                samplers.append((cname, ridx, rcnt))
            else:
                constants.append((cname, rset, ridx, rcnt))

    literals: list[tuple[int, int, int, int, int]] = []
    if dtab_off != 0:
        p = dtab_off + 20
        while True:
            w0 = struct.unpack(">I", blob[p : p + 4])[0]
            if w0 == 0:
                break
            w1 = struct.unpack(">I", blob[p + 4 : p + 8])[0]
            p += 8
            reg_base = (w0 >> 16) - (256 if is_ps else 0)
            cnt = w0 & 0xFFFF
            num_vec = (cnt + 3) // 4
            for i in range(num_vec):
                words = struct.unpack(">4I", blob[vsize + w1 + i * 16 : vsize + w1 + (i + 1) * 16])
                literals.append((reg_base + i, words[0], words[1], words[2], words[3]))

    interp_cnt = (sh[5] >> 5) & 0x1F
    ps_output_mask = 0
    vertex_attrs: list[tuple[int, int, int, int, int]] = []
    interpolators: list[tuple[int, int, int]] = []

    if is_ps:
        _f18, ps_output_mask = struct.unpack(">2I", blob[sh_off + 24 : sh_off + 32])
        for i in range(interp_cnt):
            val = struct.unpack(">I", blob[sh_off + 32 + i * 4 : sh_off + 36 + i * 4])[0]
            u_idx = val & 0xF
            usage = (val >> 4) & 0xF
            reg = (val >> 8) & 0xF
            interpolators.append((reg, usage, u_idx))
    else:
        f18, velem_cnt, _f20v = struct.unpack(">3I", blob[sh_off + 24 : sh_off + 36])
        arr_off = sh_off + 36 + f18 * 4
        for i in range(velem_cnt):
            val = struct.unpack(">I", blob[arr_off + i * 4 : arr_off + (i + 1) * 4])[0]
            addr = val & 0xFFF
            usage = (val >> 12) & 0xF
            u_idx = (val >> 16) & 0xF
            loc = USAGE_LOCATIONS.get((usage, u_idx), 0)
            container_dst_swizzle = 0x688
            if addr * 12 + 12 <= len(ucode):
                fw0, fw1 = struct.unpack_from(">2I", ucode, addr * 12)
                if (fw0 & 0x1F) == 0:
                    container_dst_swizzle = fw1 & 0xFFF
            vertex_attrs.append((addr, usage, u_idx, loc, container_dst_swizzle))
        for i in range(interp_cnt):
            val = struct.unpack(">I", blob[arr_off + (velem_cnt + i) * 4 : arr_off + (velem_cnt + i + 1) * 4])[0]
            u_idx = val & 0xF
            usage = (val >> 4) & 0xF
            interpolators.append((i, usage, u_idx))

    return {
        "id": shader_id,
        "name": name,
        "source_kind": source_kind,
        "is_aux": is_aux,
        "stage": stage,
        "guest_va": guest_va,
        "ucode_hash": ucode_hash,
        "container_hash": container_hash,
        "norm_ucode_hash": norm_ucode_hash,
        "vfetch_norm_ucode_hash": vfetch_norm_ucode_hash,
        "ucode_size": ucode_size,
        "ps_output_mask": ps_output_mask,
        "constants": constants,
        "samplers": samplers,
        "literals": literals,
        "vertex_attrs": vertex_attrs,
        "interpolators": interpolators,
        "pdb_path": pdb_path,
        "blob": blob,
    }


def collect_shaders(shaders_dir: Path, pe_path: Path, runtime_dir: Path | None = None) -> list[dict]:
    entries: list[dict] = []

    # 1. Disk shaders (57 .xpu + 17 .xvu = 74)
    disk_paths = sorted(list(shaders_dir.glob("*.xpu")) + list(shaders_dir.glob("*.xvu")))
    for p in disk_paths:
        stem = p.stem
        pdb_ext = ".xpupdb" if p.suffix.lower() == ".xpu" else ".xvupdb"
        pdb = p.with_suffix(pdb_ext)
        sid = f"disk/{p.name}"
        entries.append(
            parse_xenos_container(
                shader_id=sid,
                name=stem,
                source_kind=0,
                is_aux=False,
                guest_va=0,
                blob=p.read_bytes(),
                pdb_path=str(pdb.as_posix()) if pdb.is_file() else "",
            )
        )

    # 2. Embedded .rdata shaders in extracted/default.pe (78 primary + 7 def_off==0 aux)
    pe = pe_path.read_bytes()
    pos = 0
    while True:
        idx = pe.find(b"\x10\x2a\x11", pos)
        if idx == -1:
            break
        if idx + 36 <= len(pe):
            hdr = struct.unpack(">9I", pe[idx : idx + 36])
            flags, vsize, psize, _fC, _ctab_off, dtab_off, _sh_off, f1C, f20 = hdr
            if (
                (flags & 0xFFFFFF00) == 0x102A1100
                and vsize >= 0x24
                and psize > 0
                and vsize + psize <= len(pe) - idx
                and f1C == 0
                and f20 == 0
            ):
                va = 0x82000000 + idx
                is_primary = 0x20 <= dtab_off < vsize <= 0x20000 and psize < 0x10000
                source_kind = 1 if is_primary else 2
                sid = f"rdata/0x{va:08X}"
                entries.append(
                    parse_xenos_container(
                        shader_id=sid,
                        name=f"rdata_0x{va:08X}",
                        source_kind=source_kind,
                        is_aux=(not is_primary),
                        guest_va=va,
                        blob=pe[idx : idx + vsize + psize],
                    )
                )
                pos = idx + vsize + psize
                continue
        pos = idx + 4

    # 3. Runtime-compiled D3DXCompileShader containers (Apm/Ap3d/apb, stored as aux)
    if runtime_dir is not None and runtime_dir.is_dir():
        for p in sorted(runtime_dir.glob("*.bin")):
            entries.append(
                parse_xenos_container(
                    shader_id=f"runtime/{p.stem}",
                    name=p.stem,
                    source_kind=2,
                    is_aux=True,
                    guest_va=0,
                    blob=p.read_bytes(),
                )
            )

    return entries


def cross_validate_pdbs(entries: list[dict]) -> int:
    """Validate all 74 external .xpupdb/.xvupdb files against parsed binary tables."""
    checked = 0
    for ent in entries:
        if ent["source_kind"] != 0:
            continue
        pdb_path = Path(ent["pdb_path"])
        if not pdb_path.is_file():
            raise RuntimeError(f"Missing PDB for {ent['id']}: {pdb_path}")

        raw = pdb_path.read_bytes()
        try:
            text = raw.decode("utf-8")
        except UnicodeDecodeError:
            text = raw.decode("cp1252")

        root = ET.fromstring(text)
        sh_el = root.find(".//shaders/shader")
        if sh_el is None:
            raise RuntimeError(f"No <shader> element in {pdb_path}")

        target = sh_el.attrib.get("target", "")
        expected_stage = 1 if target.startswith("ps_") else 0
        if ent["stage"] != expected_stage:
            raise RuntimeError(f"Stage mismatch in {pdb_path}: target={target} binary_stage={ent['stage']}")

        # Build lookup maps from binary ConstantTable + VertexElements
        bin_consts: dict[tuple[int, int], tuple[str, int]] = {}
        for cname, rset, ridx, rcnt in ent["constants"]:
            bin_consts[(rset, ridx)] = (cname, rcnt)
        for sname, sidx, scnt in ent["samplers"]:
            bin_consts[(3, sidx)] = (sname, scnt)

        for c_el in sh_el.findall("./constanttable/constant"):
            reg_str = c_el.attrib["register"]
            cnt = int(c_el.attrib.get("count", "1"))
            t_el = c_el.find("type")
            pdb_name = t_el.attrib.get("name", "") if t_el is not None else ""
            prefix = reg_str[0]
            ridx = int(reg_str[1:])
            rset = {"b": 0, "i": 1, "c": 2, "s": 3}[prefix]
            if (rset, ridx) not in bin_consts:
                raise RuntimeError(
                    f"PDB constant {pdb_name} ({reg_str}) missing from binary ConstantTable in {pdb_path.name}"
                )
            bname, bcnt = bin_consts[(rset, ridx)]
            if bcnt < cnt or (pdb_name and pdb_name != bname):
                raise RuntimeError(
                    f"PDB constant mismatch in {pdb_path.name}: pdb=({pdb_name},{reg_str},{cnt}) vs bin=({bname},{bcnt})"
                )

        if ent["stage"] == 0:
            bin_vattrs = {(u, ui) for (_addr, u, ui, _loc, _swz) in ent["vertex_attrs"]}
            for vf in sh_el.findall("./VfetchInfo/vfetch"):
                sem_val = int(vf.attrib["Semantic"], 16)
                u = (sem_val >> 4) & 0xF
                ui = sem_val & 0xF
                # D3DDECLTYPE/Semantic encoding may vary if usageIndex > 0; check usage at least
                if not any(bu == u for bu, _ in bin_vattrs):
                    raise RuntimeError(
                        f"PDB vfetch Semantic=0x{sem_val:02X} missing from VS inputs in {pdb_path.name}"
                    )

        checked += 1
    return checked


def compile_one_shader(
    idx: int,
    ent: dict,
    work_dir: Path,
    xenos_exe: Path,
    common_hlsli: Path,
) -> dict:
    sub = "aux" if ent["is_aux"] else ("disk" if ent["source_kind"] == 0 else "rdata")
    stage_ext = "ps" if ent["stage"] == 1 else "vs"
    base_name = f"{idx:03d}_{ent['name']}_{ent['ucode_hash']:016x}.{stage_ext}"

    bin_path = work_dir / sub / f"{base_name}.bin"
    hlsl_path = work_dir / sub / f"{base_name}.hlsl"
    spv_path = work_dir / sub / f"{base_name}.spv"
    bin_path.parent.mkdir(parents=True, exist_ok=True)
    bin_path.write_bytes(ent["blob"])

    # 1. Xenos -> HLSL via XenosRecomp.exe
    r1 = subprocess.run(
        [str(xenos_exe), str(bin_path), str(hlsl_path), str(common_hlsli)],
        capture_output=True,
        text=True,
    )
    if r1.returncode != 0:
        raise RuntimeError(f"XenosRecomp failed on {ent['id']}:\n{r1.stdout}\n{r1.stderr}")

    hlsl_text = hlsl_path.read_text(encoding="utf-8", errors="replace")

    # Map 65x65 HeightMap chunk vertices (iPosition0.xz = 10 * k, k in 0..64) directly to exact
    # 65x65 BlendMap texel centers ((k + 0.5) / 65.0) via unused TEXCOORD1.xy, avoiding wraparound
    # and half-texel seam plateaus at 640x640 chunk boundaries.
    if ent["id"] == "disk/HeightMap.xvu":
        target_stmt = "oPos.xy += g_HalfPixelOffset * oPos.w;"
        if target_stmt not in hlsl_text:
            raise RuntimeError("HeightMap.xvu missing g_HalfPixelOffset statement")
        hlsl_text = hlsl_text.replace(
            target_stmt,
            "oTexCoord1.xy = iPosition0.xz * (1.0f / 650.0f) + (0.5f / 65.0f);\n\t" + target_stmt,
            1,
        )
        hlsl_path.write_text(hlsl_text, encoding="utf-8")
    elif ent["id"].startswith("disk/HeightMap_") and ent["stage"] == 1 and "BlendMap_Texture2DDescriptorIndex" in hlsl_text:
        new_hlsl, n_sub = re.subn(
            r"tfetch2D\(BlendMap_Texture2DDescriptorIndex,\s*BlendMap_SamplerDescriptorIndex,\s*[^,]+,\s*float2\(0,\s*0\)\)",
            "tfetch2D(BlendMap_Texture2DDescriptorIndex, BlendMap_SamplerDescriptorIndex, clamp(iTexCoord1.xy, 0.5f / 65.0f, 64.5f / 65.0f), float2(0, 0))",
            hlsl_text,
        )
        if n_sub != 1:
            raise RuntimeError(f"Expected 1 BlendMap tfetch2D in {ent['id']}, got {n_sub}")
        hlsl_text = new_hlsl
        hlsl_path.write_text(hlsl_text, encoding="utf-8")
    elif ent["id"] == "disk/DepthColorWrite.xpu":
        new_hlsl, n_sub = re.subn(
            r"(tfetch2D\([^)]*?),\s*float2\(0,\s*0\)\)",
            r"\1, float2(0.5f, 0.5f))",
            hlsl_text,
        )
        if n_sub != 2:
            raise RuntimeError(f"Expected 2 tfetch2D calls in {ent['id']}, got {n_sub}")
        hlsl_text = new_hlsl
        hlsl_path.write_text(hlsl_text, encoding="utf-8")

    main_pos = hlsl_text.find("void main(")
    hlsl_body = hlsl_text[main_pos:] if main_pos != -1 else hlsl_text
    spec_mask = 0
    if "tfetchR11G11B10(" in hlsl_body:
        spec_mask |= 1
    if "SPEC_CONSTANT_ALPHA_TEST" in hlsl_body:
        spec_mask |= 2
    uses_memexport = 1 if "flushMemExport(" in hlsl_body else 0
    uses_vfetch_raw = 1 if "vfetchRaw(" in hlsl_body else 0

    # 2. HLSL -> Vulkan 1.3 SPIR-V via dxc.exe
    dxc_cmd = [
        str(DXC_EXE),
        "-T", "ps_6_0" if ent["stage"] == 1 else "vs_6_0",
        "-E", "main",
        "-HV", "2021",
        "-all-resources-bound",
        "-spirv",
        "-fspv-target-env=vulkan1.3",
        "-fvk-use-dx-layout",
        "-Qstrip_debug",
    ]
    if ent["stage"] == 0:
        dxc_cmd.append("-fvk-invert-y")
    dxc_cmd.extend([str(hlsl_path), "-Fo", str(spv_path)])

    r2 = subprocess.run(dxc_cmd, capture_output=True, text=True)
    if r2.returncode != 0:
        raise RuntimeError(f"dxc failed on {ent['id']} ({hlsl_path}):\n{r2.stdout}\n{r2.stderr}")

    # 3. Validate SPIR-V with spirv-val.exe --target-env vulkan1.3
    r3 = subprocess.run(
        [str(SPIRV_VAL_EXE), "--target-env", "vulkan1.3", str(spv_path)],
        capture_output=True,
        text=True,
    )
    if r3.returncode != 0:
        raise RuntimeError(f"spirv-val failed on {ent['id']} ({spv_path}):\n{r3.stdout}\n{r3.stderr}")

    spv_bytes = spv_path.read_bytes()
    if len(spv_bytes) < 20 or (len(spv_bytes) % 4) != 0:
        raise RuntimeError(f"Invalid SPIR-V size {len(spv_bytes)} for {ent['id']}")

    return {
        "idx": idx,
        "spec_constants_mask": spec_mask,
        "uses_memexport": uses_memexport,
        "uses_vfetch_raw": uses_vfetch_raw,
        "hlsl_rel": hlsl_path.relative_to(work_dir).as_posix(),
        "spv_rel": spv_path.relative_to(work_dir).as_posix(),
        "spv_bytes": spv_bytes,
    }


def write_binary_cache(out_path: Path, entries: list[dict], results: dict[int, dict]) -> None:
    def write_str(buf: bytearray, s: str) -> None:
        b = s.encode("utf-8")
        buf.extend(struct.pack("<H", len(b)))
        buf.extend(b)

    primary_count = sum(1 for e in entries if not e["is_aux"])
    aux_count = sum(1 for e in entries if e["is_aux"])

    buf = bytearray()
    buf.extend(struct.pack("<4sIIII", b"WKSC", 2, primary_count, aux_count, len(entries)))

    for idx, ent in enumerate(entries):
        res = results[idx]
        spv_bytes = res["spv_bytes"]
        word_cnt = len(spv_bytes) // 4

        flags_byte = (1 if res["uses_memexport"] else 0) | (2 if res["uses_vfetch_raw"] else 0)
        buf.extend(
            struct.pack(
                "<BBBBIIIIQQQQ",
                1 if ent["is_aux"] else 0,
                ent["stage"],
                ent["source_kind"],
                flags_byte,
                ent["guest_va"],
                ent["ucode_size"],
                ent["ps_output_mask"],
                res["spec_constants_mask"],
                ent["ucode_hash"],
                ent["container_hash"],
                ent["norm_ucode_hash"],
                ent["vfetch_norm_ucode_hash"],
            )
        )
        write_str(buf, ent["id"])
        write_str(buf, ent["name"])
        write_str(buf, res["spv_rel"])

        buf.extend(struct.pack("<I", len(ent["constants"])))
        for cname, rset, ridx, rcnt in ent["constants"]:
            buf.extend(struct.pack("<HHH", rset, ridx, rcnt))
            write_str(buf, cname)

        buf.extend(struct.pack("<I", len(ent["samplers"])))
        for sname, sidx, scnt in ent["samplers"]:
            buf.extend(struct.pack("<HH", sidx, scnt))
            write_str(buf, sname)

        buf.extend(struct.pack("<I", len(ent["literals"])))
        for ridx, w0, w1, w2, w3 in ent["literals"]:
            buf.extend(struct.pack("<5I", ridx, w0, w1, w2, w3))

        buf.extend(struct.pack("<I", len(ent["vertex_attrs"])))
        for addr, usage, u_idx, loc, container_dst_swizzle in ent["vertex_attrs"]:
            buf.extend(struct.pack("<HBBHI", addr, usage, u_idx, container_dst_swizzle, loc))

        buf.extend(struct.pack("<I", len(ent["interpolators"])))
        for reg, usage, u_idx in ent["interpolators"]:
            buf.extend(struct.pack("<BBBB", reg, usage, u_idx, 0))

        buf.extend(struct.pack("<I", word_cnt))
        buf.extend(spv_bytes)

    out_path.write_bytes(buf)


def verify_existing(out_dir: Path) -> int:
    manifest_path = out_dir / "shader_manifest.json"
    cache_path = out_dir / "shader_cache.bin"
    if not manifest_path.is_file() or not cache_path.is_file():
        print(f"[FAIL] Missing shader cache outputs in {out_dir}", file=sys.stderr)
        return 1

    manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
    if manifest["primary_count"] != 152 or manifest["pdb_validated"] != 74:
        print(
            f"[FAIL] Unexpected counts: primary={manifest['primary_count']}, pdb={manifest['pdb_validated']}",
            file=sys.stderr,
        )
        return 1

    shaders = manifest["shaders"]
    primary_spvs = [out_dir / s["spv_rel"] for s in shaders if not s["is_aux"]]
    aux_spvs = [out_dir / s["spv_rel"] for s in shaders if s["is_aux"]]
    all_spvs = primary_spvs + aux_spvs

    def check_spv(p: Path) -> tuple[Path, int, str]:
        r = subprocess.run([str(SPIRV_VAL_EXE), "--target-env", "vulkan1.3", str(p)], capture_output=True, text=True)
        return p, r.returncode, r.stderr

    max_workers = min(16, (os.cpu_count() or 4) * 2)
    with ThreadPoolExecutor(max_workers=max_workers) as pool:
        for p, rc, err in pool.map(check_spv, all_spvs):
            if rc != 0:
                print(f"[FAIL] spirv-val failed for {p}: {err}", file=sys.stderr)
                return 1

    print(
        f"[PASS] validate_shaders_spirv: {len(primary_spvs)}/{len(primary_spvs)} primary "
        f"(+{len(aux_spvs)} aux, {manifest['pdb_validated']}/74 PDBs) validated 0 spirv-val errors."
    )
    return 0


def main() -> int:
    parser = argparse.ArgumentParser(description="Xenos -> HLSL -> Vulkan 1.3 SPIR-V shader pipeline")
    parser.add_argument("--shaders-dir", default="extracted/Media/Shaders")
    parser.add_argument("--pe", default="extracted/default.pe")
    parser.add_argument("--runtime-dir", default="", help="Optional directory containing extracted runtime .bin containers")
    parser.add_argument("--xenos-recomp", default="third_party/XenosRecomp/build/XenosRecomp/XenosRecomp.exe")
    parser.add_argument("--common-hlsli", default="src/gpu/shaders/wakfu_shader_common.hlsli")
    parser.add_argument("--out-dir", default="build/shaders")
    parser.add_argument("--verify-only", metavar="DIR", help="Verify existing compiled SPIR-V outputs with spirv-val")
    args = parser.parse_args()

    if args.verify_only:
        return verify_existing(Path(args.verify_only))

    out_dir = Path(args.out_dir)
    out_dir.mkdir(parents=True, exist_ok=True)
    xenos_exe = Path(args.xenos_recomp)
    common_hlsli = Path(args.common_hlsli)
    shaders_dir = Path(args.shaders_dir)
    pe_path = Path(args.pe)
    runtime_dir = Path(args.runtime_dir) if args.runtime_dir else None

    if not xenos_exe.is_file():
        print(f"[FAIL] XenosRecomp binary not found at {xenos_exe}", file=sys.stderr)
        return 1
    if not DXC_EXE.is_file() or not SPIRV_VAL_EXE.is_file():
        print("[FAIL] Vulkan SDK dxc.exe / spirv-val.exe not found", file=sys.stderr)
        return 1

    entries = collect_shaders(shaders_dir, pe_path, runtime_dir)
    primary = [e for e in entries if not e["is_aux"]]
    aux = [e for e in entries if e["is_aux"]]
    if len(primary) != 152:
        print(f"[FAIL] Expected 152 primary shaders (74 disk + 78 .rdata), found {len(primary)}", file=sys.stderr)
        return 1

    pdb_checked = cross_validate_pdbs(entries)
    print(f"[INFO] Shader catalog: {len(primary)} primary (74 disk + 78 .rdata), {len(aux)} aux, {pdb_checked}/74 PDBs cross-validated.")

    results: dict[int, dict] = {}
    max_workers = min(16, (os.cpu_count() or 4) * 2)
    with ThreadPoolExecutor(max_workers=max_workers) as pool:
        futs = {
            pool.submit(compile_one_shader, i, ent, out_dir, xenos_exe, common_hlsli): i
            for i, ent in enumerate(entries)
        }
        for fut in as_completed(futs):
            res = fut.result()
            results[res["idx"]] = res

    cache_bin = out_dir / "shader_cache.bin"
    write_binary_cache(cache_bin, entries, results)

    manifest_entries = []
    for idx, ent in enumerate(entries):
        res = results[idx]
        manifest_entries.append({
            "id": ent["id"],
            "name": ent["name"],
            "source_kind": ent["source_kind"],
            "is_aux": ent["is_aux"],
            "stage": "ps" if ent["stage"] == 1 else "vs",
            "guest_va": f"0x{ent['guest_va']:08X}" if ent["guest_va"] else None,
            "ucode_hash": f"0x{ent['ucode_hash']:016x}",
            "container_hash": f"0x{ent['container_hash']:016x}",
            "ucode_size": ent["ucode_size"],
            "ps_output_mask": ent["ps_output_mask"],
            "spec_constants_mask": res["spec_constants_mask"],
            "uses_memexport": bool(res["uses_memexport"]),
            "hlsl_rel": res["hlsl_rel"],
            "spv_rel": res["spv_rel"],
            "spirv_bytes": len(res["spv_bytes"]),
        })

    manifest = {
        "primary_count": len(primary),
        "aux_count": len(aux),
        "total_count": len(entries),
        "unique_primary_ucode_hashes": len({e["ucode_hash"] for e in primary}),
        "pdb_validated": pdb_checked,
        "disk_ps": sum(1 for e in primary if e["source_kind"] == 0 and e["stage"] == 1),
        "disk_vs": sum(1 for e in primary if e["source_kind"] == 0 and e["stage"] == 0),
        "rdata_ps": sum(1 for e in primary if e["source_kind"] == 1 and e["stage"] == 1),
        "rdata_vs": sum(1 for e in primary if e["source_kind"] == 1 and e["stage"] == 0),
        "cache_file": "shader_cache.bin",
        "shaders": manifest_entries,
    }
    (out_dir / "shader_manifest.json").write_text(json.dumps(manifest, indent=2), encoding="utf-8")
    print(
        f"[OK] Compiled & spirv-val validated {len(primary)}/{len(primary)} primary "
        f"(+{len(aux)} aux) shaders -> {cache_bin} ({cache_bin.stat().st_size} B)."
    )
    return 0


if __name__ == "__main__":
    sys.exit(main())
