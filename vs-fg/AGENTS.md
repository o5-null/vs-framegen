# vs-fg（vs-framegen）子项目代理须知

VapourSynth 帧生成插件组源码：六个引擎、七个发布 DLL（ANR 的 D3D12/Vulkan 双后端）。
本仓库是根工作区 `E:\code\dlssg-vfi` 下独立 .git；目录职责总览见 `..\AGENT.md` 的
「工作目录与子项目」，全局文案术语与日志规范同样以 `..\AGENT.md` 为准。

## 布局

| 路径 | 内容 |
| --- | --- |
| `src\common\` `src\gpu\` `src\d3d12\` `src\nvof\` `src\flow\` `src\engines\` `src\experiments\` | 共用核心与 ABI、GPU 驻留调度层、D3D12/CUDA/光流工具、各引擎目录（`ngx` `vfg` `fsr4` `anr` `flyhigh` `lsfg`）；分层说明见 `docs\architecture.md` |
| `src\CMakeLists.txt` | CMake + Ninja 构建定义，9 个目标（8 个 DLL + `sront`）及 CPU/GPU 分支源清单 |
| `src\build.bat` | 构建入口（MSVC `vcvars64` + `cmake -G Ninja`），并行且增量；环境变量可覆盖路径，`build.bat <目标>` 只编单个目标 |
| `bin\` | 编译产物：`vdlssg.dll` `vxessfg.dll` `vvfg.dll` `vfsr4.dll` `vanr.dll` `vanrvk.dll` `vflyhigh.dll` 等，**不入库** |
| `bin\dlss45\` `bin\xessfg\` `bin\vfg\` `bin\fsr4\` `bin\anr\` `bin\flyhigh\` | 引擎包（随 DLL 同级布局；插件按 `<DLL 目录>\<引擎>` 找） |
| `docs\` | 架构、日志规范、引擎对比、GPU 驻留笔记（`vdlssg-gpu-resident.md`、`vvfg-gpu-resident.md`） |
| `test\` | `mf6.vpy`、`vfg4.vpy`、`xess4.vpy`、`fsr4.vpy`、`all_engines.py`、`smoke.py` 等 |
| `dist\` | 交付归档 `vs-framegen-<版本>.zip`（发布时由 release 流程生成） |
| `mpv\` | 旧 mpv-lazy 用模板（历史参考，现用模板在 `..\k7sfunc\mpv\portable_config\vs\`） |

## 构建

在 `vs-fg\src\` 下运行 `build.bat`（需要 MSVC x64、NGX SDK、VapourSynth 头）。默认值：
`NGX_SDK=..\..\ngxsdk`、`VS_INCLUDE=E:\code\VFI\.venv\Lib\site-packages\vapoursynth\include`、
`VCVARS=C:\software\msvc\VC\Auxiliary\Build\vcvars64.bat`、`VULKAN_SDK=C:\software\Vulkan-sdk`、
`CUDA_PATH=C:\Program Files\NVIDIA GPU Computing Toolkit\CUDA\v13.2`；GPU 驻留分支还需要
`VS_R82_INCLUDE=C:\msys64\clang64\lib\python3.14\site-packages\vapoursynth\include`。

```bat
cd E:\code\dlssg-vfi\vs-fg\src
build.bat
```

- GPU 分支自动判定：`VS_R82_INCLUDE\VSVulkan4.h`、cuda.h、nvcc 都在才编
  `vdlssg`/`vxessfg`/`vvfg` 的 GPU 驻留分支（`FG_RESIDENT_BUILD`）；缺任一退回 CPU-only 构建。
- 单独编某个目标用 `build.bat <目标>`（如 `build.bat vvfg`，可给多个）；目标清单在
  `src\CMakeLists.txt`。构建树在 `vs-fg\obj\ninja\`（已忽略），改一个文件只重编它并重新链接。
- 构建产物在 `bin\`；**不要提交 DLL/引擎包**（.gitignore 已挡）。

## 两条帧路径（本仓库内）

- **CPU 主线**（`Resident=1` 强制；`Resident=0` 自动且输入 clip 在 CPU 时走此路）：`dlssg_gpu.cpp` /
  `vfg_gpu.cpp` 的 importFrame / copyFrame 上传回读分支，任意 VS 宿主（API 4.2 起）。
- **GPU 驻留 / VK 互操作**（`Resident=2` 强制；`Resident=0` 自动且输入 clip 为 GPU 帧时走此路）：
  `dlssg_gpu.cpp`、`vfg_gpu.cpp` 的 Vulkan 导出导入分支
  （`getVulkanAPI`、`VSVulkanCoreInfo`、`addBorrow`、`VSVulkanExportedSemaphore`）、`vfg_bridge*.cpp`、
  `vsgpu_cu.cpp`；需要 API 4.3/R82 与能接 GPU 帧的宿主。
- `Resident` 语义（见 `src\common\fg_create.cpp`）：`0`（默认）= 自动跟随 clip，GPU 帧强制走设备路径、
  CPU 帧走 CPU 路径；`1` = 强制 CPU 路径；`2` = 强制 GPU 驻留路径。仅带 GPU 驻留桥的引擎
  （`dlss`/`vfg`）接受该参数，其它引擎传入会报错。

判错方向时先读 `..\AGENT.md`「两条路径」与 `docs\vdlssg-gpu-resident.md` / `docs\vvfg-gpu-resident.md`。
测试报告必须写清宿主、`Resident` 值、脚本名。

## 运行与同步

- 改完 `bin\` 的 DLL：CPU 主线包同步到 `..\dev\mpv\vs-plugins\`（或重跑 `mpv-playkit-build.bat d`，
  它从 stage 装配，DLL 来自 `sources.lock.json` 锁的归档或本地 stage）；
  GPU 驻留包同步到 `..\vk-interop\dev\mpv-playkit-resident\vs-plugins\`（`vk-interop\build.ps1 -Target engines` 会自动发）。
- 测试脚本 `test\all_engines.py` 四引擎各起子进程跑一遍；`test\smoke.py` 冒烟。
- VapourSynth R82 核 python：`C:\msys64\clang64\bin\python.exe`；R74：`.venv\Scripts\python.exe`。
- 帧生成插件必须显式 `LoadPlugin`，禁止被 `VAPOURSYNTH_EXTRA_PLUGIN_PATH` autoload（见 `..\vk-interop\AGENTS.md`）。

## 发布

版本号与附件名以 `..\AGENT.md` 的「发布流程（跨仓库）」为准：附件
`vs-framegen-<版本>.zip`，含六个插件与五个引擎包，布局是引擎包与 DLL 同级。
