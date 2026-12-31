# vs-fg（vs-framegen）子项目代理须知

VapourSynth 帧生成插件组源码：七个引擎、八个发布 DLL（ANR 的 D3D12/Vulkan 双后端；
FlyHigh / LSFG 引擎包随附件分发）。
本仓库是根工作区 `E:\code\dlssg-vfi` 下独立 .git；目录职责总览见 `..\AGENT.md` 的
「工作目录与子项目」，全局文案术语与日志规范同样以 `..\AGENT.md` 为准。

## 布局

| 路径 | 内容 |
| --- | --- |
| `src\common\` `src\gpu\` `src\d3d12\` `src\nvof\` `src\flow\` `src\engines\` `src\experiments\` | 共用核心与 ABI、GPU 驻留调度层、D3D12/CUDA/光流工具、各引擎目录（`ngx` `vfg` `fsr4` `anr` `flyhigh` `lsfg`）；分层说明见 `docs\architecture.md` |
| `src\CMakeLists.txt` | CMake + Ninja 构建定义，9 个目标（8 个 DLL + `sront`）及 CPU/GPU 分支源清单 |
| `src\build.bat` | 构建入口（MSVC `vcvars64` + `cmake -G Ninja`），并行且增量；环境变量可覆盖路径，`build.bat <目标>` 只编单个目标 |
| `bin\` | 编译产物：`vdlssg.dll` `vxessfg.dll` `vvfg.dll` `vfsr4.dll` `vanr.dll` `vanrvk.dll` `vflyhigh.dll` `vlsfg.dll` 等，**不入库** |
| `bin\dlss45\` `bin\xessfg\` `bin\vfg\` `bin\fsr4\` `bin\anr\` `bin\flyhigh\` `bin\lsfg\` | 引擎包（随 DLL 同级布局；插件按 `<DLL 目录>\<引擎>` 找） |
| `docs\` | 架构、日志规范、引擎对比、GPU 驻留笔记（`vdlssg-gpu-resident.md`、`vvfg-gpu-resident.md`） |
| `test\` | `VSFG_DLSSG.vpy`、`VSFG_XESSFG.vpy`、`VSFG_VFG.vpy`、`VSFG_FSR4.vpy`、`VSFG_FLYHIGH.vpy`、`VSFG_LSFG.vpy`、`VSFG_ANR.vpy`、`all_engines.py`、`smoke.py` 等 |
| `dist\` | 交付归档 `vs-framegen-<版本>.zip`（发布时由 release 流程生成） |
| `mpv\` | mpv 直连 VS 模板 `VSFG_*.vpy`（每个引擎一个，不经过 k7，按 `vs-plugins\` 布局找插件）；`k7f_*.lua` 为旧 k7 前端参考（现用 k7 模板在 `..\k7sfunc\mpv\portable_config\vs\`） |

## 构建

在 `vs-fg\src\` 下运行 `build.bat`（需要 MSVC x64、NGX SDK、VapourSynth 头）。默认值：
`NGX_SDK=..\..\ngxsdk`、`VS_INCLUDE=..\..\.venv\Lib\site-packages\vapoursynth\include`（R82 头）、
`VCVARS=C:\software\msvc\VC\Auxiliary\Build\vcvars64.bat`、`VULKAN_SDK=C:\software\Vulkan-sdk`、
`CUDA_PATH=C:\Program Files\NVIDIA GPU Computing Toolkit\CUDA\v13.2`；GPU 驻留分支还需要
`VS_R82_INCLUDE=C:\msys64\clang64\lib\python3.14\site-packages\vapoursynth\include`。

```bat
cd E:\code\dlssg-vfi\vs-fg\src
build.bat
```

- GPU 分支自动判定：`VS_R82_INCLUDE\VSVulkan4.h`、cuda.h、nvcc 都在才编
  `vdlssg`/`vxessfg`/`vvfg`/`vlsfg` 的 GPU 驻留分支（`FG_RESIDENT_BUILD`）；缺任一退回 CPU-only 构建。
- 单独编某个目标用 `build.bat <目标>`（如 `build.bat vvfg`，可给多个）；目标清单在
  `src\CMakeLists.txt`。构建树在 `vs-fg\obj\ninja\`（已忽略），改一个文件只重编它并重新链接。
- 构建产物在 `bin\`；**不要提交 DLL/引擎包**（.gitignore 已挡）。

## 两条帧路径（本仓库内）

插件已去掉 `resident` 参数：按输入 clip 的帧驻留位置自动选路，不接受脚本强制切路径。

- **CPU 路径**（输入为 CPU 帧，或当前选项不支持 GPU 路径）：`dlssg_gpu.cpp` /
  `vfg_gpu.cpp` 的 importFrame / copyFrame 上传回读分支，任意 VS 宿主（API 4.2 起）；
  插件会打一条 `input frames are CPU resident; falling back to CPU path` warning。
- **GPU 驻留 / VK 互操作**（输入为 GPU 帧，链头由脚本 `std.GPUUpload` / k7
  `VPY_GPU_CHAIN.head()` 上传一次）：`dlssg_gpu.cpp`、`vfg_gpu.cpp` 的 Vulkan 导出导入分支
  （`getVulkanAPI`、`VSVulkanCoreInfo`、`addBorrow`、`VSVulkanExportedSemaphore`）、`vfg_bridge*.cpp`、
  `vsgpu_cu.cpp`；需要 API 4.3/R82 与能接 GPU 帧的宿主。
- 选路在 `src\common\fg_create.cpp`：带 GPU 驻留桥的引擎（`dlss`/`xess`/`vfg`/`lsfg`）看到 GPU
  输入帧就走设备路径、CPU 帧走 CPU 路径；`dlss`（含 `provider=mfg`）与 `xess`（含
  `provider=xemfg`）的 D3D12/Vulkan 两条 NGX 通道均支持；`lsfg` 的 3.1 与 4.0 官方 lsfg-vk
  管线支持（4.0 MAKO 备用回退仅 CPU）。`dlss` 的 `sr` 与 `lsfg` 的 `lanes>1` 只支持 CPU 路径，
  k7 的 `VPY_GPU_CHAIN` 会在链头前判定并让整链留在 CPU。

判错方向时先读 `..\AGENT.md`「两条路径」与 `docs\vdlssg-gpu-resident.md` / `docs\vvfg-gpu-resident.md`。
测试报告必须写清宿主、输入帧路径（CPU / GPU 链）与脚本名。

## 运行与同步

- 改完 `bin\` 的 DLL：CPU 主线包同步到 `..\dev\mpv\vs-plugins\`（或重跑 `mpv-playkit-build.bat d`，
  它从 stage 装配，DLL 来自 `sources.lock.json` 锁的归档或本地 stage）；
  GPU 驻留包同步到 `..\vk-interop\dev\mpv-playkit-resident\vs-plugins\`（`vk-interop\build.ps1 -Target engines` 会自动发）。
- 测试脚本 `test\all_engines.py` 四引擎各起子进程跑一遍；`test\smoke.py` 冒烟。
- 每个引擎都要有一个独立的 `.vpy` 测试脚本（`test\VSFG_DLSSG.vpy`、`VSFG_XESSFG.vpy`、`VSFG_VFG.vpy`、`VSFG_FSR4.vpy`、`VSFG_FLYHIGH.vpy`、`VSFG_LSFG.vpy`、`VSFG_ANR.vpy`），方便单独测试。
- VS 环境（mpv 里也如此）的 vpy 直接通过 VapourSynth 的 `LoadPlugin` 调用本仓库插件，不经过 k7；不要走 k7 封装。命名统一用 `VSFG_<引擎>.vpy` 前缀，与 k7 的 `MEMC_*.vpy` 区分开。
- VapourSynth R82 核 python：项目 `.venv\Scripts\python.exe`（vapoursynth==82 轮子）或 `C:\msys64\clang64\bin\python.exe`（MSYS2 Python 3.14）；R74 已停用。
- 帧生成插件必须显式 `LoadPlugin`，禁止被 `VAPOURSYNTH_EXTRA_PLUGIN_PATH` autoload（见 `..\vk-interop\AGENTS.md`）。

## 发布

版本号与附件名以 `..\AGENT.md` 的「发布流程（跨仓库）」为准：附件
`vs-framegen-<版本>.zip`，含八个插件与七个引擎包，布局是引擎包与 DLL 同级。
