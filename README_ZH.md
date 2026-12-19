# Silent Hill 4: The Room — Xbox 360 原生移植版（xsdk）

[English](README.md) | **中文**

> **状态：已在 `macXenos`（Xenia 的 macOS Metal 原生分支）验证通过——可正常启动、播放过场动画、进入菜单、播放 302 房间过场并进入实机游玩（含音频、手柄输入与存档）。本仓库不包含任何游戏本体文件。**

![Silent Hill 4: The Room 在 macXenos (Xbox 360) 上的标题画面](docs/screenshot_macxenos.png)

## 这是什么

本项目将 GOG 版 PC《Silent Hill 4: The Room》的 `SILENT HILL 4.exe`（32 位 x86）通过 [xboxrecomp](third_party/xboxrecomp) 静态重编译为 C 代码，再使用 **[xenosworks/xsdk](https://github.com/xenosworks/xsdk)** 交叉编译为运行在 Xbox 360 PowerPC 上的原生程序（`sh4-x360.xex`）。

它**不是模拟器**：游戏自身的 x86 机器码被逐函数静态翻译为 C 函数，而游戏依赖的 Windows API 与组件（Direct3D 8、DirectSound、DirectInput、kernel32、user32、DirectShow）由 [src/](src) 下的原生实现接管——分别映射到 **Xenos GPU**（图形）、**48 kHz 6ch 平面音频**（声音）以及 **`XamInputGetState` / `XamInputSetState`**（手柄输入与震动）。

运行时架构源自 cutarev 的 [sh2-nx](https://github.com/cutarev/sh2-nx) / [sh3-nx](https://github.com/cutarev/sh3-nx)（Nintendo Switch），并完整移植到 Xbox 360：
- [src/runtime/host_x360.c](src/runtime/host_x360.c)：Xbox 360 线程管理、定时器与 32 位访客内存映射（256 MB 访客堆）
- [src/d3d8/d3d8_x360.c](src/d3d8/d3d8_x360.c)：Direct3D 8 → Xenos GPU 渲染后端（配合 `sh4_x360.vert` / `sh4_x360.frag`）
- [CMakeLists.txt](CMakeLists.txt)：Xbox 360 CMake 构建入口（调用 `xsdk_add_shaders` 与 `xsdk_add_xex`）

## 当前状态

- **`macXenos` 已验证项**：
  - 正常启动至标题画面、播放开场过场动画（`movie/*.pac` MPEG-1 + MP2，`pl_mpeg` 解码）、进入菜单、选择 New Game → Easy、显示开场文字、播放 302 房间过场并进入 302 房间实机游玩（默认 `1280x720`，`hor+` 宽屏修复生效）。
  - **`VdSwap` 呈递兼容回退**：在 `macXenos` 上因缺少硬件显示控制器导致 `xsdk_present_open` 超时（`0xC00000B5`）时，`d3d8_x360.c` 会自动回退为双缓冲 `VdSwap` 提交帧；RGH 实机仍保留完整的 `xsdk_present_open` 路径。
  - **eDRAM 后缓冲保存与恢复**：在离屏 RenderTarget 切换前后保存并恢复后缓冲（`bb_backup_tex`），修复了过场结束后的黑屏问题。
  - **大尺寸非 RT 表面延迟分配**：对 `>= 4 MB` 的非渲染目标表面（如 `4096x4096` `ImageSurface`）采用延迟分配，修复了 302 房间中的 OOM 闪退。
  - **手柄与右摇杆视角修复**：在 [src/win32/dinput.c](src/win32/dinput.c) 中补全了 `RxAxis` / `RyAxis`（`0xA36D02F4` / `0xA36D02F5`）与 `Z` / `Rz` 到右摇杆的映射，修复了右摇杆无法操作视角的问题。
  - **只读 `game:` 存档回退**：首次访问 `save/` 时探测 `game:` 是否可写（[src/win32/kernel32.c](src/win32/kernel32.c)）。RGH 实机继续使用 `game:/save`；在 `game:` 只读的 `macXenos` / Xenia 中自动切换至 `cache:/save`（并在首次回退时自动复制已有的 `game:/save/sh4.sav`）。
  - **音频输出**：通过 `xsdk` 输出 48 kHz 6 声道平面音频。

- **已知待处理问题**：
  - **检查物体显示文字时局部黑屏**：正在排查中，`d3d8_x360.c` 已开启低 Draw 帧的 `DBG CLEAR / DBG DRAW` 诊断日志。
  - **复杂场景帧数偏低**：顶点着色器（`vs_1_1`）目前在 CPU 端通过 `eval_vs_1_1` 解释执行（每顶点 9–20 条指令，302 房间每帧约 7 万–10.5 万顶点），重场景下帧数约 10–18 FPS。
  - **真机实测**：暂未在 Xbox 360（RGH）实机上验证，代码中已保留实机对应的 `xsdk_present_open` 与 `game:/save` 路径。

## 构建指南

仓库不包含自动生成的重编译源码（`src/recomp/gen/`）。请先从正版 `SILENT HILL 4.exe` 生成 C 代码，再在安装了 `xenosworks/xsdk` 与 `glslang-tools` 的 Linux 环境或容器中编译：

```sh
# 1. 从 GOG 版 Silent Hill 4 生成重编译 C 代码
python3 -m venv .venv && .venv/bin/pip install capstone
cp "/path/to/Silent Hill 4/SILENT HILL 4.exe" game/sh4.exe
ROOT=$PWD sh tools/regen.sh

# 2. 使用 xsdk 配置并编译 sh4-x360.xex
cmake -B build-x360 -S . \
  -DCMAKE_TOOLCHAIN_FILE=$HOME/xsdk/cmake/xsdk.cmake \
  -DXSDK_TOOLCHAIN=$HOME/xsdk-gcc
cmake --build build-x360 -j$(nproc)
```

### 构建说明

- **编译选项**：运行时代码使用 `-O2 -fwrapv -fno-strict-aliasing -Wno-nonnull`；生成的 `src/recomp/gen/*.c` 单独使用 `-O1 -fwrapv -fno-strict-aliasing -w`。
- **着色器**：[src/d3d8/sh4_x360.vert](src/d3d8/sh4_x360.vert) 与 [src/d3d8/sh4_x360.frag](src/d3d8/sh4_x360.frag) 由 `xsdk_add_shaders` 编译（依赖 `glslang-tools`）。
- **构建产物**：`build-x360/sh4-x360.xex`。

## 在 `macXenos` 中运行

将 `sh4-x360.xex` 与 GOG 版游戏文件放在同一目录下，然后在 `macXenos` 中通过 **File > Open** 打开：

```text
sh4-x360.xex     编译生成的可执行文件
sh4.exe          GOG 安装目录中的 "SILENT HILL 4.exe"（重命名为 sh4.exe）
input.ini
sh4_caps.dat
data/            约 1.2 GB
demo/            约 1.7 GB
sound/           约 35 MB
movie/           可选，约 620 MB
save/            可选初始存档目录（game: 只读时会自动回退到 cache:/save）
sh4.ini          可选配置文件
```

### `macXenos` 日志与存档路径

- **运行日志**：`~/Library/Application Support/macXenos/cache/5853444B/sh4-x360.log`
- **模拟器日志**：`~/Library/Application Support/macXenos/xenia.log`
- **存档文件**：`~/Library/Application Support/macXenos/cache/5853444B/save/sh4.sav`（`game:` 只读时）

### `sh4.ini` 配置项

```ini
resolution=1280x720
trace=0
```

- `resolution`：默认 `1280x720`，支持范围 `320x240` 至 `1920x1440`。控制渲染分辨率与 `hor+` 宽屏比例计算。
- `trace`：设为 `1` 时逐条记录 Win32/D3D8 桥接调用（会显著拖慢帧率，仅用于调试）。

## 宽屏适配（Widescreen Fix）

移植自 ThirteenAG 的 [SilentHill4.WidescreenFix](https://github.com/ThirteenAG/WidescreenFixesPack)：
- 始终按 `sh4.ini` 中的 `resolution=` 渲染，忽略游戏内菜单的 Resolution 选项。
- 宽高比大于 `4:3` 时启用横向扩展（`hor+`），菜单/HUD/文字保持居中 `4:3` 安全区，全屏淡入淡出与后期滤镜铺满整屏，并跳过 `4:3` 黑边。
- 设置为 `resolution=640x480` 或其他 `4:3` 分辨率时，回退为原版 `4:3` 行为。

## 仓库内容说明

游戏本体、GOG 安装目录、自动生成的 `src/recomp/gen/`、构建目录（`build-x360/`）、日志文件以及 `.xex` 产物均已通过 [.gitignore](.gitignore) 排除，不会提交到仓库。请自备正版 GOG《Silent Hill 4: The Room》并在本地构建。

## 致谢

- **[xenosworks/xsdk](https://github.com/xenosworks/xsdk)**：Xbox 360 开源 SDK 与工具链。
- **[Xenia](https://github.com/xenia-project/xenia) / macXenos**：用于 macOS Metal 验证测试的 Xbox 360 模拟器。
- **cutarev**：[sh2-nx](https://github.com/cutarev/sh2-nx) / [sh3-nx](https://github.com/cutarev/sh3-nx) 运行时框架与 `xboxrecomp` 补丁。
- **sp00nznet**：[xboxrecomp](third_party/xboxrecomp)（x86 → C 静态重编译器）。
- **ThirteenAG**：[SilentHill4.WidescreenFix](https://github.com/ThirteenAG/WidescreenFixesPack)。
