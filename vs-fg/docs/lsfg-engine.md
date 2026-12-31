# vlsfg：LSFG 3.1 / 4.0 引擎接入

`vlsfg.dll` 是 vs-fg 里对应 Lossless Scaling 的 LSFG 帧生成引擎的插件（CPU 主线，输出普通
VapourSynth 帧，不涉及 VS Vulkan API、无 GPU 驻留分支）。同一插件支持两套着色器：
`lsfg_model=3.1`（默认，读官方 `lsfg-vk.dll` 的 SPIR-V）与 `lsfg_model=4.0`（优先读
`lsfg-vk.dll` 的 4.0 SPIR-V 资源 101..163，管线照 lsfg-vk 的 `pipelines/v4_0.cpp` 实现；
仅当 `lsfg-vk.dll` 缺少 4.0 资源时回退到 MAKO 方案：从 `Lossless.dll` 提取 32 个 DXBC 着色器，
经 vkd3d 翻译后持久化缓存为 SPIR-V）。

## 组成

| 文件 | 作用 |
| --- | --- |
| `src/lsfg_vk.h/.cpp` | 插件自建 Vulkan 计算设备（`VkDeviceCtx`）；PE 资源读取（`loadPeResource`，从 `lsfg-vk.dll` / `Lossless.dll` 的 RT_RCDATA 表提取 SPIR-V 或 DXBC） |
| `src/lsfg_pipeline.h/.cpp` | LSFG 3.1：26 个 compute pipeline、全部中间图像/采样器/描述符与预通道、主通道 |
| `src/lsfg4_vk_signature.h/.cpp` | LSFG 4.0 官方管线的图签名（照 lsfg-vk `pipelines/v4_0.cpp`）：图像/描述符/365 个 pass/阶段与 split 边界 |
| `src/lsfg4_vk_shaders.h/.cpp` | LSFG 4.0 官方管线着色器：读 `lsfg-vk.dll` 资源 101..133（fp16 为 134..163）的 SPIR-V，按签名表 patch 描述符 binding 与 generate 变体；`mipmaps0` 不在 DLL 里，用内嵌的 `lsfg4_vk_mipmaps.inc`（由上游 `LSFG40_Mipmaps.hlsl` 翻译） |
| `src/lsfg4_vk_pipeline.h/.cpp` | LSFG 4.0 官方管线：单份描述符集 + 两槽环（UBO/回读/命令缓冲/fence），预通道（split 之前全部阶段）每源帧对一次，主通道（generate 阶段）每中间帧一次；按 `calculateMaxIters` 做 SkipLeading/SkipTrailing |
| `src/lsfg4_shaders.h/.cpp` | LSFG 4.0 MAKO 备用：读 `Lossless.dll` 资源 401..432，SPIR-V 磁盘缓存（默认 `%LOCALAPPDATA%\vs-framegen\lsfg4-cache`），缓存缺失时才加载 `libvkd3d-shader-1.dll` 翻译 |
| `src/lsfg4_pipeline.h/.cpp` | LSFG 4.0 MAKO 备用：32 个 compute pipeline 组成的图（金字塔、特征、UI 检测、双向运动/精化/混合、遮挡、404 合成），共享 24 binding 描述符布局 |
| `src/lsfg_session.h/.cpp` | 会话复用（`LsfgSession::acquire/release`）、帧上传/回读（复用 `common/row_pack.h` 的 AVX2 打包/解包内核）、配对缓存与 `HostSession` 钩子（`common/cpu_schedule.h` 统一调度），接口与 FlyHigh/ANR 一致；`HostPipeline` 按 `lsfg_model`/provider 转发到 3.1、4.0 官方或 4.0 MAKO 管线 |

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
| `lsfg_model=<3.1\|4.0>`（字符串） | `VFG_LSFG_MODEL` | 3.1 | 着色器/model 版本：3.1 用 `lsfg-vk.dll` 的 SPIR-V；4.0 优先用 `lsfg-vk.dll` 的 4.0 SPIR-V（101..163），缺失时回退 MAKO（`Lossless.dll` 的 DXBC 经 vkd3d 翻译） |
| `lsfg_lossless_dll=<path>` | `VFG_LSFG_LOSSLESS_DLL` | `<lsfg_dll 所在目录>\Lossless.dll` | 仅 4.0 MAKO 备用路径使用：DXBC 着色器来源 DLL |
| `lsfg_vkd3d=<path>` | `VFG_LSFG_VKD3D` | `<proxyDir>\libvkd3d-shader-1.dll`（存在则用），否则 `<vlsfg.dll 目录>\libvkd3d-shader-1.dll` | 仅 4.0 MAKO 备用路径缓存未命中时用来把 DXBC 翻译成 SPIR-V 的 `libvkd3d-shader-1.dll`（vkd3d 2.2）；缓存命中后不需要它 |
| `lsfg_cache_dir=<path>` | `VFG_LSFG_CACHE_DIR` | `%LOCALAPPDATA%\vs-framegen\lsfg4-cache` | 仅 4.0 MAKO 备用路径的 SPIR-V 磁盘缓存根目录；每份 `Lossless.dll`（按大小/修改时间/路径哈希）一个子目录，内含 32 个 `.spv` 与 `manifest.txt`，32 个齐全即整目录命中 |
| `lsfg_crop=<left,top,right,bottom>` | `VFG_LSFG_CROP` | 空（不处理） | 黑边裁切（像素）。输入前把画面边缘像素延展进黑边（pad），输出后把黑边写回纯黑（YUV 写视频黑/中性色度，RGBA 写 0），让 LSFG 运动场不再看到黑边阶跃、不产生朝黑边的矢量。四段非负整数逗号分隔；只作用于插值帧，源帧透传不变；会话缓存键包含该文本 |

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

## LSFG 4.0（官方 lsfg-vk 着色器，默认 provider）

`lsfg_model=4.0` 时默认走官方 4.0 管线（`lsfg4_vk_signature` + `lsfg4_vk_shaders` +
`lsfg4_vk_pipeline`），与 lsfg-vk 的 `pipelines/v4_0.cpp` / `pipeline.cpp` 一致：

- 着色器：新版 `lsfg-vk.dll`（Steam Lossless Scaling 目录，2026-12-23 起）的 RT_RCDATA 资源
  101..133 为 4.0 SPIR-V（101 mipmaps1、102 prepare、103 generate、104..109 alpha0..5、
  110..114 beta0..4、115..121 gamma0..6.fwd/.bwd、122..127 delta0..5.fwd/.bwd、
  128..133 epsilon0..5.fwd/.bwd；fp16 变体为 134..163，即 +30）。`mipmaps0` 不在 DLL 里，
  使用内嵌 SPIR-V（由上游 `LSFG40_Mipmaps.hlsl` 翻译）。每个着色器的 SPIR-V 先按签名表的
  `descriptorMap` patch 描述符 binding（set 0，>=4 依次重编号），generate 再按输出位深 patch
  OpTypeImage 格式（0=RGBA8、1=R10G10A2、2=RGBA16F）并在需要时插入 StorageImageExtendedFormats。
  设备要求 `shaderImageGatherExtended`（`VkDeviceCtx::init` 的 `requireImageGatherExtended`），
  `lsfg_fp16=1` 时额外要求 Vulkan 1.2 `shaderFloat16`；不需要无格式存储写入。
- 管线：预通道（每源帧对一次，split 之前全部阶段）跑 mipmaps0/1、alpha/beta、gamma/delta/
  epsilon、prepare，共 364 个 pass；主通道（每中间帧一次）只有 generate。图像按签名创建
  （ExternalInput 2 层 RGBA8、ExternalOutput 1 层 RGBA8、mipmaps 为 7/3 张独立单层图、
  RG1616/R16 等中间格式，全部清零转 GENERAL）。单一 descriptor set 绑定所有图像
  （b0 UBO、1..3 采样器、4+ 签名描述符），预通道/两槽主通道各持一份 descriptor set 与 UBO。
  push constants 12 字节 `{specialFlag, subiteration, specialFlag2}`。
- 迭代裁剪：`iters = clamp(ceil(log2(min(w,h)*flow)) - 2, 6, 10)`（1080p/flow=1 为 9）。
  alpha0..5 带 SkipTrailing（跳过 `i>=iters`），gamma0..6/delta0..5 带 SkipLeading（跳过前
  `10-iters` 个迭代，并在第一个保留迭代设 Special）；epsilon 仅 `i>=7`，i=7 设 Special。
  `lsfg_perf` 在 4.0 下无效果（上游同样固定 quality）；`lsfg_fp16` 选 134..163 变体；
  `lsfg_color_space`/`lsfg_transfer` 原样写入 UBO。
- 首对预热：官方 4.0 在 iteration 0 时历史图（betaTemporalImage 等）与上一源帧层为空，
  首对生成帧会退化成上一帧。会话首对先以 iteration=0、`cur` 放 layer0、`prev` 放 layer1
  跑一次预通道（与真实对同一对帧，只换层序），真实对从 iteration=1 开始（`cur` 进 layer1、
  `prev` 进 layer0）。实测不预热首对 blend_err≈0.0567，预热后 0.0010。
- GPU 驻留（`Resident=2`）：官方 lsfg-vk 4.0 管线支持（2026-12-27 起）：`Lsfg4VkPipeline` 在
  `exportBuffers` 模式下把 upload（2 帧）与 readback 缓冲改为 `createExportableBuffer` 独占分配
  （Win32 句柄导出给 CUDA 导入），`slotCount_=1`，`exportBufferHandles` 与 3.1 同构；`generateDevice`
  首对先跑 iteration=0 预热（upload 已由 CUDA 写好 cur/prev）再从 iteration=1 跑真实对，与 CPU
  路径一致。实测 4.0 的 GPU 驻留与 CPU 输出逐字节相同（R82 python 640x360 移动白条 12 帧
  mean=0 max=0），1080p 每生成帧 9.38ms→4.98ms（约 1.9×）；真实 mpv（dev/mpv 互操作宿主，
  `:gpu-in`）播放 48fps、丢帧 0。MAKO 备用 provider 仍仅 CPU（`gpuMode` 下直接报错要求
  lsfg-vk.dll 的官方 4.0 着色器）。
- 实测（RTX 3080，1080p，`.venv` python，multi=2）：首对 blend_err=0.0010、后续 0.0020–0.0023，
  init≈0.36s（驱动编译缓存后）；multi=3 + `lsfg_fp16=1` 六个中间帧全部通过（blend_err
  0.0015–0.0025）；`lsfg_flow=0.5` + `hdr10` + `pq` + `lsfg_perf=1` 组合通过；`lsfg_model=3.1`
  在新 DLL 上回归通过（blend_err 0.0012–0.0024）。
- 回退：若 `lsfg-vk.dll` 缺少 4.0 资源（旧版 DLL）或文件不存在，会话打印 warning 并回退到
  下面的 MAKO provider（此时仍适用 MAKO 的限制：仅 srgb/srgb、无 perf/fp16）。

## LSFG 4.0 MAKO 备用 provider

`lsfg4_shaders` + `lsfg4_pipeline` 提供 MAKO 方案，着色器来自官方 `Lossless.dll`，仅在官方
4.0 资源不可用时使用：

- 着色器获取：`Lossless.dll` 的 RT_RCDATA 资源 401..432 是 32 个 DXBC compute shader。缓存未命中时用
  `libvkd3d-shader-1.dll`（vkd3d 2.2，与 MAKO 相同的翻译器；编译目标/绑定与规格参数同 MAKO 的翻译表）编译为
  SPIR-V，原子写入 `<cacheRoot>\<Lossless.dll 哈希>\<rid>.spv`（另有 `manifest.txt` 记录容器哈希）；32 个
  文件齐全即整目录命中，此后完全不加载 vkd3d，也不需要 MAKO 或联网。`Lossless.dll` 更新（大小/修改时间/路径变化）
  会换哈希目录，首次运行重新翻译约 3 秒（1080p，含 shader module 编译），命中缓存初始化约 0.3 秒。
- 管线：移植自 MAKO 的 `Lsfg40Graph`（GPL-3.0-or-later，仅管线调度逻辑；不随附官方着色器二进制）。
  预通道每源帧对一次：401/402 建金字塔与 `frameCopies[parity]` → 416..421 六级特征（跨层）→
  427..431 UI 检测 → 405..410/432/411..415/422..426/432 双向运动估计/精化/混合 → 403 遮挡，所有层
  同一 pass 序列按依赖展开（每 pass 后全局 compute barrier）；主通道 404 每槽一次，读
  `frameCopies[1-parity]`（上一真实帧）与 `frameCopies[parity]`（当前帧）、运动/精化/混合/遮挡/UI mask，
  写 `destImages[slot]` 回读。
- 资源：内部图像 RGBA8/R16F/RG16F/R8，使用无格式存储写入（`VkDeviceCtx::init` 的
  `formatlessStorage=true` 要求 `shaderStorageImageWriteWithoutFormat`）；单一 24-binding 描述符布局
  （b0 UBO、b16/17 采样器、b32..44 sampled、b48..55 storage），每 pass 独立 descriptor set，池容量
  1024 sets。UBO `Lsfg40Ubo` 32 字节：`inputOffset[2]=0`、`advancedColorKind/hdrSupport`（SDR=0/0）、
  `resolutionInvScale=flow`、`timestamp`（预通道 0，合成 `slot/(count+1)`）；预通道一份位于 offset 0，
  合成每槽一份 offset `(1+slot)*32`。采样器 s0=clamp_to_border(black,NEVER)、s1=clamp_to_edge(ALWAYS)。
  初始化时全部内部图像清零并转到 GENERAL 布局。
- 首对预热：4.0 用 `frameCopies[1-parity]` 作上一帧，会话首对源帧前先用 `prev` 作为当前帧单独跑一次
  parity=0 的预通道（相当于 MAKO 宿主的 `scheduleFrameHistory()`），该对本身在 parity=1 处理；不预热则首对
  与清零帧混合（实测 blend_err≈0.17）。
- 首版限制（MAKO 路径，回退时生效）：仅 CPU 路径（`Resident=1/2` 拒绝：GPU 驻留需要 lsfg-vk.dll
  的官方 4.0 着色器，MAKO 无导出缓冲）、仅 SDR sRGB（`lsfg_color_space`/`lsfg_transfer`
  非 srgb 拒绝）、没有 `lsfg_perf` / `lsfg_fp16` 变体（4.0 着色器集无这些变体）。
- 实测（RTX 3080，1080p，`.venv` python）：首次翻译 32 个后 multi=2 全部通过（首对 blend_err 0.0040、
  其余 0.0024–0.0043）；缓存命中后不传 `lsfg_vkd3d` 仍通过（cache_hit=1, translated=0, cached=32,
  init≈0.32s）；multi=3 + `lsfg_flow=0.5` 6 个中间帧全部通过。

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
- 验证：R82 python（dev/mpv/python.exe）跑 `vlsfg` CPU vs GPUUpload resident 对比：3.1 与 4.0 在
  640x360 移动白条 6 帧 multi=2 下输出 12 帧逐字节相同（all_mean=0 all_max=0）；1080p 合成慢移
  白条 12 帧 multi=2 每生成帧平均耗时（去掉首对预热与末帧 tail）：3.1 8.62ms→4.32ms、4.0
  9.38ms→4.98ms（约 1.9–2.0×，GPU 路径计时不含主机回读）；真实 mpv 互操作宿主 `:gpu-in` 播放
  3.1 与 4.0 均 48fps、drop/ddrop/vdrop=0。`resident=1/2` 拒绝逻辑通过；R74 python 跑
  `test/lsfg_test.py 2` CPU 路径通过（老核心打印退回 CPU warning）。
