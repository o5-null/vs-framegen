# vsaji 升级 aji v0.35.1（原生 CUDA 独立引擎）

日期：2026-12-30

## 结论

vsaji 已切到 aji v0.35.1（commit `db68893`，API 9）。该版本把原生 CUDA 引擎独立为 `aji_cuda.dll`，`manual` 中的 `cuda` 语义也随之上移，因此 vsaji 侧做了对应调整并更新了打包、文档与本地播放器测试包。

## 变更

- `scripts/fetch-aji.ps1`：钉死 v0.35.1 / `db68893` / API 9 / `aji.h` sha256；新增 `-SkipRuntime`（仅拉 `src/aji.h` 用于头文件更新）。
- `src/plugin.cpp`：`pick_auto` 优先 `aji_cuda.dll`（或 `aji_trt.dll`），cc≥8 走 `CUDA` 并置 `native=1`；旧卡按可用性回退 `TensorRT-RTX` / 非 native `CUDA`，否则报算力不足。`backend_dll("CUDA")` 改认 `aji_cuda.dll`；`native`/`cuda`/`cuda-native` 归一到 `CUDA`；`Conf` 缺省/未知后端回退 `CUDA`；`Version()` 的 `backends` 增加 `CUDA`（`aji_cuda.dll` 存在时）并保留 legacy `TensorRT`。
- `src/runtime_conf.cpp|.h`：`canonical_backend` 与 `conf_backend` 归一化口径同步。
- `scripts/pack.ps1`：默认包补齐 `aji_cuda.dll` 并平铺五后端 DLL；`-NoTensorRT` 产出纯 CUDA 小包（18 文件 108.7 MB）；默认包 31 文件 482.6 MB；`-FullTensorRT`、`-WithBuilderResources` 保留。
- `AGENTS.md` / `README.md`：版本表、资产哈希、布局、后端取值、auto 梯队、整帧模型限制说明同步。
- 本地播放器测试包 `dev/mpv/vs-plugins/aji` 已从 `dist/aji` 同步（含 `aji_cuda.dll`、`aji_gpu.cubin`、新 `vsaji.dll`）。

## 验证

| 项目 | 结果 |
| --- | --- |
| RIFE_AJI（R82 python，8 源帧，M=2） | 15 帧，21.6 ms/帧；`Version()` backend=CUDA，gpu=1，无 warning |
| Upscale（R82 python，auto，640x360→1280x720，4 帧） | 通过，1.2 ms/输出帧（首帧 175.8 ms） |
| R82 `check-load.py` | 函数齐全，`gpu=1`，PASS |
| 纯 CUDA 包（`-NoTensorRT`，临时目录已删） | RIFE 8 帧成功（`missing=aji_trt.dll; aji_trtrtx.dll`），Upscale auto 成功 |
| CPU 上传/下载加速（2026-12-30） | 逐帧哈希与旧 DLL 全等；1080p RIFE 5.89→5.35 ms/输出帧，1080p→4K Upscale 8.63→7.96 ms/帧，详见 `docs/vsaji-cpu-accel-2026-12-30.md` |

注：项目统一使用 R82/API 4.3（不再使用 R74/API 4.2）；构建默认头已改为 `C:\msys64\clang64\include\vapoursynth`，不再需要 `-VsInclude`。

## 备注

- 整帧模型（ESRGAN/FDAT/HAT/DAT）没有原生内核，在纯 CUDA 包（`-NoTensorRT`）下无法使用；需要这类模型时用默认 TensorRT 运行时包。SPAN / SPANF3 / Compact 这类降级 conv 网才有原生内核。
- `vsaji/bin/` 已加入 `.gitignore`（构建产物）。
- `scripts/build-plugin.ps1` / `src/build.bat` 默认头改为 `C:\msys64\clang64\include\vapoursynth`；测试脚本说明统一改用 `C:\msys64\clang64\bin\python.exe`；`vsaji/AGENTS.md` 已固化这套 R82 路径，不再使用 R74。
