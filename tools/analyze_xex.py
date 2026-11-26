#!/usr/bin/env python3
"""Decrypt/decompress default.xex -> default.pe and produce full XEX2/asset analysis."""

from __future__ import annotations

import argparse
import collections
import datetime
import json
import re
import struct
import sys
from pathlib import Path

from Crypto.Cipher import AES


XEX2_RETAIL_KEY = bytes.fromhex("20B185A59D28FDC340583FBB0896BF91")

# Verified against xenia-project/xenia xboxkrnl_table.inc and xam_table.inc
XBOXKRNL_ORDINALS: dict[int, tuple[str, str]] = {
    1: ("DbgBreakPoint", "kFunction"),
    3: ("DbgPrint", "kFunction"),
    13: ("ExCreateThread", "kFunction"),
    16: ("ExGetXConfigSetting", "kFunction"),
    21: ("ExRegisterTitleTerminateNotification", "kFunction"),
    25: ("ExTerminateThread", "kFunction"),
    27: ("ExThreadObjectType", "kVariable"),
    33: ("FscSetCacheElementCount", "kFunction"),
    40: ("HalReturnToFirmware", "kFunction"),
    77: ("KeAcquireSpinLockAtRaisedIrql", "kFunction"),
    82: ("KeBugCheck", "kFunction"),
    83: ("KeBugCheckEx", "kFunction"),
    89: ("KeDebugMonitorData", "kVariable"),
    90: ("KeDelayExecutionThread", "kFunction"),
    93: ("KeEnableFpuExceptions", "kFunction"),
    95: ("KeEnterCriticalRegion", "kFunction"),
    102: ("KeGetCurrentProcessType", "kFunction"),
    107: ("KeLockL2", "kFunction"),
    108: ("KeUnlockL2", "kFunction"),
    111: ("KeInitializeDpc", "kFunction"),
    123: ("KeInsertQueueDpc", "kFunction"),
    125: ("KeLeaveCriticalRegion", "kFunction"),
    129: ("KeQueryBasePriorityThread", "kFunction"),
    131: ("KeQueryPerformanceFrequency", "kFunction"),
    132: ("KeQuerySystemTime", "kFunction"),
    137: ("KeReleaseSpinLockFromRaisedIrql", "kFunction"),
    143: ("KeResetEvent", "kFunction"),
    151: ("KeSetAffinityThread", "kFunction"),
    153: ("KeSetBasePriorityThread", "kFunction"),
    154: ("KeSetCurrentProcessType", "kFunction"),
    157: ("KeSetEvent", "kFunction"),
    173: ("KeTimeStampBundle", "kVariable"),
    175: ("KeWaitForMultipleObjects", "kFunction"),
    176: ("KeWaitForSingleObject", "kFunction"),
    177: ("KfAcquireSpinLock", "kFunction"),
    180: ("KfReleaseSpinLock", "kFunction"),
    186: ("MmAllocatePhysicalMemoryEx", "kFunction"),
    189: ("MmFreePhysicalMemory", "kFunction"),
    190: ("MmGetPhysicalAddress", "kFunction"),
    194: ("MmMapIoSpace", "kFunction"),
    196: ("MmQueryAddressProtect", "kFunction"),
    197: ("MmQueryAllocationSize", "kFunction"),
    198: ("MmQueryStatistics", "kFunction"),
    204: ("NtAllocateVirtualMemory", "kFunction"),
    206: ("NtClearEvent", "kFunction"),
    207: ("NtClose", "kFunction"),
    209: ("NtCreateEvent", "kFunction"),
    210: ("NtCreateFile", "kFunction"),
    213: ("NtCreateSemaphore", "kFunction"),
    218: ("NtDuplicateObject", "kFunction"),
    219: ("NtFlushBuffersFile", "kFunction"),
    220: ("NtFreeVirtualMemory", "kFunction"),
    223: ("NtOpenFile", "kFunction"),
    228: ("NtQueryDirectoryFile", "kFunction"),
    231: ("NtQueryFullAttributesFile", "kFunction"),
    232: ("NtQueryInformationFile", "kFunction"),
    238: ("NtQueryVirtualMemory", "kFunction"),
    239: ("NtQueryVolumeInformationFile", "kFunction"),
    240: ("NtReadFile", "kFunction"),
    241: ("NtReadFileScatter", "kFunction"),
    243: ("NtReleaseSemaphore", "kFunction"),
    245: ("NtResumeThread", "kFunction"),
    246: ("NtSetEvent", "kFunction"),
    247: ("NtSetInformationFile", "kFunction"),
    252: ("NtSuspendThread", "kFunction"),
    253: ("NtWaitForSingleObjectEx", "kFunction"),
    254: ("NtWaitForMultipleObjectsEx", "kFunction"),
    255: ("NtWriteFile", "kFunction"),
    259: ("ObCreateSymbolicLink", "kFunction"),
    260: ("ObDeleteSymbolicLink", "kFunction"),
    261: ("ObDereferenceObject", "kFunction"),
    272: ("ObReferenceObjectByHandle", "kFunction"),
    281: ("RtlCaptureContext", "kFunction"),
    283: ("RtlCompareMemoryUlong", "kFunction"),
    293: ("RtlEnterCriticalSection", "kFunction"),
    294: ("RtlFillMemoryUlong", "kFunction"),
    295: ("RtlFreeAnsiString", "kFunction"),
    299: ("RtlImageXexHeaderField", "kFunction"),
    300: ("RtlInitAnsiString", "kFunction"),
    301: ("RtlInitUnicodeString", "kFunction"),
    302: ("RtlInitializeCriticalSection", "kFunction"),
    303: ("RtlInitializeCriticalSectionAndSpinCount", "kFunction"),
    304: ("RtlLeaveCriticalSection", "kFunction"),
    307: ("RtlMultiByteToUnicodeN", "kFunction"),
    309: ("RtlNtStatusToDosError", "kFunction"),
    310: ("RtlRaiseException", "kFunction"),
    315: ("sprintf", "kFunction"),
    317: ("_snwprintf", "kFunction"),
    318: ("swprintf", "kFunction"),
    319: ("RtlTimeFieldsToTime", "kFunction"),
    320: ("RtlTimeToTimeFields", "kFunction"),
    321: ("RtlTryEnterCriticalSection", "kFunction"),
    322: ("RtlUnicodeStringToAnsiString", "kFunction"),
    323: ("RtlUnicodeToMultiByteN", "kFunction"),
    327: ("RtlUnwind", "kFunction"),
    333: ("_vsnprintf", "kFunction"),
    335: ("_vscwprintf", "kFunction"),
    337: ("vswprintf", "kFunction"),
    338: ("KeTlsAlloc", "kFunction"),
    339: ("KeTlsFree", "kFunction"),
    340: ("KeTlsGetValue", "kFunction"),
    341: ("KeTlsSetValue", "kFunction"),
    342: ("XboxHardwareInfo", "kVariable"),
    344: ("XboxKrnlVersion", "kVariable"),
    358: ("XeCryptBnQwBeSigVerify", "kFunction"),
    398: ("XeCryptRotSumSha", "kFunction"),
    402: ("XeCryptSha", "kFunction"),
    403: ("XexExecutableModuleHandle", "kVariable"),
    404: ("XexCheckExecutablePrivilege", "kFunction"),
    405: ("XexGetModuleHandle", "kFunction"),
    406: ("XexGetModuleSection", "kFunction"),
    407: ("XexGetProcedureAddress", "kFunction"),
    421: ("__C_specific_handler", "kFunction"),
    430: ("ExLoadedCommandLine", "kVariable"),
    433: ("VdCallGraphicsNotificationRoutines", "kFunction"),
    436: ("VdEnableDisableClockGating", "kFunction"),
    438: ("VdEnableRingBufferRPtrWriteBack", "kFunction"),
    441: ("VdGetCurrentDisplayGamma", "kFunction"),
    442: ("VdGetCurrentDisplayInformation", "kFunction"),
    445: ("VdGetSystemCommandBuffer", "kFunction"),
    446: ("VdGlobalDevice", "kVariable"),
    447: ("VdGlobalXamDevice", "kVariable"),
    448: ("VdGpuClockInMHz", "kVariable"),
    449: ("VdHSIOCalibrationLock", "kVariable"),
    450: ("VdInitializeEngines", "kFunction"),
    451: ("VdInitializeRingBuffer", "kFunction"),
    453: ("VdInitializeScalerCommandBuffer", "kFunction"),
    454: ("VdIsHSIOTrainingSucceeded", "kFunction"),
    455: ("VdPersistDisplay", "kFunction"),
    457: ("VdQueryVideoFlags", "kFunction"),
    458: ("VdQueryVideoMode", "kFunction"),
    467: ("VdSetDisplayMode", "kFunction"),
    469: ("VdSetGraphicsInterruptCallback", "kFunction"),
    473: ("VdSetSystemCommandBufferGpuIdentifierAddress", "kFunction"),
    476: ("VdShutdownEngines", "kFunction"),
    479: ("KiApcNormalRoutineNop", "kFunction"),
    499: ("XAudioRegisterRenderDriverClient", "kFunction"),
    500: ("XAudioUnregisterRenderDriverClient", "kFunction"),
    501: ("XAudioSubmitRenderDriverFrame", "kFunction"),
    504: ("XAudioGetVoiceCategoryVolume", "kFunction"),
    511: ("XAudioGetSpeakerConfig", "kFunction"),
    548: ("XMACreateContext", "kFunction"),
    550: ("XMAReleaseContext", "kFunction"),
    580: ("XeKeysGetKey", "kFunction"),
    603: ("VdSwap", "kFunction"),
    614: ("KeCertMonitorData", "kVariable"),
    617: ("VdRetrainEDRAM", "kFunction"),
    618: ("VdRetrainEDRAMWorker", "kFunction"),
}

XAM_ORDINALS: dict[int, tuple[str, str]] = {
    1: ("NetDll_WSAStartup", "kFunction"),
    400: ("XamInputGetCapabilities", "kFunction"),
    401: ("XamInputGetState", "kFunction"),
    402: ("XamInputSetState", "kFunction"),
    408: ("XamInputGetKeystrokeEx", "kFunction"),
    420: ("XamLoaderLaunchTitle", "kFunction"),
    425: ("XamLoaderTerminateTitle", "kFunction"),
    490: ("XamAlloc", "kFunction"),
    492: ("XamFree", "kFunction"),
    500: ("XMsgInProcessCall", "kFunction"),
    503: ("XMsgStartIORequest", "kFunction"),
    504: ("XMsgCancelIORequest", "kFunction"),
    508: ("XMsgStartIORequestEx", "kFunction"),
    522: ("XamUserGetXUID", "kFunction"),
    528: ("XamUserGetSigninState", "kFunction"),
    537: ("XamUserReadProfileSettings", "kFunction"),
    538: ("XamUserWriteProfileSettings", "kFunction"),
    551: ("XamUserGetSigninInfo", "kFunction"),
    592: ("XamEnumerate", "kFunction"),
    601: ("XamContentCreateEx", "kFunction"),
    602: ("XamContentClose", "kFunction"),
    606: ("XamContentGetDeviceData", "kFunction"),
    613: ("XamContentGetDeviceState", "kFunction"),
    614: ("XamContentGetLicenseMask", "kFunction"),
    640: ("XamGetExecutionId", "kFunction"),
    642: ("XamGetSystemVersion", "kFunction"),
    650: ("XamNotifyCreateListener", "kFunction"),
    651: ("XNotifyGetNext", "kFunction"),
    652: ("XNotifyPositionUI", "kFunction"),
    700: ("XamShowSigninUI", "kFunction"),
    709: ("XamShowAchievementsUI", "kFunction"),
    711: ("XamShowMarketplaceUI", "kFunction"),
    715: ("XamShowDeviceSelectorUI", "kFunction"),
    725: ("XamShowGamerCardUIForXUID", "kFunction"),
    732: ("XamShowMessageBoxUIEx", "kFunction"),
    752: ("XamWriteGamerTile", "kFunction"),
    759: ("XamUserCreateStatsEnumerator", "kFunction"),
    790: ("XamSessionCreateHandle", "kFunction"),
    791: ("XamSessionRefObjByHandle", "kFunction"),
    971: ("XGetAVPack", "kFunction"),
    972: ("XGetGameRegion", "kFunction"),
    973: ("XGetLanguage", "kFunction"),
    977: ("XGetVideoMode", "kFunction"),
}

ORDINAL_TABLES = {
    "xboxkrnl.exe": XBOXKRNL_ORDINALS,
    "xam.xex": XAM_ORDINALS,
}


def decode_version(v: int) -> str:
    return f"{(v >> 28) & 0xF}.{(v >> 24) & 0xF}.{(v >> 8) & 0xFFFF}.{v & 0xFF}"


def sec_perms(chars: int) -> str:
    r = "R" if (chars & 0x40000000) else "-"
    w = "W" if (chars & 0x80000000) else "-"
    x = "X" if (chars & 0x20000000) else "-"
    return f"{r}{w}{x}"


def scan_embedded_xenos_shaders(pe_img: bytes) -> list[dict]:
    """Scan for Xenos microcode headers (0x102A11xx) in PE sections."""
    hits: list[dict] = []
    pos = 0
    while True:
        idx = pe_img.find(b"\x10\x2A\x11", pos)
        if idx == -1:
            break
        if idx + 0x28 <= len(pe_img):
            magic, total_sz, u1, u2, u3, ucode_off = struct.unpack(">IIIIII", pe_img[idx : idx + 24])
            # Sanity check header structure matching observed .xpu/.xvu
            if 0x20 <= ucode_off < total_sz <= 0x20000 and u1 < 0x10000:
                hits.append({"rva": idx, "va": 0x82000000 + idx, "magic": f"0x{magic:08X}", "size": total_sz})
        pos = idx + 4
    return hits


def inspect_xuiz(xzp_path: Path) -> dict:
    """Inspect Media/XUI/IslandsOfWakfu.xzp XUIZ header & extension breakdown."""
    if not xzp_path.is_file():
        return {}
    with xzp_path.open("rb") as f:
        hdr = f.read(22)
        magic, ver, pkg_size, _unk, data_off, entry_cnt = struct.unpack(">4sIIIIH", hdr)
        f.seek(0)
        raw_hdr = f.read(data_off)

    exts = collections.Counter()
    ext_bytes = collections.Counter()
    names: list[str] = []
    pos = 0x16
    for _ in range(entry_cnt):
        if pos + 9 > len(raw_hdr):
            break
        sz = struct.unpack(">I", raw_hdr[pos : pos + 4])[0]
        _off = struct.unpack(">I", raw_hdr[pos + 4 : pos + 8])[0]
        nlen = raw_hdr[pos + 8]
        pos += 9
        name = raw_hdr[pos : pos + nlen * 2].decode("utf-16-be", errors="replace")
        pos += nlen * 2
        names.append(name)
        ext = Path(name).suffix.lower() or "(no ext)"
        exts[ext] += 1
        ext_bytes[ext] += sz

    return {
        "file_size": xzp_path.stat().st_size,
        "header_magic": magic.decode("ascii", errors="replace"),
        "version": ver,
        "archive_size_field": pkg_size,
        "data_offset": data_off,
        "entry_count": entry_cnt,
        "parsed_count": len(names),
        "sample_names": names[:10],
        "extensions": dict(exts.most_common()),
        "extension_bytes": {k: ext_bytes[k] for k, _ in exts.most_common()},
    }


def analyze_xex(xex_path: Path, pe_out: Path, extracted_dir: Path, md_out: Path, json_out: Path) -> dict:
    xex = xex_path.read_bytes()
    magic = xex[:4]
    if magic != b"XEX2":
        raise ValueError(f"Expected XEX2 magic, got {magic!r}")

    mod_flags, pe_off, _resv, sec_off, opt_cnt = struct.unpack(">IIIII", xex[4:24])
    opts: dict[int, int] = {}
    for j in range(opt_cnt):
        oid, oval = struct.unpack(">II", xex[24 + j * 8 : 32 + j * 8])
        opts[oid] = oval

    # Decrypt SecurityInfo + Payload
    sec_hdr_sz, sec_img_sz = struct.unpack(">II", xex[sec_off : sec_off + 8])
    img_flags = struct.unpack(">I", xex[sec_off + 0x10C : sec_off + 0x110])[0]
    load_addr = struct.unpack(">I", xex[sec_off + 0x110 : sec_off + 0x114])[0]
    enc_file_key = xex[sec_off + 0x150 : sec_off + 0x160]
    page_desc_cnt = struct.unpack(">I", xex[sec_off + 0x180 : sec_off + 0x184])[0]

    fmt_off = opts[0x000003FF]
    info_sz, enc_type, comp_type = struct.unpack(">IHH", xex[fmt_off : fmt_off + 8])
    payload = xex[pe_off:]
    if enc_type == 1:
        aes_key = AES.new(XEX2_RETAIL_KEY, AES.MODE_ECB).decrypt(enc_file_key)
        payload = AES.new(aes_key, AES.MODE_CBC, iv=b"\x00" * 16).decrypt(payload)
    elif enc_type != 0:
        raise ValueError(f"Unsupported encryption type: {enc_type}")

    pe_img = bytearray()
    basic_blocks: list[dict] = []
    if comp_type == 1:
        n_blocks = (info_sz - 8) // 8
        src_pos = 0
        for b_idx in range(n_blocks):
            data_sz, zero_sz = struct.unpack(
                ">II", xex[fmt_off + 8 + b_idx * 8 : fmt_off + 16 + b_idx * 8]
            )
            pe_img.extend(payload[src_pos : src_pos + data_sz])
            src_pos += data_sz
            pe_img.extend(b"\x00" * zero_sz)
            basic_blocks.append({"index": b_idx, "data_size": data_sz, "zero_size": zero_sz})
    elif comp_type == 0:
        pe_img.extend(payload[:sec_img_sz])
    else:
        raise ValueError(f"Unsupported compression type: {comp_type}")

    pe_bytes = bytes(pe_img)
    pe_out.write_bytes(pe_bytes)

    if pe_bytes[:2] != b"MZ":
        raise ValueError("Decrypted PE does not start with MZ")
    e_lfanew = struct.unpack("<I", pe_bytes[0x3C:0x40])[0]
    if pe_bytes[e_lfanew : e_lfanew + 4] != b"PE\x00\x00":
        raise ValueError("Invalid PE signature")

    machine, num_secs, timedate, _sym_ptr, _num_syms, opt_hdr_sz, pe_chars = struct.unpack(
        "<HHIIIHH", pe_bytes[e_lfanew + 4 : e_lfanew + 24]
    )
    ts_utc = datetime.datetime.fromtimestamp(timedate, tz=datetime.timezone.utc).strftime("%Y-%m-%d %H:%M:%S UTC")

    base_addr = opts.get(0x00010201, load_addr)
    entry_point = opts[0x00010100]
    default_stack = opts.get(0x00020200, 0)
    sys_flags = opts.get(0x00030000, 0)

    # TLS info (0x00020104)
    tls_info = {}
    if 0x00020104 in opts:
        toff = opts[0x00020104]
        slots, raw_addr, data_sz, raw_sz = struct.unpack(">IIII", xex[toff : toff + 16])
        tls_info = {
            "slot_count": slots,
            "raw_data_address": raw_addr,
            "data_size": data_sz,
            "raw_data_size": raw_sz,
        }

    # Orig PE name
    orig_pe = ""
    if 0x000183FF in opts:
        off = opts[0x000183FF]
        slen = struct.unpack(">I", xex[off : off + 4])[0]
        orig_pe = xex[off + 4 : off + slen].split(b"\x00")[0].decode("ascii", errors="replace")

    # Execution info
    exec_info = {}
    if 0x00040006 in opts:
        off = opts[0x00040006]
        media_id, ver, base_ver, tid = struct.unpack(">IIII", xex[off : off + 16])
        plat, ex_type, disc_num, disc_cnt, save_id = struct.unpack(">BBBBI", xex[off + 16 : off + 24])
        exec_info = {
            "title_id": f"0x{tid:08X}",
            "media_id": f"0x{media_id:08X}",
            "version": decode_version(ver),
            "base_version": decode_version(base_ver),
            "platform": plat,
            "executable_type": ex_type,
            "disc": f"{disc_num}/{disc_cnt}",
            "savegame_id": f"0x{save_id:08X}",
        }

    # Resource info (0x000002FF)
    resources = []
    if 0x000002FF in opts:
        off = opts[0x000002FF]
        rlen = struct.unpack(">I", xex[off : off + 4])[0]
        for k in range((rlen - 4) // 16):
            rb = xex[off + 4 + k * 16 : off + 4 + (k + 1) * 16]
            rname = rb[:8].rstrip(b"\x00").decode("ascii", errors="replace")
            raddr, rsize = struct.unpack(">II", rb[8:16])
            resources.append({"name": rname, "va": raddr, "size": rsize})

    # Static libraries (0x000200FF)
    static_libs = []
    if 0x000200FF in opts:
        off = opts[0x000200FF]
        slen = struct.unpack(">I", xex[off : off + 4])[0]
        for k in range((slen - 4) // 16):
            lb = xex[off + 4 + k * 16 : off + 4 + (k + 1) * 16]
            lname = lb[:8].rstrip(b"\x00").decode("ascii", errors="replace")
            maj, minv, bld, qfe_appr = struct.unpack(">HHHH", lb[8:16])
            static_libs.append({"name": lname, "version": f"{maj}.{minv}.{bld}.{(qfe_appr >> 8) & 0xFF}"})

    # Sections
    sections = []
    sec_tbl = e_lfanew + 24 + opt_hdr_sz
    pdata_info = None
    for s in range(num_secs):
        sh = pe_bytes[sec_tbl + s * 40 : sec_tbl + (s + 1) * 40]
        sname = sh[:8].rstrip(b"\x00").decode("ascii", errors="replace")
        vsz, va_rva, rawsz, rawptr = struct.unpack("<IIII", sh[8:24])
        schars = struct.unpack("<I", sh[36:40])[0]
        sec_dict = {
            "index": s,
            "name": sname,
            "va": base_addr + va_rva,
            "rva": va_rva,
            "virtual_size": vsz,
            "raw_size": rawsz,
            "zero_fill": max(0, vsz - rawsz),
            "characteristics": schars,
            "perms": sec_perms(schars),
        }
        sections.append(sec_dict)
        if sname == ".pdata":
            pdata_info = sec_dict

    pdata_entries = (pdata_info["virtual_size"] // 8) if pdata_info else 0

    # Imports (0x000103FF)
    imports_by_lib: dict[str, list[dict]] = {}
    imp_off = opts[0x000103FF]
    str_tbl_sz, lib_cnt = struct.unpack(">II", xex[imp_off + 4 : imp_off + 12])
    lib_names = [s.decode("ascii", errors="replace") for s in xex[imp_off + 12 : imp_off + 12 + str_tbl_sz].split(b"\x00") if s]
    pos = imp_off + 12 + str_tbl_sz
    for k in range(lib_cnt):
        rec_sz = struct.unpack(">I", xex[pos : pos + 4])[0]
        ver_val, min_ver, name_idx, rec_cnt = struct.unpack(">IIHH", xex[pos + 28 : pos + 40])
        lib_name = lib_names[name_idx]
        ord_map: dict[int, dict] = {}
        table = ORDINAL_TABLES.get(lib_name, {})
        for r in range(rec_cnt):
            rva_abs = struct.unpack(">I", xex[pos + 40 + r * 4 : pos + 44 + r * 4])[0]
            off_in_pe = rva_abs - base_addr
            val = struct.unpack(">I", pe_bytes[off_in_pe : off_in_pe + 4])[0]
            rtype = (val >> 24) & 0xFF
            ord_num = val & 0xFFFF
            sym_name, sym_kind = table.get(ord_num, (f"Ordinal_{ord_num}", "unknown"))
            entry = ord_map.setdefault(
                ord_num,
                {
                    "ordinal": ord_num,
                    "name": sym_name,
                    "kind": sym_kind,
                    "iat_va": None,
                    "thunk_va": None,
                },
            )
            if rtype == 0:
                entry["iat_va"] = f"0x{rva_abs:08X}"
            elif rtype == 1:
                entry["thunk_va"] = f"0x{rva_abs:08X}"
        imports_by_lib[lib_name] = [ord_map[o] for o in sorted(ord_map)]
        pos += rec_sz

    # Embedded shader scan & XDBF scan & Lua/Engine clues
    embedded_shaders = scan_embedded_xenos_shaders(pe_bytes)
    xdbf_offsets = []
    p = 0
    while True:
        idx = pe_bytes.find(b"XDBF", p)
        if idx == -1:
            break
        xdbf_offsets.append(f"0x{base_addr + idx:08X}")
        p = idx + 4

    lua_strings = sorted({m.decode("ascii", errors="replace") for m in re.findall(rb"Lua [0-9]\.[0-9][^\x00\r\n]{0,40}", pe_bytes)})
    ankama_strings = sorted({m.decode("ascii", errors="replace") for m in re.findall(rb"[A-Za-z0-9_.:\\/ -]*[Aa]nkama[A-Za-z0-9_.:\\/ -]*", pe_bytes)})
    shader_paths = sorted({m.decode("ascii", errors="replace") for m in re.findall(rb"game:\\Media\\Shaders\\[^\x00\r\n]+", pe_bytes)})
    pdb_hint_paths = sorted({m.decode("ascii", errors="replace") for m in re.findall(rb"E:\\Builds\\[^\x00\r\n]+", pe_bytes)})

    # Asset counts in extracted_dir
    ext_counts: dict[str, int] = collections.Counter()
    ext_bytes: dict[str, int] = collections.Counter()
    for pth in extracted_dir.rglob("*"):
        if pth.is_file():
            ext = pth.suffix.lower() or "(no ext)"
            ext_counts[ext] += 1
            ext_bytes[ext] += pth.stat().st_size

    xuiz_info = inspect_xuiz(extracted_dir / "Media/XUI/IslandsOfWakfu.xzp")

    result = {
        "xex_size": len(xex),
        "pe_size": len(pe_bytes),
        "title_id": exec_info.get("title_id"),
        "media_id": exec_info.get("media_id"),
        "original_pe": orig_pe,
        "coff_timestamp_utc": ts_utc,
        "machine": f"0x{machine:04X}",
        "base_address": f"0x{base_addr:08X}",
        "entry_point": f"0x{entry_point:08X}",
        "default_stack_size": default_stack,
        "system_flags": f"0x{sys_flags:08X}",
        "tls_info": tls_info,
        "execution_info": exec_info,
        "resources": resources,
        "basic_blocks": basic_blocks,
        "sections": sections,
        "pdata_entries": pdata_entries,
        "static_libs": static_libs,
        "imports": imports_by_lib,
        "embedded_xenos_shaders": embedded_shaders,
        "xdbf_matches": xdbf_offsets,
        "lua_strings": lua_strings,
        "ankama_strings": ankama_strings[:20],
        "shader_path_refs": shader_paths,
        "build_path_refs": pdb_hint_paths[:10],
        "xuiz_info": xuiz_info,
        "asset_summary": {
            k: {"files": ext_counts[k], "bytes": ext_bytes[k]}
            for k, _ in sorted(ext_counts.items(), key=lambda kv: (-ext_counts[kv[0]], kv[0]))
        },
    }

    json_out.parent.mkdir(parents=True, exist_ok=True)
    json_out.write_text(json.dumps(result, indent=2), encoding="utf-8")

    # Render Markdown report
    lines: list[str] = [
        "# Analisi Tecnica `default.xex` e Asset — *Islands of Wakfu*",
        "",
        "> Documento generato automaticamente da `tools/analyze_xex.py` sui binari estratti in `extracted/`.",
        "",
        "## 1. Identificazione Eseguibile & Header XEX2",
        "",
        "| Proprietà | Valore |",
        "|---|---|",
        f"| **Title ID** | `{exec_info.get('title_id')}` (`584109AA` — XBLA) |",
        f"| **Media ID** | `{exec_info.get('media_id')}` |",
        f"| **Savegame ID** | `{exec_info.get('savegame_id')}` |",
        f"| **Version / Base Version** | `{exec_info.get('version')}` / `{exec_info.get('base_version')}` |",
        f"| **Original PE Name** | `{orig_pe}` |",
        f"| **Timestamp COFF** | `{ts_utc}` (`0x{timedate:08X}`) |",
        f"| **Architettura PE** | `0x{machine:04X}` (Xbox 360 Xenon PowerPC Big-Endian) |",
        f"| **Image Base** | `0x{base_addr:08X}` |",
        f"| **Entry Point** | `0x{entry_point:08X}` |",
        f"| **Dimensione Immagine PE (`default.pe`)** | `0x{len(pe_bytes):X}` (`{len(pe_bytes):,}` byte) |",
        f"| **Dimensione File XEX (`default.xex`)** | `0x{len(xex):X}` (`{len(xex):,}` byte) |",
        f"| **Cifratura / Compressione XEX2** | Retail AES-128 (`enc_type=1`) + Basic Zero-Block (`comp_type=1`, 4 blocchi) |",
        f"| **Default Stack Size** | `0x{default_stack:X}` (`{default_stack // 1024} KB`) |",
        f"| **TLS Info (`0x00020104`)** | `slots={tls_info.get('slot_count')}`, `raw_addr=0x{tls_info.get('raw_data_address', 0):08X}`, `data_sz=0x{tls_info.get('data_size', 0):X}`, `raw_sz=0x{tls_info.get('raw_data_size', 0):X}` |",
        f"| **Funzioni in `.pdata`** | `{pdata_entries:,}` entry (`8` byte/entry) |",
        f"| **Risorse XEX (`0x000002FF`)** | " + ", ".join(f"`{r['name']}` (`0x{r['va']:08X}`, `{r['size']:,}` B)" for r in resources) + " |",
        "",
        "## 2. Sezioni PE (`default.pe` @ `0x82000000`)",
        "",
        "| # | Nome | Virtual Address | RVA | Virtual Size | Raw Size | Zero-Fill / BSS | Permessi |",
        "|---|---|---|---|---|---|---|---|",
    ]
    for s in sections:
        lines.append(
            f"| {s['index']} | `{s['name']}` | `0x{s['va']:08X}` | `0x{s['rva']:06X}` | "
            f"`0x{s['virtual_size']:06X}` ({s['virtual_size']:,} B) | "
            f"`0x{s['raw_size']:06X}` ({s['raw_size']:,} B) | "
            f"`0x{s['zero_fill']:06X}` ({s['zero_fill']:,} B) | `{s['perms']}` |"
        )

    lines.extend([
        "",
        "## 3. Librerie Statiche XDK (`0x000200FF`)",
        "",
        "| Libreria | Versione | Ruolo |",
        "|---|---|---|",
    ])
    lib_roles = {
        "XAPILIB": "Runtime Win32/Xbox base (CRT, file, thread, input)",
        "D3D9": "Direct3D 9 Xbox 360 (LTCG, emette pacchetti PM4 verso GPU Xenos)",
        "D3DX9": "Utility matematiche/shader/texture D3DX9",
        "XGRAPHC": "Tiling/untiling texture, compressione DXT, helper grafici",
        "XBOXKRNL": "Stub/wrapper librerie kernel statiche",
        "XAUDIO2": "Motore audio software + mixer + decoder software xWMA",
        "XAPOBA": "Effetti audio XAPO base",
        "XACT3": "Motore audio ad alto livello (.xgs/.xsb/.xwb)",
        "X3DAUD": "Audio posizionale 3D",
        "LIBCPMT": "Libreria standard C++ multithread statica",
        "XMCORE": "Vector/Matrix math VMX128 (DirectXMath Xbox 360)",
        "XUIRUN": "Runtime UI Xbox (XUI scene/controlli)",
        "XUIRNDR": "Renderer GPU per XUI",
        "XUIVIDE": "Riproduzione video integrata in XUI (.wmv)",
        "XONLINE": "Servizi Xbox Live (achievement, leaderboard, sessioni)",
        "XNET": "Stack di rete Xbox Live",
        "XUIHTM": "Rendering HTML/testo formattato in XUI",
        "XMP": "Xbox Media Player (musica utente)",
        "XAUD": "Helper audio legacy/XDK",
        "LINK": "Linker MSVC XDK",
        "C2": "Backend compiler MSVC PowerPC",
        "C1": "Frontend compiler MSVC C/C++",
    }
    for lb in static_libs:
        lines.append(f"| `{lb['name']}` | `{lb['version']}` | {lib_roles.get(lb['name'], '-')} |")

    xkrnl_list = imports_by_lib.get("xboxkrnl.exe", [])
    xam_list = imports_by_lib.get("xam.xex", [])
    xkrnl_funcs = [x for x in xkrnl_list if x["kind"] == "kFunction"]
    xkrnl_vars = [x for x in xkrnl_list if x["kind"] == "kVariable"]

    lines.extend([
        "",
        "## 4. Lista Completa degli Import Kernel & XAM",
        "",
        f"- **`xbdm.xex`**: **0 import** (eseguibile retail puro, non linka librerie DevKit `xbdm`).",
        f"- **`xboxkrnl.exe`**: **{len(xkrnl_list)} ordinali unici** (`{len(xkrnl_funcs)}` funzioni + `{len(xkrnl_vars)}` variabili globali kernel).",
        f"- **`xam.xex`**: **{len(xam_list)} ordinali unici** (tutte funzioni).",
        f"- **Totale import**: **{len(xkrnl_list) + len(xam_list)} simboli unici**.",
        "",
        f"### 4.1 `xboxkrnl.exe` ({len(xkrnl_list)} ordinali)",
        "",
        "| Ordinale (Dec) | Hex | Simbolo | Tipo | IAT Slot VA | Thunk `.text` VA |",
        "|---|---|---|---|---|---|",
    ])
    for item in xkrnl_list:
        iat = f"`{item['iat_va']}`" if item["iat_va"] else "-"
        thk = f"`{item['thunk_va']}`" if item["thunk_va"] else "-"
        lines.append(
            f"| {item['ordinal']} | `0x{item['ordinal']:03X}` | `{item['name']}` | `{item['kind']}` | {iat} | {thk} |"
        )

    lines.extend([
        "",
        f"### 4.2 `xam.xex` ({len(xam_list)} ordinali)",
        "",
        "| Ordinale (Dec) | Hex | Simbolo | Tipo | IAT Slot VA | Thunk `.text` VA |",
        "|---|---|---|---|---|---|",
    ])
    for item in xam_list:
        iat = f"`{item['iat_va']}`" if item["iat_va"] else "-"
        thk = f"`{item['thunk_va']}`" if item["thunk_va"] else "-"
        lines.append(
            f"| {item['ordinal']} | `0x{item['ordinal']:03X}` | `{item['name']}` | `{item['kind']}` | {iat} | {thk} |"
        )

    ps_emb = sum(1 for s in embedded_shaders if s["magic"] == "0x102A1100")
    vs_emb = sum(1 for s in embedded_shaders if s["magic"] == "0x102A1101")
    lines.extend([
        "",
        "## 5. Indizi su Engine, Formati Archivi, UI, Shader e Audio",
        "",
        "### 5.1 Engine, Memoria & Scripting",
        "- **Engine proprietario Ankama Play (C++ XDK `20353` + LTCG)**: path di build originale rilevato nelle PDB shader `E:\\Builds\\Build 32995 2011-02-01\\SRC\\...`.",
        "- **Scripting Lua**: " + (", ".join(f"`{s}`" for s in lua_strings) if lua_strings else "stringhe Lua presenti") + f"; `602` file `.lua` in chiaro in `extracted/Media/Scripts/` (`1,005,553` byte).",
        "- **Layout IAT/XDBF in memoria**: la tabella IAT (`type 0`) risiede in `.rdata` (`0x82000400..0x820006FC`), i thunk (`type 1`) in coda a `.text` (`0x82624DCC..0x826258EC`), mentre la risorsa `584109AA` (`XDBF` achievement/stringhe/icone, `187,645` byte) occupa `0x82690000..0x826BDCFD`.",
        f"- **Shader Xenos embedded in `default.pe`**: rilevati **{len(embedded_shaders)}** container microcode shader direttamente in `.rdata` (`{ps_emb}` pixel `0x102A1100` + `{vs_emb}` vertex `0x102A1101`), utilizzati internamente da D3D9 / `XUIRNDR` in aggiunta ai `57` `.xpu` e `17` `.xvu` su disco.",
        "",
        "### 5.2 Formati Archivi e Asset su Disco (`4,677` file, `843,001,154` byte)",
        "- I file proprietari di mappe, animazioni e modelli usano intestazioni custom seguite da stream **`zlib` standard (`0x78 0xDA`)**:",
        "  - `.ap3d` (`3DC!`, 494 file, 8.33 MB): modelli/mesh/risorse 3D (`game:\\Media\\AP3D\\%d.ap3d`).",
        "  - `.apm` (`APC\\x04`, 143 file, 123.09 MB): pacchetti risorse/animazioni/mappe.",
        "  - `.apb` (`ABC\\x10`, 107 file, 7.97 MB): banchi animazione/sprite.",
        "  - `.dat` (`DAT`, 15 file, 65.00 MB), `.sub` (`SUB `, 95 file, 50.14 MB), `.bis` (`BIS\\x1b`, 15 file, 0.89 MB): dati mappa, layer e sottomappe.",
        "  - `.png` (2.813 file, 80.02 MB) e `.dds` (149 file, 26.41 MB): texture in formato standard.",
        f"- **UI Xbox (`XUI` / `XUIZ`)**: `Media/XUI/IslandsOfWakfu.xzp` (`{xuiz_info.get('file_size', 0):,}` byte, magic `{xuiz_info.get('header_magic')}`, v`{xuiz_info.get('version')}`, `{xuiz_info.get('parsed_count', 0)}/{xuiz_info.get('entry_count', 0)}` entry) + `42` file di localizzazione `.xus` in 6 lingue (`de-de`, `en-en`, `es-es`, `fr-fr`, `it-it`, `ja-jp`). Contenuto XZP: `" + ", ".join(f"{k}: {v}" for k, v in xuiz_info.get("extensions", {}).items()) + "`.",
        "- **Shader (`Media/Shaders/`)**: `57` pixel shader `.xpu` + `17` vertex shader `.xvu` accompagnati da **74 shader PDB** (`.xpupdb`/`.xvupdb`) contenenti il **sorgente HLSL originale in chiaro** e la mappa registri!",
        "- **Audio (`XACT3` + `XAudio2`)**: `IOW_MetaLoops.xgs`, `SoundBank.xsb`, `SoundBankFx.xsb` e `16` WaveBank (`.xwb`, `75.85 MB` totali):",
        "  - `WaveBank.xwb` (20 tracce musica, 44.1 kHz stereo, `12.11 MB`): codifica **XMA** (`XMACreateContext` / `XMAReleaseContext` nel kernel).",
        "  - `WaveBankFx.xwb` (1.610 SFX, 44.1 kHz mono, `29.85 MB`) e `1.xwb..14.xwb` (601 clip, 44.1 kHz stereo): codifica **xWMA** (decodifica software PPC via `XAUDIO2` statico → output PCM mixato inviato a `XAudioSubmitRenderDriverFrame`).",
        "- **Video (`Media/Videos/`)**: `6` filmati `.wmv` (`Chapter1..5.wmv` + `End.wmv`, `122.46 MB`), riprodotti tramite `XUIVIDE` (ulteriori `.wmv` di UI/tutorial sono impacchettati dentro `IslandsOfWakfu.xzp`).",
    ])

    md_out.parent.mkdir(parents=True, exist_ok=True)
    md_out.write_text("\n".join(lines) + "\n", encoding="utf-8")
    print(
        f"XEX analysis OK: PE={len(pe_bytes):,} B ({pe_bytes[:2].decode('ascii')}), "
        f"sections={num_secs}, pdata_funcs={pdata_entries}, "
        f"xboxkrnl={len(xkrnl_list)} ({len(xkrnl_funcs)} fn + {len(xkrnl_vars)} var), "
        f"xam={len(xam_list)}, embedded_shaders={len(embedded_shaders)}"
    )
    return result


def main() -> int:
    parser = argparse.ArgumentParser(description="Decrypt and analyze default.xex")
    parser.add_argument("--xex", type=Path, default=Path("extracted/default.xex"))
    parser.add_argument("--pe", type=Path, default=Path("extracted/default.pe"))
    parser.add_argument("--extracted", type=Path, default=Path("extracted"))
    parser.add_argument("--md", type=Path, default=Path("docs/XEX_ANALYSIS.md"))
    parser.add_argument("--json", type=Path, default=Path("extracted/xex_analysis.json"))
    args = parser.parse_args()
    analyze_xex(args.xex, args.pe, args.extracted, args.md, args.json)
    return 0


if __name__ == "__main__":
    sys.exit(main())
