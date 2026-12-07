# VapourSynth R82 GPU 驻留与 Vulkan/CUDA 互操作试点

日期：2026-12-07

## 结论

1. VS R82（本地从源码构建，`work/vk-interop/vs-build82`）具备完整的 GPU 驻留能力：
   `newGPUVideoFrame`、`getGPUPlane`、`exportGPUPlane`（NT handle）、`setGPUPlaneProducer`、
   `getExportableFrameFilter`、`gpuExecPool`/`gpuExecAcquire`/`gpuExecWritesPlane`、
   `exportGPUSemaphore`、`createGPUTimeline`。默认 `getOutputNode()` 会自动插 `GPUDownload`，
   只有 `getOutputNodeEx(sgfAllowGPUResident)` 才拿得到真 GPU 帧（`getFrameResidency` = 1）。
2. 外部 API 可以在同一块卡上零拷贝读写 VS 的 GPU 平面：CUDA 按 `deviceUUID` 对齐设备后，
   `cuImportExternalMemory` + `cuExternalMemoryGetMappedBuffer` 直接拿到平面地址。
3. mpv 侧现状是瓶颈：`video/filter/vf_vapoursynth.c` 只调 `getOutputNode()`，必然 CPU 回读。

## 实测数据

1920×816、30 帧、`GPUUpload + BoxBlur(r64,3pass)`，用 `test/vs_gpu_consume.c`
（VSScript + `getOutputNodeEx`）取帧：

| 取法 | ms/帧 | 帧驻留 |
|---|---|---|
| `getOutputNode`（自动下载） | 7.25 | 0 = CPU |
| `getOutputNodeEx(sgfAllowGPUResident)` | 3.33 | 1 = GPU |
| 纯 CPU 同参数 BoxBlur | 18.76 | 0 |

试点插件 `vsgpucopy.Copy`（`src/vsgpu_pilot.cpp`）：GPU 帧 → CUDA 拷贝 → 新 GPU 帧，输出与源逐平面字节一致。
优化后（按 `memoryId` 缓存导入、VS 时间线信号量代替 `waitGPUFrame`、自建非阻塞流）：

| 分辨率 | Copy 链 | 同链路不做拷贝 | 增量 |
|---|---|---|---|
| 1280×720 | 2.19 ms/帧 | 1.80 ms/帧 | 0.39 ms |
| 1920×1080 | 3.26 ms/帧 | 2.74 ms/帧 | 0.52 ms |

增量即零拷贝层自身成本（逐帧 export + 三平面拷贝 + 时间线信号），远低于原先 5.11 ms 的方案。

## 已落地文件

- `src/vsgpu_pilot.cpp`、`src/build_pilot.bat` → `bin/vsgpucopy.dll`
- `src/build_r82.bat` → `bin/vdlssg_r82.dll`（R82 头文件重编的 vdlssg，源码零改动）
- `work/vk-interop/`：R82 构建、`vs_gpu_consume` 探针、各测试脚本与日志

## 下一步（按优先级）

1. 试点优化：按 `memoryId` 缓存导入、用 `VSGPUTimeline` + 导出信号量替代主机等待，
   目标把拷贝开销压到 1 ms 以内。
2. 在试点里插入 VFG：VS YUV 平面 → GPU 上转 RGB → `nvVFXVideoFrameGeneration` →
   转回 YUV 平面，全程不回读，即 vvfg 的 GPU 驻留输出。
3. mpv `vf_vapoursynth` 改走 `getOutputNodeEx(sgfAllowGPUResident)` + VS Vulkan 导入。

## 环境要点

- Windows 上 VS 扩展模块按 pyd 所在目录解析依赖，包目录必须放齐依赖 DLL（本次复制了
  `/clang64/bin/*.dll`）；`vapoursynth.toml` 的库路径键必须是 `GetModuleFileNameW` 原样的
  反斜杠小写路径，否则 `vspipe`/`mpv` 找不到 Python。
