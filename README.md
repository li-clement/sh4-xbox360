# Silent Hill 4: The Room — Xbox 360 Native Port (xsdk)

**English** | [中文](README_ZH.md)

> **Status: Verified on `macXenos` (macOS native Metal fork of Xenia)—boots, plays FMVs, enters menus, runs the Room 302 cutscene, and supports live gameplay with audio, gamepad input, and saving. This repository contains no copyrighted game files.**

![Silent Hill 4: The Room title screen running in macXenos (Xbox 360)](docs/screenshot_macxenos.png)

## Overview

This project statically recompiles the GOG PC release of *Silent Hill 4: The Room* (`SILENT HILL 4.exe`, 32-bit x86) into C using [xboxrecomp](third_party/xboxrecomp), and cross-compiles it with **[xenosworks/xsdk](https://github.com/xenosworks/xsdk)** into a native Xbox 360 PowerPC executable (`sh4-x360.xex`).

It is **not an emulator**: the game's original x86 machine code is translated function-by-function into C, while the Windows APIs it expects (Direct3D 8, DirectSound, DirectInput, kernel32, user32, DirectShow) are reimplemented in [src/](src) on top of `xsdk` and Xbox 360 hardware APIs—**Xenos GPU** for graphics, **48 kHz 6ch planar audio** for sound, and **`XamInputGetState` / `XamInputSetState`** for gamepad input and rumble.

The runtime started from cutarev's [sh2-nx](https://github.com/cutarev/sh2-nx) / [sh3-nx](https://github.com/cutarev/sh3-nx) (Nintendo Switch) and was ported to Xbox 360:
- [src/runtime/host_x360.c](src/runtime/host_x360.c): Xbox 360 threading, timers, and segmented 32-bit guest memory mapping (256 MB guest heap)
- [src/d3d8/d3d8_x360.c](src/d3d8/d3d8_x360.c): Direct3D 8 → Xenos GPU rendering backend (with `sh4_x360.vert` / `sh4_x360.frag`)
- [CMakeLists.txt](CMakeLists.txt): Xbox 360 CMake build entry point (using `xsdk_add_shaders` and `xsdk_add_xex`)

## Current Status

- **Working on `macXenos`**:
  - Boots into the title screen, plays intro FMVs (`movie/*.pac` MPEG-1 + MP2 via `pl_mpeg`), navigates menus, starts New Game → Easy, renders the intro text and Room 302 cutscene, and enters live Room 302 gameplay at `1280x720` with `hor+` widescreen fix active.
  - **`VdSwap` Compatibility Fallback**: When `xsdk_present_open` times out (`0xC00000B5` in `macXenos` where no hardware display controller exists for LUT autofill), `d3d8_x360.c` falls back to double-buffered `VdSwap` presentation while keeping `xsdk_present_open` intact for real Xbox 360 (RGH) hardware.
  - **eDRAM Backbuffer Preservation**: Saves and restores the backbuffer around offscreen render-target switches (`bb_backup_tex`), fixing the post-cutscene black screen.
  - **Large-Surface Lazy Allocation**: Defers allocation for non-RT surfaces `>= 4 MB` (such as `4096x4096` `ImageSurface`) to prevent OOM crashes during Room 302 rendering.
  - **Gamepad & Right-Stick Camera**: Maps Xbox 360 `thumb_lx`/`thumb_ly` and both `Z`/`Rz` and `Rx`/`Ry` (`0xA36D02F4` / `0xA36D02F5`) DirectInput axes in [src/win32/dinput.c](src/win32/dinput.c), fixing right-stick camera control.
  - **Writable Save Fallback**: Probes whether `game:` is writable on first `save/` access ([src/win32/kernel32.c](src/win32/kernel32.c)). Real Xbox 360 HDD/USB keeps using `game:/save`, while read-only `macXenos`/Xenia automatically redirects to `cache:/save` (copying any existing `game:/save/sh4.sav` once).
  - **Audio**: 48 kHz 6-channel planar output via `xsdk`.

- **Known Active Issues**:
  - **Inspect-text partial black screen**: A partial black region can appear when inspecting objects and displaying text; diagnostic logging (`DBG CLEAR` / `DBG DRAW`) is currently enabled in `d3d8_x360.c`.
  - **Low FPS in dense 3D scenes**: Vertex shaders (`vs_1_1`) are currently evaluated on the CPU (`eval_vs_1_1`, ~9–20 interpreted instructions/vertex across 70K–105K vertices/frame), bringing heavy Room 302 views down to ~10–18 FPS on `macXenos`.
  - **Real hardware**: Untested on physical Xbox 360 (RGH) hardware so far; `xsdk_present_open` and `game:/save` paths are preserved for it.

## Building

Generated recompiled sources (`src/recomp/gen/`) are not checked into git. Regenerate them from your own `SILENT HILL 4.exe` first, then build `sh4-x360.xex` in a Linux environment (or container) with `xenosworks/xsdk` and `glslang-tools` installed:

```sh
# 1. Generate C code from your GOG copy of Silent Hill 4
python3 -m venv .venv && .venv/bin/pip install capstone
cp "/path/to/Silent Hill 4/SILENT HILL 4.exe" game/sh4.exe
ROOT=$PWD sh tools/regen.sh

# 2. Configure and build sh4-x360.xex with xsdk
cmake -B build-x360 -S . \
  -DCMAKE_TOOLCHAIN_FILE=$HOME/xsdk/cmake/xsdk.cmake \
  -DXSDK_TOOLCHAIN=$HOME/xsdk-gcc
cmake --build build-x360 -j$(nproc)
```

### Build Notes

- **Compiler flags**: Runtime code compiles at `-O2 -fwrapv -fno-strict-aliasing -Wno-nonnull`; generated `src/recomp/gen/*.c` files compile at `-O1 -fwrapv -fno-strict-aliasing -w`.
- **Shaders**: [src/d3d8/sh4_x360.vert](src/d3d8/sh4_x360.vert) and [src/d3d8/sh4_x360.frag](src/d3d8/sh4_x360.frag) are compiled via `xsdk_add_shaders` (requires `glslang-tools`).
- **Build output**: `build-x360/sh4-x360.xex`.

## Running in `macXenos`

Place `sh4-x360.xex` alongside your GOG game files and open it in `macXenos` (**File > Open**):

```text
sh4-x360.xex     built executable
sh4.exe          "SILENT HILL 4.exe" from the GOG install, renamed
input.ini
sh4_caps.dat
data/            ~1.2 GB
demo/            ~1.7 GB
sound/           ~35 MB
movie/           optional, ~620 MB
save/            optional initial save folder (runtime falls back to cache:/save if game: is read-only)
sh4.ini          optional config file
```

### Logs & Saves on `macXenos`

- **Runtime log**: `~/Library/Application Support/macXenos/cache/5853444B/sh4-x360.log`
- **Emulator log**: `~/Library/Application Support/macXenos/xenia.log`
- **Saves**: `~/Library/Application Support/macXenos/cache/5853444B/save/sh4.sav` (when `game:` is read-only)

### `sh4.ini` Options

```ini
resolution=1280x720
trace=0
```

- `resolution`: Defaults to `1280x720` (supported range: `320x240` to `1920x1440`). Controls render resolution and `hor+` widescreen calculations.
- `trace`: Set to `1` to log bridged Win32/D3D8 calls (very slow; debugging only).

## Widescreen Fix

Ported from ThirteenAG's [SilentHill4.WidescreenFix](https://github.com/ThirteenAG/WidescreenFixesPack):
- Renders at `resolution=` from `sh4.ini`, ignoring the in-game Resolution menu setting.
- For aspect ratios wider than `4:3`, expands the camera horizontally (`hor+`), keeps menus/HUD/text centered in a `4:3` safe area, stretches full-screen fades/filters to fill the screen, and skips `4:3` letterbox bars.
- At `resolution=640x480` or any `4:3` resolution, values revert to stock `4:3`.

## What's Not in This Repo

Game assets, the GOG installer/extracted files, generated `src/recomp/gen/` sources, build directories (`build-x360/`), logs, and `.xex` binaries are excluded via [.gitignore](.gitignore). Bring your own legal GOG copy of *Silent Hill 4: The Room* and build locally.

## Credits

- **[xenosworks/xsdk](https://github.com/xenosworks/xsdk)**: Xbox 360 open-source SDK and toolchain.
- **[Xenia](https://github.com/xenia-project/xenia) / macXenos**: Xbox 360 emulator used for macOS Metal testing.
- **cutarev**: [sh2-nx](https://github.com/cutarev/sh2-nx) / [sh3-nx](https://github.com/cutarev/sh3-nx) runtime framework and `xboxrecomp` patches.
- **sp00nznet**: [xboxrecomp](third_party/xboxrecomp) x86-to-C static recompiler.
- **ThirteenAG**: [SilentHill4.WidescreenFix](https://github.com/ThirteenAG/WidescreenFixesPack).
