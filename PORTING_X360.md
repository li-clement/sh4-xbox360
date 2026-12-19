# Silent Hill 4 (`sh4-ps3` → `sh4-x360`) 移植方案（面向 `xsdk` + `macXenos`）

本方案基于当前仓库 `sh4-ps3` 的实际代码结构制定。好消息是：**当前项目已经完成了 80% 最难的跨架构工作**——包括 x86→C 静态重编译（`src/recomp/gen/*.c`）、PowerPC 大端序访客内存宏（`MEM8/16/32/F/D`）、分段 32 位地址查找表、COM 虚表桥接以及 `pl_mpeg` 视频解码。

从 PS3 (Cell PPU + RSX `libgcm`) 迁移到 Xbox 360 (Xenon PowerPC + Xenos GPU)，核心目标是在不碰泄露版官方 XDK 的前提下，采用开源的 **`xenosworks/xsdk`** 构建 `.xex`，并在 macOS 上直接用 **`macXenos`**（Xenia Canary/Edge 的原生 Metal 移植版）做开发与回归测试，最后推到 RGH 实机验收。

---

## 1. 现状盘点：需要动哪些文件？

全仓库检索 `__PS3__` 仅有 **41 处条件编译点**，边界非常干净，静态重编译生成的游戏代码（`src/recomp/gen/*.c`）**一行都不用重新生成**。

| 模块 | 现有 PS3 实现 | 360 移植策略 |
| :--- | :--- | :--- |
| **内存与端序** | `recomp_types.h:415` (`g_ps3_seg_offset[4096]`) | **直接复用**（改为通用 `g_seg_offset[4096]` 或 `__XBOX360__` 共用）；大端 `bswap` 宏原样复用 |
| **宿主线程与内存池** | `src/runtime/host_ps3.c` | 新建 `src/runtime/host_x360.c`，改用 `xsdk` 的线程/互斥锁/条件变量与内存分配（512MB 统一内存） |
| **运行时与入口** | `src/runtime/rt.h`, `rt_core.c` | 新增 `__XBOX360__` 分支，对接 `xsdk_start` 与 `game:\` 文件路径 |
| **Win32 桥接层** | `src/win32/kernel32.c`, `user32.c`, `dinput.c`, `dsound.c`, `dshow.c` | 按需替换底层 OS / 输入 / 音频 / 时钟原语，保留全部 COM 接口与游戏逻辑 |
| **图形后端** | `src/d3d8/d3d8_ps3.c`（自包含 D3D8→RSX） | 新建 `src/d3d8/d3d8_x360.c`（基于 `xsdk` GPU 层，或 `vulkan4xenon`） |
| **着色器** | `shaders/*.vpa`, `*.fpa` + `tools/gen_ps3_vs.py` | 迁移为 GLSL/HLSL，走 `xsdk_add_shaders`（`xost`）编译为 Xenos microcode |
| **构建系统** | `Makefile.ps3` | 新增 `CMakeLists.x360.txt` / `Makefile.x360`，引入 `cmake/xsdk.cmake` 和 `xsdk_add_xex` |

---

## 2. 工具链与 `macXenos` 联调环境搭建

> **重要提示**：`xenosworks/xsdk` 官方构建环境是 **Linux（Debian，或 Windows WSL）**（`tools/toolchain/build.sh` 编译 GCC 15.3 + binutils 2.47 + newlib 4.6 的 `powerpc-xsdk-elf` 工具链），macOS 原生尚未经过官方验证。

在 M1 Max MacBook Pro 上最稳的开发闭环是：
1. **编译环境（Linux ARM64/x86_64 容器）**：
   * 用 **OrbStack / Docker** 起一个 Debian 13 容器，克隆 `xenosworks/xsdk`，在容器内构建 `powerpc-xsdk-elf` 工具链和 `libxsdk.a`。
   * 把当前仓库挂载进容器，编译输出 `sh4-x360.xex` 到宿主目录。
2. **运行与调试环境（原生 `macXenos` 1.3.1+）**：
   * `macXenos` 直接运行在 macOS 15+ Apple Silicon 上（原生 Metal + CoreAudio + 自动绑定性能核）。
   * 打包/运行目录放 `sh4-x360.xex` 以及游戏资源（对应 `game:\` 根目录，复用你 `gog_extracted/` 或 `game/` 里的数据）。
   * 终端实时监控日志：`tail -f ~/Library/Application\ Support/macXenos/xenia.log`（或应用日志目录下的对应日志文件），遇到渲染问题按 `F12` 截图到 `~/Pictures` 对比。
   * **A/B 排错退路**：如果后期碰到 Metal 后端与实机不一致，可从 `macXenos` 源码带 `-DXENIA_GPU_VULKAN=ON` 编一份对照。

---

## 3. 分阶段移植路线图

### Phase 0：`xsdk` 最小冒烟测试（验证 `macXenos` 兼容性）
在动任何 SH4 代码前，先用 `xsdk` 编译自带的 `triangle` / `cube` 示例 `.xex`，直接拖进 `macXenos` 打开（`File > Open`）：
* **重点验证**：`xsdk` 文档曾指出部分 Xenia 构建因缺少真实显示控制器，可能在 `xsdk_splash_show` 或 `xsdk_present_open` 返回 `0xC00000BB` 退出。
* **应对**：如果 `macXenos` 正常出图，说明它可以承担后续 80%+ 的逻辑与渲染回归测试；如果卡在 `splash`/`present_open`，就在 `host_x360.c` / `d3d8_x360.c` 中对模拟器环境做 fallback 或跳过 splash，并保留 RGH 实机作为最终验证。

### Phase 1：骨架编译与大端内存层（无画面跑通启动）
1. **统一分段宏**：在 `src/recomp/gen/recomp_types.h` 与 `src/runtime/rt.h` 中，将 `#if defined(__PS3__)` 扩展为 `#if defined(__PS3__) || defined(__XBOX360__)`，共享 `g_ps3_seg_offset[4096]`（可顺手重命名为 `g_seg_offset` 或加别名宏）和 `host_to_gva`。
2. **编写 `src/runtime/host_x360.c`**：
   * **内存大幅简化**：Xbox 360 拥有 **512 MB 统一物理内存**（CPU/GPU 共享），不再需要像 PS3 那样在 256MB XDR 和 RSX VRAM 之间反复腾挪、做 `heap_arena2` 拆分或自适应 136MB 显存池。直接一次性划出：
     * `img_arena`: `0x00400000..0x01400000` (16 MB，镜像区)
     * `vars_arena`: `0x0EC00000..0x0ED00000` (1 MB)
     * `heap_arena`: `0x10000000..0x20000000` (**256 MB** 连续访客堆，足以轻松吞下两张 4096×4096 `ImageSurface` 的 128 MB + 全部音频/脚本/贴图影子内存！)
   * **线程与同步**：用 `xsdk` 的线程 / 互斥锁 / 条件变量 API（或 newlib/pthread 封装，以你拉取的 `xsdk` 头文件为准）实现 `host_thread_start`、`host_thread_adopt`、`host_thread_pause/resume`。
3. **适配 `rt_core.c` 与 `kernel32.c`**：
   * 将文件路径映射从 PS3 的 `/dev_hdd0/game/...` 改为 Xbox 360 的 `game:\...`（保留现有反斜杠和大小写不敏感匹配逻辑）。
   * 时钟源替换：`dshow.c:66` 里 Cell PPU 硬编码了 79.8 MHz 的 `mftb`；Xbox 360 Xenon 的 Time Base 固定频率是 **49.875 MHz**（`50 MHz` 级别，具体建议直接用 `xsdk` 提供的单调时钟 API）。
4. **验证里程碑**：在 `macXenos` 中启动 `sh4-x360.xex`，日志能打印出加载 `sh4.exe`、分配 256MB 堆、完成 Win32 桥接并进入游戏主循环。

### Phase 2：输入、音频与视频（`win32/` 层）
1. **手柄输入 (`src/win32/dinput.c`)**：
   * 将 PS3 `ioPadGetData` 替换为 `xsdk` 手柄轮询接口（或 `SDL-xenon`），映射到 DirectInput 键盘/手柄状态结构。
2. **音频输出 (`src/win32/dsound.c`)**：
   * `dsound.c` 的软件混音器 `mix()` 已经非常干净，输出固定 **48 kHz 立体声 float32**。
   * 只需将 `ps3_audio_thread` 替换为调用 **`xsdk_audio_*`**（6 声道 48 kHz，把混音好的 L/R 填入前两声道即可）。
3. **过场视频 (`src/win32/dshow.c`)**：
   * `third_party/pl_mpeg/pl_mpeg.h` 是纯 C 单头文件库，**零修改直接复用**。
   * `DSHOW_OUT_RATE` 保持 `48000`。
   * 解码帧投递后同样调用 `d3d8_mark_video_textures_dirty()` 通知 360 渲染后端重传 640×480 视频纹理。

### Phase 3：图形后端迁移（`src/d3d8/d3d8_x360.c`）
这是工作量最集中的部分，但结构可以直接抄 `d3d8_ps3.c`：
1. **保留 80% 纯逻辑部分**：
   * 完整保留 `d3d8_ps3.c` 中的 COM 接口与虚表（`d3d_vt`, `dev_vt`, `tex_vt`, `cube_vt`, `surf_vt`, `vb_vt`, `ib_vt`）、资源槽表 `res_table[65536]`、`StateBlock` 录制/回放、`ps_kind` 像素着色器分类、以及 **CPU 端 `eval_vs_1_1` 软解回退路径**。
2. **先走最快出画面路线（软解 VS + 基础 PS）**：
   * 把 `shaders/sh4_vp.vpa`（透传 MVP + 顶点色 + UV）和 `shaders/sh4_fp.fpa`（`tex * color`）以及 `2x`/`4x` 变体改写成 GLSL/HLSL，用 `xsdk_add_shaders`（`xost`）编译进 `.xex`。
   * 顶点缓冲与索引缓冲直接从访客内存拷贝到写合并（write-combined）或 `xsdk` GPU 可见缓冲区（Xenon 是统一内存，无需像 PS3 那样 `rsxMemalign` 维护两份大显存副本！）。
   * 渲染第一帧：用 `macXenos` 跑通标题画面和片头动画。
3. **纹理上传优化（统一内存红利）**：
   * 支持 `A8R8G8B8`/`X8R8G8B8`（注意字节序与格式 remap）、`R5G6B5`、`A4R4G4B4`、`L8`/`A8`/`A8L8`、`P8`（调色板 CPU 展开）和原生 `DXT1/3/5`。
   * 512MB 统一内存下不需要紧张的 128MB 显存 LRU 淘汰机制，逻辑会比 `d3d8_ps3.c` 精简一半。
4. **Phase 3b：硬件顶点着色器迁移（性能优化）**：
   * 模仿 `tools/gen_ps3_vs.py`，写一个 `tools/gen_x360_vs.py`，把 SH4 `sh4.exe` 里那 **210 个 `vs_1_1` 硬件顶点程序**批量转译为 HLSL/GLSL，再用 `xsdk`/`xost` 离线编译为 Xenos microcode 查表链接，把 `eval_vs_1_1` 软解彻底卸载到 Xenos GPU 上。

### Phase 4：实机验收（RGH Xbox 360）
在 `macXenos` 跑通标题、过场 CG、3D 实景和音频后：
1. 将 `sh4-x360.xex` 和游戏数据推到你的 RGH Xbox 360 硬盘（配合 `net_host.txt` 回传 UDP 日志到 Mac 终端）。
2. 重点对比实机与 `macXenos` 在以下三点的差异：
   * `vs_1_1` 硬件着色器光照与蒙皮结果（Xenos ALU/精度差异）；
   * 纹理字节序与 `DXT1/3/5` 解码（大端 Xenos endian swap 标志）；
   * 6 声道 48 kHz 音频流同步与 `pl_mpeg` 过场帧率。

---

## 4. 移植中容易踩的 4 个坑（提前避雷）

1. **字节序与 GPU 端序（Endian Swap）**：
   Xbox 360 的 Xenon CPU 和 Xenos GPU 都是大端序，而 `sh4.exe` 原始贴图、顶点缓冲、索引缓冲都是小端序。直接喂给 Xenos 时，记得按格式设置对应的 endian swap 标志（或在上传 staging 时用 `__builtin_bswap16/32` 转换），`DXT1/3/5` 块同样需要注意 16-bit swap 语义。
2. **Write-Combined (WC) 内存写惩罚**：
   向 `xsdk` 分配的 GPU/WC 内存逐字段写入会非常慢，沿用你在 `d3d8_ps3.c` 里的好习惯——**先在栈上 L1 缓存批量组装 `vbatch[32]`，再一次性顺序 `memcpy` 进去**（`xsdk` 实测顺序 `memcpy` 到 WC 内存可达 5.6 GB/s）。
3. **Xbox 360 线程堆栈与 TLS**：
   `src/recomp/gen/recomp_types.h` 中所有 x86 寄存器（`g_eax`..`g_edi`、`g_fp_stack`、`g_xmm0`..`g_xmm7`、`g_fs_base`）都是 `RECOMP_TLS`（`__thread`）。在 `host_x360.c` 启动新线程前，先确认 `xsdk` 工具链的 newlib/pthread 对 `__thread` TLS 的支持行为（必要时在首个测试里打印各线程 `&g_eax` 验证地址独立）。
4. **PowerPC 浮点与 `LHS` 停顿**：
   Xenon 与 Cell PPU 同属 PowerPC 家族，同样有严重的 Load-Hit-Store (LHS) 惩罚。保留 `d3d8_ps3.c` 里纯标量 `Vec4` 的写法，避免在同一结构里混用 VMX128 和标量 FPU。

---

## 5. 推荐第一步行动

1. 在 Mac 上用 Docker/OrbStack 起 Debian 容器并构建 `xenosworks/xsdk`（`powerpc-xsdk-elf` 工具链）。
2. 用 `macXenos` 跑通一个最小的 `xsdk` `triangle.xex` 冒烟测试。
3. 新建 `src/runtime/host_x360.c` 和 `CMakeLists.x360.txt`，先把 `sh4-x360.xex` 无画面编出来并在 `macXenos` 里看到启动日志。
