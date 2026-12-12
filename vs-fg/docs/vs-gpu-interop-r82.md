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

- `src/vsgpu_pilot.cpp`、`src/vsgpu_cu.{h,cpp}`、`src/yuv_kernels.cu`、`src/build_pilot.bat`
  → `bin/vsgpucopy.dll` 与 `bin/vsgpu_kernels.cubin`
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

## 转换核与模块拆分

`vsgpu_cu.{h,cpp}` 收口 CUDA 入口表、平面/信号量导入缓存与 cubin 加载；`yuv_kernels.cu` 只放
`yuv_to_rgb`、`rgb_to_yuv` 两个核（`nvcc -cubin -arch=sm_86`，RTX 3080 是 sm_86）；
`vsgpu_pilot.cpp` 只做编排。

- `vsgpucopy.ToRGB(clip, matrix=1|2|3)` → `RGBS`。VS 没有整数平面 RGB，浮点平面的量纲正好是
  VFG 内部用的那套。
- `vsgpucopy.FromRGB(clip, subsampling=0|1|2, depth=8..16, matrix=...)` → YUV，色度按
  子采样块左上角取值（最近邻）。

验证（640×360 阶梯图）：ToRGB 与 CPU 公式最大误差 1e-5；ToRGB→FromRGB 往返三平面逐样本差 0；
10 bit 黑（Y=64）→0.0009、白（Y=940）→0.998，说明 VS 的 16 bit 容器存的是 `2^bits-1` 原值，
不是左移过的值。

两个实现坑：导出平面带 `offset`，核里必须用 `base+offset`（漏掉会读到垃圾，表现为 G 变负）；
G 的系数是 Cb 用 `-2*kb*(1-kb)/kg`、Cr 用 `-2*kr*(1-kr)/kg`，写反会让绿色整体偏移。

性能（30 帧均值）：720p Copy 1.03 / ToRGB 0.87 ms；1080p Copy 1.83 / ToRGB 13.5 ms（均值 8.06，
峰值 89.7）。1080p 的波动来自 VS 对 25 MB 浮点 RGB 平面逐帧 export 的显存记账
（`VS_GPU_IMPORT_CHARGED_AGAIN 1`），不是核本身；VFG 自己持有 surface 时没有这笔开销。

## 接入 VFG：GPU 驻留插帧

`vsgpucopy.Interp(clip)` 做 2× 插帧：偶数帧原样拷贝，奇数帧把前后两帧用核转成打包 RGBA 写进
`VfgSession::deviceSrcSlot(0/1)`，调 `generateDevice(1)` 插一张，再从 `deviceDstSlot(0)` 用核转回 YUV。
全程 GPU 帧，没有 CPU 回读（测试里只有 `GPUDownload` 读数那一层）。

验证：两帧亮度 40 / 100 的合成片段，输出三帧亮度 `[40, 77, 100]`，中间值由引擎自己插出来。

耗时（会话表面复用后）：720p 4.84 ms/插帧帧，1080p 7.38 ms/插帧帧，随面积近似线性——之前
`ToRGB` 在 1080p 的 13.5 ms/89 ms 尖峰没有再出现，说明那是浮点 RGB 平面逐帧 export 的记账，
不是核或引擎的成本。

两个坑：`VfgSession::acquire` 之后必须 `prepare()`，否则 `deviceSrcSlot` 返回 0、核直接踩空
（表现为 `cuStreamSynchronize failed`）；会话会在本线程切换当前 CUDA 上下文，每次走自己的流之前
都要 `cuCtxSetCurrent`，`generateDevice` 回来后也要重新绑。
