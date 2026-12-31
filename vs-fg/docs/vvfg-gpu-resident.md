# vvfg 的 GPU 驻留路径（VapourSynth 4.3 / Vulkan ↔ CUDA 零拷贝）

> **2027-01-01 迁移说明**：插件已去掉 `resident` 参数，改为按输入帧是否 `gpu_resident`
> 自动选 CPU/GPU 路径；链头上传由脚本 `std.GPUUpload` / `k7f.VPY_GPU_CHAIN.head()` 负责。
> 下文历史记录中的 `resident=0/1/2` 是迁移前语义，现行结构与验证见根工作区
> `docs/gpu-frame-chain-detection-2027-01-01.md`。

日期：2026-12-09

## 结论

`vvfg.FrameGen` 现在有两条路径，同一条剪辑由帧的驻留位置自动选择：

| 输入帧 | 行为 | 输出帧 |
|---|---|---|
| CPU 帧（普通剪辑） | 原来的 CPU 路径，逐帧上/下载，二进制行为不变 | CPU 帧 |
| GPU 驻留帧（`std.GPUUpLoad()` 之后、或上游 GPU 滤镜） | 零拷贝：导出 NT handle → CUDA 导入 → 三个核（场景测量、YUV→RGBA、RGBA→YUV）→ VFG 会话 → 写回新的 GPU 帧 | GPU 帧 |

两条路径的插帧结果逐像素一致（8 bit 完全一致，10 bit 差 1 个量化步长），因为用的是同一个
VFG 会话、同一组换算标量。

新增参数 `resident:int:opt`：

- `0`（默认）：跟随剪辑。GPU 剪辑走 GPU 路径，CPU 剪辑走 CPU 路径。
- `1`：只要 CPU 路径。遇到 GPU 剪辑直接报错（GPU 平面没有主机映射，不存在能读它的 CPU 路径）。
- `2`：要求 GPU 路径。CPU 剪辑报错，提示在它前面加 `std.GPUUpLoad()`。

## 实现

新增文件（都在 `vs-fg/src/`）：

- `vfg_measure.h`：`VfgGpuMeasure`，`scene_measure` 核与主机端共用的结构（9 个方向 bin、
  覆盖计数、块内最大差）。
- `vfg_gpu.h`：`canUse()`（创建过滤器时决定路径，报告失败原因）、`createStage()`、
  `destroyStage()`、GPU `getFrame` 的声明。
- `vfg_gpu_stage.h`：两个翻译单元共享的状态 `Stage`（会话、CUDA 上下文/流、时间线信号量、
  导入缓存、核函数、测量缓冲、内存申报）。
- `vfg_gpu.cpp`：设备侧。绑定会话的 CUDA 上下文（`session->cudaContext()`，不是 primary
  context），按 `deviceUUID` 核对 Vulkan 设备与 CUDA 设备是同一块卡，导出平面按 `memoryId`
  缓存导入（每次导出给新 handle，导入后自己 `CloseHandle`），`waitGPUFrame` 主机等待源帧可读，
  `scene_measure` 核算场景/重复判定，`yuv_to_rgba` 送进会话源码面，`rgba_to_yuv` 从会话输出面
  写回 GPU 帧，最后 `setGPUPlaneProducer` 发布读取完成。
- `vfg_gpu_filter.cpp`：帧侧。镜像 `fg_filter.cpp` 的 CPU 流水线：同样的 `_SceneChangeNext` /
  `_SceneChangePrev` 外部判定、同样的 `scene_threshold`/`duplicate_threshold` 内置回退、
  同样的 slot 语义与属性。

改动的既有文件：

- `frame_gen.cpp`：GPU 构建注册 `clip:vnode:all` 的入参与返回类型。**这是关键**：声明 `vnode`
  时核心会在调用前自动插入 `std.GPUDownload`（并在返回 GPU 帧时直接 fatal），
  `vnode:all` 才是"两种驻留都要，插件自己决定"。CPU-only 构建保持 `vnode`，让核心替它下载。
- `fg_create.cpp`：解析 `resident`（非 vvfg 引擎报错），在会话建立后用 `canUse()` 决定路径，
  GPU 路径用 `createVideoFilterEx2(..., ffGPUOutput, ...)` 创建节点，创建失败与清理路径都
  归还会话与 stage。
- `fg_filter.cpp`：`freeFilter` 先销毁 GPU stage（它跑在会话的 CUDA 上下文里）再释放会话。
- `fg_filter.h`：`FilterData` 增加 `void* gpuStage`（GPU 构建才有）。
- `yuv_kernels.cu`：新增 `scene_measure` 核；`rgba_to_yuv` 增加 `cOutOffset`（色度中性电平，
  8 bit 单位：limited 128、full range 127.5），原来写死 128 会让全范围片源偏品红。
- `vsgpu_cu.h/.cpp`：`Cu` 增加 `ctxGetDevice`/`memAlloc`/`memFree`/`memsetD8Async`；
  `Kernels` 增加可选的 `sceneMeasure`；`Imports::totalBytes()` 供 `reserveGPUMemory` 申报
  （Windows 上 `VS_GPU_IMPORT_CHARGED_AGAIN` = 1，导入的共享分配会被再记一次账）。
- `build.bat`：vvfg 在检测到 4.3 头（`VS_R82_INCLUDE`）与 CUDA（`CUDA_PATH`）时按 GPU 版构建
  （`/DFG_GPU_RESIDENT`，加 `vsgpu_cu.cpp`/`vfg_gpu.cpp`/`vfg_gpu_filter.cpp`，编译后生成
  `bin/vsgpu_kernels.cubin`，`-arch=sm_86`）；缺任一条件回退到原来的 CPU-only 构建并打印说明。

## 每帧的同步与代价

- 输入：`getExportableFrameFilter` 每个源帧消费一次请求（slot 0 与尾部只 `getFrameFilter`，
  共享平面零拷贝）。两帧各导入一次，测量与两次转换共用。
- 源帧交给外部读取后不能再共享它的平面，因此 cut/重复/Dolby Vision 的"保留帧"是一次 GPU
  平面拷贝（`CUDA_MEMCPY2D`），不是 CPU 回读；尾部保留帧则是共享平面。
- 输出：`newGPUVideoFrame` → 导出并导入自己的三个平面 → 写入 → 发布时间线值 +
  逐平面 `setGPUPlaneProducer`。下游按该生产者对等待，不需要主机回读。
- `vvfg` 的 multi 天生只能是 2，所以一次 `generateDevice(1)` 取输出面 slot 0，不需要对缓存。

## 实测（RTX 3080，R82 python 包）

`test/vvfg_resident.py`：

```
CPU  luma: [20, 41, 60, 83, 100, 123, 140, 162, 180, 202, 220, 213, 200, 188, 160, 160]
GPU  luma: [20, 41, 60, 83, 100, 123, 140, 162, 180, 202, 220, 213, 200, 187, 160, 160]
max |cpu-gpu| = 1
resident=1 拒绝 GPU 剪辑：PASS
resident=2 拒绝 CPU 剪辑：PASS
```

`test/vvfg_resident_formats.py`（引擎是进程级单例：一种尺寸/像素布局一个进程。历史原因是测试脚本
一个进程只开一个会话；插件侧现在的约定是**换了尺寸/格式就重建会话**，见 `AGENT.md`「参数变更」，
所以这条限制不再是对插件的硬要求，脚本拆分进程只是为了让用例互不干扰）：

| 用例 | 帧 | max\|cpu-gpu\| | GPU 亮度样本 |
|---|---|---|---|
| 420 8 bit 640×360 | 8 | 0 | 20, 41, 60, 83, 100, 123, 140, 140 |
| 420 10 bit 640×360 | 8 | 1 | 80, 163, 240, 333, 400, 491, 560, 560 |
| 444 8 bit 322×182（奇数尺寸） | 8 | 0 | 20, 40, 60, 82, 100, 122, 140, 140 |
| 422 10 bit 320×180 | 8 | 1 | 80, 162, 240, 331, 400, 491, 560, 560 |

## 坑与约束

1. **`vnode` vs `vnode:all`**：入参声明 `vnode` 时，核心在调用插件前自动插 `std.GPUDownload`
   并记一条 information 日志——插件永远看不到 GPU 帧，`getNodeResidency` 也只会是 nrCPU。
   返回类型声明 `vnode` 却返回 GPU 节点是 fatal（"created with ffGPUOutput but is declared
   plain vnode"）。GPU 构建必须两边都用 `vnode:all`。
2. `getNodeResidency` 只在 API 4.3 头下存在；旧运行时上不能调用（本构建要求 R82 头）。
3. 导出句柄每次都是新的，导入缓存的键必须是 `memoryId`；缓存的映射是整个分配，平面的
   `offset` 由调用方自己加，pitch 由 `e.size / 平面高度` 得到。
4. 设备必须对齐：会话的 CUDA 上下文按 `gpu=` 参数建立，Vulkan 侧设备由核心选择；
   `deviceUUID` 不一致时直接报错，双卡机器上要显式给 `gpu=`。
5. 这个路径要求平面是整数 YUV。RGBS（浮点）只有 CPU 路径，`resident=2` 会明确报错。
6. `vsgpu_pilot.cpp` 的 `fromSessionSlot` 也要传 `cOutOffset`（128.0f），否则同一个偏品红问题
   会在试点插件里重现。

## 需求

- 编译：`.venv`/R82 头（`VSVulkan4.h`、`api_version 4.3`）、CUDA 13.x（`cuda.h` + `nvcc`）、
  Vulkan 头（`VSVulkan4.h` 含 `vulkan/vulkan_core.h`，只需头文件，不链接 `vulkan-1`）。
- 运行：VapourSynth R82+（核心默认带 Vulkan 设备；`std.GPUUpLoad`/`GPUDownload` 可用）。

## 复现

```
C:\msys64\clang64\bin\python.exe work\vk-interop\test\vvfg_resident.py
C:\msys64\clang64\bin\python.exe work\vk-interop\test\vvfg_resident_bench.py cpu
C:\msys64\clang64\bin\python.exe work\vk-interop\test\vvfg_resident_bench.py gpu
# 格式矩阵按用例分进程跑（引擎是进程级单例），参数 0..3 对应 CASES 下标
C:\msys64\clang64\bin\python.exe work\vk-interop\test\vvfg_resident_formats.py 0
```
