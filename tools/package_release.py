#!/usr/bin/env python3
"""Create the redistributable Windows x64 portable folder (without proprietary game assets)."""

from __future__ import annotations

import argparse
import json
import os
from pathlib import Path
import shutil
import stat
import sys


FORBIDDEN_EXTENSIONS = {".xex", ".pe", ".xzp", ".xwb", ".xsb", ".wmv"}
FORBIDDEN_FILENAMES = {"savegame.txt"}

FFMPEG_CANDIDATE_DIRS = [
    Path(r"C:\Program Files\Calibre2\app\bin"),
]
FFMPEG_DLLS = ("avcodec-61.dll", "avutil-59.dll", "swresample-5.dll")

LEGGIMI_TEXT = """================================================================================
  Islands of Wakfu (Xbox 360 XBLA) - Recompilazione Statica PC (Windows x64)
================================================================================

CONTENUTO DELLA CARTELLA
------------------------
  * wakfu_launcher.exe   -> Doppio clic qui per aprire il Launcher grafico e giocare.
  * game/                -> Cartella DOVE INSERIRE I FILE DI GIOCO ORIGINALI.
  * saves/               -> Cartella dei salvataggi locali.
  * runtime/             -> Motore ricompilato, shader Vulkan 1.3 precompilati e
                            decoder audio XMA2 (FFmpeg). Non spostare o eliminare.
  * wakfu_config.json    -> Impostazioni video/audio salvate dal Launcher.

COME AVVIARE IL GIOCO (PRIMA CONFIGURAZIONE)
--------------------------------------------
Per motivi di copyright questa cartella NON include i file originali Xbox 360.
Devi procurarti la tua copia originale di "Islands of Wakfu" (Title ID 584109AA)
e copiarla dentro la cartella:

    game\\

Sono supportati automaticamente TUTTI e due i formati:
  1) Pacchetto/Container XBLA originale (es. il file contenitore LIVE dentro
     584109AA\\000D0000\\... oppure l'intera cartella 584109AA).
  2) File gia' estratti (default.xex + la cartella Media\\).

Al primo clic su "Gioca" nel Launcher, l'eventuale estrazione del container XBLA
e la decriptazione di default.xex avvengono automaticamente in locale.

REQUISITI
---------
  * Windows 10 / Windows 11 64-bit
  * Scheda video compatibile Vulkan 1.3 con driver aggiornati

COMANDI RAPIDI
--------------
  * Alt + Invio : Alterna finestra / schermo intero durante il gioco.
  * F3          : Attiva o disattiva il contatore FPS in-game (configurabile anche dal Launcher fino a 240 FPS).
  * La tabella completa dei comandi Tastiera e Gamepad Xbox e' visibile nella
    scheda "Comandi" di wakfu_launcher.exe.
"""

GAME_FOLDER_README = """Inserisci qui i file originali di "Islands of Wakfu" (Xbox 360 XBLA, Title ID 584109AA).

Puoi copiare in questa cartella una di queste due cose:
  1) Il file contenitore XBLA originale (es. B3B621777223B7687094B7D47E4F67C4B5E861A558)
     oppure l'intera cartella 584109AA\\... così com'e';
  2) Oppure i file gia' estratti:
       - default.xex
       - Media\\ (cartella con Shader, Sound, Textures, Video, XUI, ecc.)

Al primo avvio tramite wakfu_launcher.exe (o runtime\\wakfu_recomp.exe), il gioco
estrarra' e preparera' automaticamente i file necessari dentro questa cartella.
"""


def find_ffmpeg_dir() -> Path:
    env_dir = os.environ.get("WAKFU_FFMPEG_DIR")
    dirs: list[Path] = []
    if env_dir:
        dirs.append(Path(env_dir))
    dirs.extend(FFMPEG_CANDIDATE_DIRS)

    for d in dirs:
        if all((d / name).is_file() for name in FFMPEG_DLLS):
            return d

    raise FileNotFoundError(
        "Unable to locate self-contained XMA2 FFmpeg 61 DLLs "
        f"({', '.join(FFMPEG_DLLS)}). Checked: {[str(x) for x in dirs]}"
    )


def audit_no_proprietary_files(dist_dir: Path) -> None:
    for root, _, files in os.walk(dist_dir):
        for fname in files:
            p = Path(root) / fname
            low_name = fname.lower()
            if p.suffix.lower() in FORBIDDEN_EXTENSIONS or low_name in FORBIDDEN_FILENAMES:
                raise RuntimeError(f"Safety audit failed: forbidden file found in dist: {p}")


def package_release(repo_root: Path, build_dir: Path, out_dir: Path) -> None:
    launcher_exe = build_dir / "wakfu_launcher.exe"
    recomp_exe = build_dir / "wakfu_recomp.exe"
    shader_cache = build_dir / "shaders" / "shader_cache.bin"

    for req in (launcher_exe, recomp_exe, shader_cache):
        if not req.is_file():
            raise FileNotFoundError(f"Required build artifact missing: {req}")

    ffmpeg_dir = find_ffmpeg_dir()

    if out_dir.exists():
        def _handle_ro(func, p, _exc_info):
            os.chmod(p, stat.S_IWRITE | stat.S_IREAD)
            func(p)
        shutil.rmtree(out_dir, onerror=_handle_ro)

    runtime_dir = out_dir / "runtime"
    runtime_shaders_dir = runtime_dir / "shaders"
    game_dir = out_dir / "game"
    saves_dir = out_dir / "saves"

    out_dir.mkdir(parents=True, exist_ok=True)
    runtime_shaders_dir.mkdir(parents=True, exist_ok=True)
    game_dir.mkdir(parents=True, exist_ok=True)
    saves_dir.mkdir(parents=True, exist_ok=True)

    shutil.copy2(launcher_exe, out_dir / "wakfu_launcher.exe")
    shutil.copy2(recomp_exe, runtime_dir / "wakfu_recomp.exe")
    shutil.copy2(shader_cache, runtime_shaders_dir / "shader_cache.bin")

    for dll_name in FFMPEG_DLLS:
        dst_dll = runtime_dir / dll_name
        shutil.copy2(ffmpeg_dir / dll_name, dst_dll)
        os.chmod(dst_dll, stat.S_IWRITE | stat.S_IREAD)

    default_cfg = {
        "display_mode": "windowed",
        "window_width": 1920,
        "window_height": 1080,
        "internal_scale": 2.0,
        "antialiasing": "fxaa",
        "anisotropic_filtering": 16,
        "vsync": True,
        "fps_cap": 60,
        "show_fps": False,
        "master_volume": 100,
        "mute_in_background": False,
        "skip_intro_logos": False,
    }
    (out_dir / "wakfu_config.json").write_text(
        json.dumps(default_cfg, indent=2) + "\n", encoding="utf-8"
    )
    (out_dir / "LEGGIMI.txt").write_text(LEGGIMI_TEXT, encoding="utf-8")
    (game_dir / "METTI_QUI_I_FILE_DI_GIOCO.txt").write_text(
        GAME_FOLDER_README, encoding="utf-8"
    )

    audit_no_proprietary_files(out_dir)


def main() -> int:
    parser = argparse.ArgumentParser(description="Package portable Windows x64 release folder")
    parser.add_argument(
        "--build-dir",
        type=Path,
        default=Path("build"),
        help="CMake build directory (default: build)",
    )
    parser.add_argument(
        "--out",
        type=Path,
        default=Path("dist/IslandsOfWakfu-Recomp"),
        help="Destination folder (default: dist/IslandsOfWakfu-Recomp)",
    )
    args = parser.parse_args()

    repo_root = Path(__file__).resolve().parent.parent
    build_dir = args.build_dir if args.build_dir.is_absolute() else (repo_root / args.build_dir)
    out_dir = args.out if args.out.is_absolute() else (repo_root / args.out)

    package_release(repo_root, build_dir, out_dir)
    print(f"[OK] Portable distribution created at: {out_dir}")
    for p in sorted(out_dir.rglob("*")):
        rel = p.relative_to(out_dir)
        kind = "DIR " if p.is_dir() else f"{p.stat().st_size:>10,} B"
        print(f"  {kind}  {rel}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
