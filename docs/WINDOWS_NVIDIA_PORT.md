# Gran Turismo 6 — Windows x86-64 + NVIDIA RTX 60 FPS 原生移植与迁移指南

> **100% 原生静态重编译（零 RPCS3）**：PPU/SPU 已重编译为原生 C/C++（x86-64 AVX2 + SPU `musttail` 尾调用分发），图形后端采用针对 **NVIDIA RTX 20/30/40/50 系列深度优化的 Vulkan 1.3 引擎**，音频使用原生 **WASAPI**，输入使用原生 **XInput 手柄 + 键盘**。
>
> macOS ARM64 200 连测验证通过的基线已完整保留于 `gt6-tree/backups/macos-200pass/`，且同一份源码仓库同时兼容 macOS (Metal) 与 Windows (Vulkan 1.3)。

---

## 1. 从 Mac 迁移到 Windows PC 需要拷贝哪些目录？

不需要重新解包光盘，也不需要重新反编译/静态重编译 PPU/SPU（`gt6-tree/recomp/` 下的 C/C++ 源码是平台无关的，可直接被 Windows `clang-cl` 编译为 AVX2 x86-64 机器码）。

在 Windows 上保持相同的顶层目录结构（例如 `D:\GT6RE\`）：

| 目录 / 文件 | 大小参考 | 是否必须 | 说明 |
|---|---:|:-:|---|
| `gt6-macos/` | ~150 MB | **必须** | 含本仓库源码、`third_party/ps3recomp`、Windows 脚本（**注意不要在 `third_party/ps3recomp` 内执行 `git commit`，保持其 `HEAD` 与 `translate.json` 一致**） |
| `Play_GT6_Windows_NVIDIA.bat` | 1 KB | **必须** | 双击一键启动脚本 |
| `gt6-tree/dev_bdvd/` | ~14 GB | **必须** | GT6 光盘资产（含 `GT.VOL`） |
| `gt6-tree/decrypted/` | ~21 MB | **必须** | 解密后的 `EMAIN.SELF.elf` |
| `gt6-tree/recomp/` | ~379 MB | **必须** | 已提升的 PPU/SPU C/C++ 源码与 `translate.json`（免重编译时间） |
| `gt6-tree/play-user/` | ~1 GB | **推荐** | 你的 GT6 游戏存档与已安装数据（保留所有已购车辆与进度） |
| `gt6-tree/play-seed/` | ~453 MB | 可选 | 初始干净存档种子 |
| `gt6-mods/` | 按需 | 可选 | 若启用了 VFS 覆盖 Mod |
| `gt6-tree/port-build/` | 452 MB | **不需要** | macOS ARM64 构建产物 |
| `gt6-tree/runs/` | 4.7 GB | **不需要** | macOS 200 次压测历史日志 |
| `gt6-tree/backups/` | 188 MB | **不需要** | macOS 基线归档（留在 Mac 上即可） |
| `gt6-tree/shader-cache/` | 430 MB | **不需要** | macOS Metal 缓存；Windows 会自动在 `shader-cache/win-nvidia/` 生成原生 NVIDIA SASS + SPIR-V 缓存 |

---

## 2. Windows 端三步上手（安装依赖 → 编译 → 60 FPS 开玩）

### 第 1 步：检查并安装工具链（PowerShell）

在 Windows 上右键打开 PowerShell（进入 `D:\GT6RE\gt6-macos`）：

```powershell
# 仅检查环境与已拷贝的资产
powershell -ExecutionPolicy Bypass -File .\scripts\win_setup.ps1

# 自动通过 winget 安装缺失的 LLVM (clang-cl)、CMake、Ninja、LunarG Vulkan SDK
powershell -ExecutionPolicy Bypass -File .\scripts\win_setup.ps1 -Install
```

> **重要要求**：
> 1. **必须使用 LLVM `clang-cl`**（不能用 MSVC `cl.exe`）：SPU 高速分发器 `spu_dispatch_mt.c` 依赖 Clang 的 `__attribute__((musttail))`、128-bit 整数和 `__atomic_*` 内建函数。
> 2. **需要 Visual Studio 2022 Build Tools**（仅勾选“使用 C++ 的桌面开发”提供 Windows SDK 与 UCRT 头文件/库），`win_build.ps1` 会自动导入 `vcvars64.bat`，无需手动打开开发者命令行。
> 3. **LunarG Vulkan SDK** 安装时请确保包含默认勾选的 `glslang` / Shader Toolchain（提供 `Lib\glslang.lib`、`Lib\SPIRV.lib`，用于 RSX HLSL → SPIR-V 编译）。
> 4. **安装完成后请重新打开一个新的 PowerShell 窗口**，确保 `PATH` 和 `VULKAN_SDK` 环境变量生效。

### 第 2 步：一键原生编译 `gt6.exe`

```powershell
powershell -ExecutionPolicy Bypass -File .\scripts\win_build.ps1
```

脚本会自动：
- 检测 NVIDIA Vulkan SDK（`$env:VULKAN_SDK` 或 `C:\VulkanSDK\*`）与 Visual Studio x64 SDK/UCRT；
- 使用 `clang-cl` + `lld-link` + `Ninja` 全核并行编译，开启 `/arch:AVX2`、`-O3`（SPU `musttail` 分发）、`-O2 -DPPU_FAST_FP`（PPU 提升代码）；
- 输出原生可执行文件：`D:\GT6RE\gt6-tree\port-build-win\port\gt6.exe`。

可选参数：
- `-Clean`：清空旧构建目录重新编译
- `-BuildType RelWithDebInfo`：生成带 PDB 符号的发布版用于性能剖析

### 第 3 步：一键 60 FPS 启动！

直接双击 `D:\GT6RE\Play_GT6_Windows_NVIDIA.bat`，或在 PowerShell 中自定义分辨率和参数：

```powershell
# 默认 1080p60 + MAILBOX 低延迟无撕裂
.\gt6-macos\scripts\win_play.ps1

# 4K (2160p) 全屏 + 性能监控遥测
.\gt6-macos\scripts\win_play.ps1 -Res 2160 -Fullscreen -Perf

# 若想锁定垂直同步避免高刷屏空转，可用 FIFO
.\gt6-macos\scripts\win_play.ps1 -PresentMode fifo
```

---

## 3. 专为 NVIDIA RTX 打造的底层性能优化

| 子系统 | 具体实现与收益 |
|---|---|
| **NVIDIA 独显优先选择** | 混合显卡笔记本/台式机自动优先锁定 `vendorID == 0x10DE` 独显，可通过 `PS3RECOMP_VK_DEVICE=<idx>` 手动覆盖 |
| **Vulkan 1.3 动态图元拓扑** | 利用 Vulkan 1.3 核心 `VK_DYNAMIC_STATE_PRIMITIVE_TOPOLOGY`（按 POINT/LINE/TRIANGLE 拓扑类合并），PSO 编译量大幅下降、首帧卡顿更少 |
| **3 槽位异步指令环 (`VK_EB_SLOTS=3`)** | CPU 录制帧 N 时 NVIDIA GPU 并行执行帧 N-1 / N-2；不再每次 draw 后 `vkWaitForFences` 阻塞；销毁资源延迟至对应槽位 fence 完成后自动释放 |
| **RenderPass 自动合并** | 连续绘制共享同一 `(Framebuffer, RenderPass)` 时保持 RenderPass 打开，消除 GT6 每帧上千次冗余 `vkCmdBeginRenderPass / EndRenderPass` 与全局管线屏障 |
| **64 MB 设备本地 VRAM Slab 分配器** | 规避 NVIDIA 驱动 `maxMemoryAllocationCount = 4096` 硬上限；所有纹理、RenderTarget、Cube/3D 贴图及静态赛道/车辆网格均子分配到 64 MB `DEVICE_LOCAL` GDDR6/6X 显存块中（严格遵守 `bufferImageGranularity`） |
| **持久化 NVIDIA SASS 管线缓存** | 自动读写 `shader-cache\win-nvidia\vk_pipeline_cache.bin`（`VkPipelineCache`）+ `spirv\` 磁盘缓存；第二次进赛道实现接近零编译卡顿 |
| **零回读直通呈现 + `MAILBOX`** | 实时窗口呈现跳过全帧 GPU→CPU `readback` 拷贝，直接 `vkCmdBlitImage` 保持宽高比输出至 Swapchain，默认 `VK_PRESENT_MODE_MAILBOX_KHR`（低延迟 + 无撕裂） |
| **16x 硬件各向异性过滤** | 默认开启 `PS3_ANISO=16`，赛道沥青与路肩贴图在 1080p/4K 下清晰锐利 |
| **Windows 10/11 零拷贝原子按需分页** | `sys_mmapper_pf.c` 使用 `VirtualAlloc2(MEM_RESERVE_PLACEHOLDER)` + `MapViewOfFile3(MEM_REPLACE_PLACEHOLDER)` 实现与 macOS `mach_vm_remap` 等价的零拷贝原子映射，配合 256 MB 预留 Guest 栈与高精度 QPC FIFO 唤醒 |
| **60 FPS 解锁与高优先级线程** | 默认开启 `GT6_UNLOCK_60FPS=1`，主渲染/SPU/RSX 线程自动提升优先级并命名（可在 Visual Studio / Tracy / Nsight 中直接按名识别） |

---

## 4. 快捷键与操作说明

- **窗口快捷键**：
  - `Alt + Enter` 或 `F11`：无边框全屏 / 窗口切换
  - `F3`：开关标题栏实时性能遥测（FPS / Vulkan 版本 / RTX 型号 / 分辨率 / 已编译 PSO 数 / VRAM 64 MB Slab 占用数）
  - `Alt + F4` 或点击窗口关闭按钮：安全退出并保存 `VkPipelineCache` 管线缓存
- **手柄与键盘**：
  - 原生自动识别 **Xbox / XInput 手柄**（即插即用）
  - 未接手柄时键盘自动生效：方向键 = 十字键/转向，`Space`/`Z` = ✕，`X`/`Esc` = ○，`A` = □（刹车），`S` = △，`Q`/`W` = L1/R1，`1`/`2` = L2/R2，`Enter` = START，`Tab` = SELECT

---

## 5. NVIDIA 控制面板推荐设置（可选）

为 `gt6.exe` 在 **NVIDIA 控制面板 → 管理 3D 设置 → 程序设置** 中推荐：
- **电源管理模式**：最高性能优先（Prefer maximum performance）
- **低延迟模式**：开启（On）或 超高（Ultra）
- **着色器缓存大小**（全局设置）：10 GB 或 无限制（配合本端口的 `VkPipelineCache` 双重加速）
- **Vulkan/OpenGL 现行方法**：自动（或“优先在 DXGI 交换链上分层”以便配合 G-SYNC 窗口模式）

---

## 6. 调试与性能剖析

- **开启内置实时性能账本（每秒写入 JSONL）**：
  ```powershell
  .\gt6-macos\scripts\win_play.ps1 -Perf
  ```
  输出路径：`gt6-tree\play-user\perf-win.jsonl`，记录每帧 CPU/GPU 时间、RSX 绘制数、PSO 编译耗时、每线程 CPU 占比以及卡死自动堆栈抓拍（`[perf-spin]`）。
- **常用诊断环境变量**：
  - `PS3RECOMP_VK_NO_DYN_TOPO=1`：关闭 Vulkan 1.3 动态拓扑回退静态拓扑槽位
  - `VK_DRAW_BATCH=0`：关闭 3 槽位批处理，退回逐 draw 同步模式（用于定位渲染问题）
  - `PS3RECOMP_VK_PRESENT_MODE=fifo`：强制垂直同步
  - `PS3_ANISO=1`：关闭各向异性过滤
  - `GT6_UNLOCK_60FPS=0`：恢复原版帧率上限
