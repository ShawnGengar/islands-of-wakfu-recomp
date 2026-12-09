# Islands of Wakfu — Static PC Recompilation

<a href="https://recomplauncher.com"><picture><source media="(prefers-color-scheme: dark)" srcset="https://recomplauncher.com/assets/press/launcher/badge-light.svg"><img alt="Get it on RecompLauncher" src="https://recomplauncher.com/assets/press/launcher/badge-dark.svg" height="48"></picture></a>

Native Windows x64 static recompilation of **Islands of Wakfu** (Xbox 360 XBLA, Title ID `0x584109AA`), built with **XenonRecomp** (PowerPC-to-C++ translation), **XenosRecomp** (Xbox 360 shader translation to HLSL/SPIR-V), a custom **Vulkan 1.3** renderer, **WASAPI + FFmpeg XMA2** audio playback, and a themed native Win32/GDI+ launcher (`wakfu_launcher.exe`).

> **Legal Notice / Zero Game Assets Included**  
> This repository and any binary releases contain **zero** copyrighted Xbox 360 executables, textures, shaders, audio banks, videos, or game assets. To run the game, you must supply your own legally obtained copy of *Islands of Wakfu* (Xbox 360 XBLA).

---

## Key Features

- **Native Vulkan 1.3 Renderer**: Dynamic rendering with accurate eDRAM-to-texture resolve handling, `.apb` offscreen GPU cropping, and zero validation errors/warnings.
- **Internal Resolution Scaling (`1x` – `3x` 4K UHD)**: Scales 3D geometry, background layers, and offscreen character/prop render targets (`.apm`, `.apb`, `.ap3d`, `LayerShadow`) while preserving 16:9 aspect ratio.
- **Post-Processing & Sampling**: Configurable **FXAA**, **Anisotropic Filtering** (`Off` / `4x` / `8x` / `16x`), **V-Sync**, and high-precision frame pacing up to **240 FPS** (`60`, `120`, `144`, `165`, `240`, or **Uncapped**).
- **In-Game FPS Overlay**: Toggleable via Launcher or `F3` in-game (`Windowed`, `Borderless`, and `Fullscreen`, with `Alt+Enter` toggle).
- **Audio & Saves**: Low-latency **WASAPI** output with planar **XMA2** decoding, mute-on-focus-loss option, and persistent local XAM savegames (`saves/`).
- **Zero-Dependency User Preparation**: Native C++ STFS container extractor (`LIVE`/`PIRS`/`CON `) and Windows CNG AES-128 XEX2 decryptor automatically prepare the user's game files on first launch from `wakfu_launcher.exe`.
- **Keyboard & Gamepad Support**: Full XInput Xbox controller support alongside remapped PC keyboard bindings.

---

## Quick Start (Portable Release)

1. Install via **[RecompLauncher](https://recomplauncher.com)** (Easy Setup, configurable settings, and automatic save backups via [`recomplauncher.json`](recomplauncher.json)) **or** download `IslandsOfWakfu-Recomp-v1.0.1-Windows-x64.zip` from **Releases** and extract it anywhere.
2. Copy your legally owned *Islands of Wakfu* files into the `game/` folder (or pick them when prompted by RecompLauncher):
   - **Option A**: The original Xbox 360 XBLA STFS container (e.g. the `584109AA` folder or `LIVE` container file), **or**
   - **Option B**: Already extracted files (`default.xex` + the `Media/` directory).
3. Launch from RecompLauncher, or double-click **`wakfu_launcher.exe`**, adjust Video / Audio / Controls settings if desired, and click **GIOCA**.

**Requirements**: Windows 10 / Windows 11 (64-bit) with a Vulkan 1.3 compatible GPU and updated graphics drivers.

---

## Building from Source (Windows x64)

### Prerequisites

- **CMake** (>= 3.25) & **Ninja**
- **LLVM-MinGW Clang++** (UCRT x86_64)
- **Vulkan SDK** (`VULKAN_SDK` environment variable set, e.g. `1.4.x`)
- **Python 3.10+** with `pycryptodome` (`pip install pycryptodome`)
- **XenonRecomp** & **XenosRecomp** placed under `third_party/XenonRecomp/` and `third_party/XenosRecomp/`

### Build Steps

1. Place your *Islands of Wakfu* STFS container under `Islands of Wakfu (World) (XBLA)/` (or extracted assets in `extracted/`) and prepare assets + recompiled PowerPC C++ code:

   ```powershell
   python tools/extract_stfs.py
   python tools/analyze_xex.py
   python tools/generate_recomp_config.py
   python tools/run_recomp.py
   ```

2. Configure, build, and run the test suite:

   ```powershell
   cmake --preset default
   cmake --build build --clean-first
   ctest --test-dir build --output-on-failure --timeout 25
   ```

3. *(Optional)* Package a standalone redistributable folder (without any proprietary assets):

   ```powershell
   python tools/package_release.py
   ```

   This creates `dist/IslandsOfWakfu-Recomp/` with `wakfu_launcher.exe`, `runtime/`, empty `game/` and `saves/` folders, and runs a built-in safety audit ensuring zero proprietary game files are included.

---

## Project Layout

- `src/app/` — Entry point & CLI options (`--gpu`, `--headless`, `--data`, `--game`, `--prepare`, `--config`, `--capture-frame`, etc.)
- `src/config/` — Persistent JSON configuration (`wakfu_config.json`) and portable path resolution
- `src/loader/` — XEX2/PE loader and native C++ STFS/AES-128 game-data preparation
- `src/kernel/` — Recompiled Xbox 360 kernel (`xboxkrnl.exe`), XAM (`xam.xex`), VFS, and threading
- `src/gpu/` — PM4 command processor, Xenos shader cache, texture cache, Vulkan 1.3 backend, and Win32 windowing
- `src/audio/` — WASAPI output and XMA2 decoder bridge
- `src/input/` — Keyboard + Xbox XInput input manager and shared bindings
- `src/launcher/` — Native Win32/GDI+ graphical launcher (`wakfu_launcher.exe`)
- `tools/` — Extraction, XEX analysis, recompilation, shader pipeline, timeout wrapper, and release packaging scripts
- `tests/` — Unit and end-to-end Vulkan rendering/validation CTest suite
- `docs/` — Binary XEX2 & architectural notes ([XEX_ANALYSIS.md](docs/XEX_ANALYSIS.md), [DESIGN.md](DESIGN.md))
