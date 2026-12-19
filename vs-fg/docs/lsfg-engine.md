# vlsfg：LSFG 3.1 引擎接入

`vlsfg.dll` 是 vs-fg 里对应 Lossless Scaling 的 LSFG 3.1 帧生成引擎的插件（CPU 主线，输出普通
VapourSynth 帧，不涉及 VS Vulkan API、无 GPU 驻留分支）。

## 组成

| 文件 | 作用 |
| --- | --- |
| `src/lsfg_vk.h/.cpp` | 插件自建 Vulkan 计算设备（`VkDeviceCtx`）；从官方 `lsfg-vk.dll` 的 RT_RCDATA 资源表读取 SPIR-V |
| `src/lsfg_pipeline.h/.cpp` | 26 个 compute pipeline、全部中间图像/采样器/描述符与预通道、主通道 |
| `src/lsfg_session.h/.cpp` | 会话复用（`LsfgSession::acquire/release`）、帧上传/回读（复用 `common/row_pack.h` 的 AVX2 打包/解包内核）、配对缓存与 `HostSession` 钩子（`common/cpu_schedule.h` 统一调度），接口与 FlyHigh/ANR 一致 |

接入点：`profiles.h` 的 `FG_PLUGIN_VLSFG`（`vlsfg` / `lsfg_session.h` / `LsfgSession`）、
`fg_types.h` 的 `Engine::Lsfg`（`"lsfg"`，`maxMulti=8`）、`fg_create.cpp` 的 `isProxyDir`（识别 `lsfg-vk.dll`）、
`build.bat` 的 `:build_one vlsfg`（链接 `vulkan-1.lib`）。

## 运行时包

- 外部依赖只有官方的 `lsfg-vk.dll`（Steam 版 Lossless Scaling 目录里自带的 Vulkan 插件，
  内含 SPIR-V 着色器）。默认 `<proxyDir>\lsfg-vk.dll`；`proxy_dir=` 可直接指向 Steam 的
  `...\common\Lossless Scaling` 目录，或用环境变量 `VFG_LSFG_DLL` 指定完整路径。
- 默认引擎子目录名 `lsfg\`（`FG_PROXY_DIR`），方便把 `lsfg-vk.dll` 打包进引擎目录树。

## 参数

`vlsfg.FrameGen(..., **options)` 与其它引擎共用 `multi=`、`proxy_dir=`、`log=` 等参数，另接受以下
LSFG 专属参数（对应 lsfg-vk 全局/配置项；显式参数优先，其次环境变量，最后默认值）：

| 参数 | 环境变量 | 默认 | 说明 |
| --- | --- | --- | --- |
| `lsfg_dll=<path>` | `VFG_LSFG_DLL` | `<proxyDir>\lsfg-vk.dll` | 官方 `lsfg-vk.dll` 路径（SPIR-V 来源） |
| `lsfg_flow=<float>` | `VFG_LSFG_FLOW` | 1.0 | flow scale，钳制在 0.25..1.0（对应 lsfg-vk `flow_scale`） |
| `lsfg_perf=<0\|1>` | `VFG_LSFG_PERF` | 0 | 性能模式：24 个中间着色器用 +24 号的 performance 变体，中间层数减半（`mul=1`，对应 `performance_mode`） |
| `lsfg_fp16=<0\|1>` | `VFG_LSFG_FP16` | 0 | 半精度：中间着色器用 +48 号的 shaderFloat16 变体；需要 Vulkan 1.2 + `shaderFloat16` 支持，否则报错（对应 `allow_fp16`） |
| `lsfg_color_space=<srgb\|hdr10\|scrgb\|dcip3>` | `VFG_LSFG_COLOR_SPACE` | srgb | 写入 UBO `colorSpace`（0..3） |
| `lsfg_transfer=<srgb\|linear\|pq\|hlg\|scrgbnl\|dcip3>` | `VFG_LSFG_TRANSFER` | srgb | 写入 UBO `transferFunction`（0..5） |

`lsfg_*` 只对 `vlsfg` 生效，传给其它引擎会得到明确报错。lsfg-vk 的呈现层参数
（`pacing`、`override_present_mode`、`preserve_swapchain`）与 VS 插件无关，未暴露。

## 流水线

与 lsfg-vk master（`lsfg-vk-pipeline/src/pipelines/v3_1.cpp`，8-bit quality 变体）一致：

1. 预通道（每对源帧一次）：上传 cur 到 `source` 数组层 `iteration%2`、prev 到 `(iteration+1)%2`
   → `mipmaps` → `alpha0..3` 七级金字塔 → `beta0..3` → `beta4`。
   主通道的 beta0/gamma0/delta0/epsilon0 会按 `(iteration+k)%3` 读取 alphaRes 的三个层组
   做跨迭代的流场平滑；会话首对源帧前先用同一对帧跑两遍预通道（iteration=2、1）把历史组预热，
   否则首帧（尤以性能模式明显）会因历史组为空而变差；初始化时还会把所有中间图像清零，不依赖驱动内存内容。
2. 主通道（每个中间帧一次）：七级 `gamma0..4`（i≥4 再跑 `delta0..4`、`epsilon0..4`）→ `generate`
   → 回读 `output`。

扩展尺寸：`E1_i = max(1,((flowW>>(6-i))+1)>>1)`，`E2_i = max(1,(E1_i+1)>>1)`，alpha0/1 用 E1，
alpha2/3 及主循环用 E2；beta 基底为 `E2_6`。dispatch 网格：mipmaps `(flowW+63)>>6`、
alpha/gamma/delta/eps `(extent+7)>>3`、beta4 `(E2_6+31)>>5`、generate `(W+15)>>4`。

着色器按全局 binding 号固定寻址，因此单个 descriptor set 覆盖全部 26 个 pipeline
（`lsfg_pipeline.cpp` 的 `kBindings`，0=UBO、1..3=采样器、4=源、5..55 为各中间层）。
push constants 为 `{specialFlag, subiteration}`：gamma0/4 在 i=0、delta/eps 在 i=4 设
`specialFlag=1`（不读上一级）；`subiteration` alpha/gamma 为 i，delta/eps 为 i-4。
UBO：`timestamp=(index)/(count+1)`、`iteration`、`resolutionInvScale=1/flow`、`uiThreshold=0.5`。

## 资源号

从 `lsfg-vk.dll` 读 SPIR-V 用到的资源 id：`generate=1`、`gamma0..4=3..7`、`delta0..4=8..12`、
`alpha0..3=13..16`、`epsilon0..4=17..21`、`beta0..4=22..26`、`beta4=26`，`mipmaps`
是命名资源（映射到 `2147488584`）。这 24 个中间着色器在 DLL 里按 4 份存放：quality=基数、
performance=+24、half quality=+48、half performance=+72；`mipmaps` 与 `generate` 只有一份、不加偏移。
各变体的 binding 布局与层数语义由 SPIR-V 反汇编核对过，层数随 `mul=perf?1:2` 变化。

## 验证

`test/lsfg_test.py [multi] [lsfg_*=...]`（用 `.venv\Scripts\python.exe` 跑，R82 的 python 没装 numpy）：
在 `media/sintel_trailer_1080p.mp4` 的 4 帧（90..93）上跑 1080p RGBS，检查生成帧相对前后源帧的距离、
与线性混合的误差以及索引顺序（3x 时第 1 个中间帧更靠近前帧、第 2 个更靠近后帧）。第二个参数起
按 `lsfg_perf=1`、`lsfg_fp16=1`、`lsfg_flow=0.5`、`lsfg_color_space=hdr10`、`lsfg_transfer=pq` 形式透传。

实测（RTX 3080，1080p，multi=2/3）：输出帧数与期望一致，所有中间帧通过判定（blend_err 首对
0.0010–0.0012、后续 0.0021–0.0027）；quality/fp16/perf/perf+fp16/flow=0.5/hdr10+pq 结果一致，
会话初始化约 0.5–0.6s（着色器编译后走驱动缓存）。
打包/解包已改用公共 AVX2 行内核 `common/row_pack.h`（与 `vvfg` 共用，RGBA8 走 `eightBit=true`）。
CPU 路径已接入公共主机调度层 `common/cpu_schedule.h`（`HostScheduler` + `HostSession` 钩子）：
`lsfg_pipeline` 扩为 2 槽环（每槽独立 UBO、descriptor set、回读缓冲、命令缓冲与 fence，预通道独占一套
UBO/descriptor set），同一源帧对的多张中间帧在等待/解包当前帧前提前提交下一张。
1080p multi=3 实测：每对首帧 `up_ms≈2.8–3.1`（打包+预通道提交）、`eval_ms≈2.0`（等主通道，预通道与主通道
同队列连续执行）、`rb_ms≈4.8–5.1`（解包）、`wall_ms≈9.7–10.0`；预取的下一张 `eval_ms≈0.0–0.03`（解包期间
GPU 已算完）、`rb_ms≈4.6–4.7`、`wall_ms≈4.6–4.7`。multi=2 无同对预取，收益主要是预通道不再单独等待，
`wall_ms≈9–12`（此前标量逐像素实现为 up≈10–13ms、rb≈11ms、wall≈23–25ms）；性能模式下中间层减半。

## 已知取舍

- LSFG 管线的 SPIR-V 来自官方 `lsfg-vk.dll`，输入/输出图像格式固定为 RGBA8（`VK_FORMAT_R8G8B8A8_UNORM`，
  导出缓冲按 `w*h*4` 计），不能换成 10-bit/fp16；因此 `vsfg` 无法全局统一为单一 RGB 格式（NGX 需要
  10-bit/fp16），能共用的是 `common/row_pack.h` 这类同时支持 RGBA8 与 R10G10B10A2 的打包/解包内核。

- 回读 staging 必须用 `HOST_CACHED` 主机可见内存：默认（写合并、未缓存）类型逐字节读取时
  1080p 一帧的解包会从 24ms 退化到约 950ms。
- 会话按选项组合复用：同进程同时存在两个选项/尺寸不同的 vlsfg filter 会在新 filter 创建时报
  "only one frame size per process is supported"（与其它引擎一致）；先释放旧 filter 再创建会重建会话。
- CPU 路径走公共 `HostScheduler` 两槽环：打包/回读仍是 CPU 拷贝，源帧对变化时打包并异步提交预通道，
  当前中间帧与同对下一张中间帧以 submit/wait 拆分提交，GPU 求值与主机解包重叠；`newStream`/析构/出错时
  drain 所有在途 fence。LSFG 自身有跨迭代的流场历史（alphaRes 三组），会话重建后首对帧靠预通道预热。
- GPU 驻留路径（`FG_RESIDENT_BUILD` + `resident=0/2` + `std.GPUUpload`）：`vlsfg` 复用 `gpu/gpu_stage`
  公共层（CUDA context/stream/timeline、帧导入、延迟归还、yuv↔RGBA 转换、场景测量）与
  `gpu_filter` 调度；会话按 core 的 Vulkan 设备 UUID 建管线（`matchUuid`），把 upload（cur@0、
  prev@frameBytes）与 readback 两块独占显存以 Win32 句柄导出给 CUDA 导入，`lsfg_gpu.cpp` 负责设备匹配
  与导入，`lsfg_gpu_filter.cpp` 负责节奏组/切镜/输出帧。当前交接是主机同步版（CUDA 转换后
  `cuStreamSynchronize` 再跑 Vulkan 预/主通道，主通道完成后 CUDA 读回转换输出），尚未做跨 API
  时间线信号量异步化；`lanes>1` 在 GPU 路径被拒绝。
- 验证：R82 python 跑 `vlsfg` CPU vs GPUUpload resident 对比（纯色 8 帧 multi=2 亮度逐帧一致；
  移动方块 640x360 4 帧 multi=3 输出 12 帧 Y 平面逐像素 mean_diff=0 max=0），resident=1/2 拒绝
  逻辑通过；R74 python 跑 `test/lsfg_test.py 2` CPU 路径通过（老核心打印退回 CPU warning）。
