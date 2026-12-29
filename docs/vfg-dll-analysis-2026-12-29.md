# VFG 引擎 DLL 运行原理与 prefix 复用优化研究（2026-12-29）

对象：`vs-fg/bin/vfg/` 下的 NVIDIA VFG 引擎包（`NVVideoEffects.dll`、`nvVFXVideoFrameGeneration.dll`、`NVCVImage.dll` 等）。
目的：拆解 DLL 理解一次 `NvVFX_Run` 实际干了什么，找出一个 pair 内多个 index（中间帧）之间的可复用计算，并做出可验证的原型。
研究工件（本地，不入库）：`work/vfg-re/`（`ida/` 静态分析、`static/` cubin 清单、`trace/vfgtrace.cpp` 运行期 tracer 与全部实验日志）。

## 1. DLL 组成与调用模型

| DLL | 角色 |
| --- | --- |
| `NVCVImage.dll` | 图像对象与像素格式（`NvCVImage_Init` 等） |
| `NVVideoEffects.dll` | NvVFX 宿主框架：`NvVFX_CreateEffect("VideoFrameGeneration")`、参数表、`NvVFX_Load`/`NvVFX_Run`，内部负责 CUDA 上下文、模块加载、数组/纹理/表面对象创建、缓冲分配 |
| `nvVFXVideoFrameGeneration.dll` | 模型引擎本体：内嵌 cubin（`ed 55 ba` 魔数，sm89/sm120 双包），按参数表分派到低/中/高三套网络 |
| 插件侧 `vfg_plugin_pin.cpp` | 通过改写 IAT 与 patched cubin 把 sm89 引擎固定在 sm86 上运行（`cuModuleLoadData` patch） |

运行期关键事实（`vendor` 挂钩于 `nvcuda.dll` 的导入槽捕获）：

- `NvVFX_Load` 一次性完成全部 `cuModuleLoadData` / `cuModuleGetFunction`、5~104 次 `cuMemAlloc` 与权重 `cuMemcpyHtoD`（medium 1080p 约 1.3s，含 25 个模块）。
- 每次 `NvVFX_Run`：`cuCtxPushCurrent` → 两张输入上传（各 8.3MB）→ 一串 kernel → 一帧输出下载（8.3MB）→ `cuCtxPopCurrent`；**运行期不再分配/释放显存**（CUarray/纹理对象在首轮建好后复用）。
- 参数：`InputWidth`/`InputHeight`/`Mode`（0 低、1 中、2 高）/`AutomaticShotChangeDetectionEnabled`/`FrameMultiplier`(= count+1)/`FrameIndex`(=1..count)/`ShotChange`/`SrcImage0`/`SrcImage1`/`DstImage0`。插件恒关自动切镜。
- 一个 pair 的生成方式：设置 `FrameMultiplier = N+1` 并重设 Src 图，然后对 `FrameIndex = 1..N` 各调一次 `NvVFX_Run`，每 index 只换 `DstImage0` 与 `FrameIndex`；`FrameIndex=1` 触发内部重置（pair 状态重建）。

## 2. 每次 Run 的 kernel 序列：prefix（与时间 t 无关）+ tail（与 t 有关）

t 只通过标量参数进入少数几个 kernel（`FrameIndex` 写入的是 `t = idx/(count+1)` 的 fp16/fp32）。1080p 三模式实测（事件计时，中位数）：

| Mode | launches | prefix 内核数 / 耗时 | tail 内核数 / 耗时 | 合计 GPU busy |
| --- | --- | --- | --- | --- |
| 0 低 | 25 | 20 / 0.619ms | 5 / 0.103ms | 0.731ms |
| 1 中 | 29 | 20 / 1.504ms | 9 / 0.911ms | 2.415ms |
| 2 高 | 150（首轮 173，前 23 个为 weight_pack 一次性） | 130 / 14.335ms | 20 / 3.535ms | 17.87ms（wall+sync 约 20~22ms） |

tail 内核名（1080p）：

- 低：`model_small_depth_to_space`、`conv_out1`、`conv_out2`、`conv_out3`、`warp_coarse_kernel`
- 中：`model_medium_depth_to_space`、`conv_out1`、`conv_out2`、`conv_out3`、`depth_to_space2`、`conv_out1_b`、`conv_out2`、`conv_out3`、`warp_coarse_kernel`（最大 `depth_to_space2` 0.278ms、`conv_out2` 0.213ms、`conv_out1_b` 0.137ms）
- 高：`dim32_native_block4_attention_fused_pairrow_production`、`motion_linear_reverse_nchw_w4`、`nlc_linear_cutlass_bias_*`、`block4_reverse`、`nlc_layernorm`、`mlp_dwconv_gelu`、`block4_nlc_window_norm`、`nlc_to_nchw`、`prefix_resize`、`block0_concat_nhwc_padded`、`nhwc_conv_k3_*`、`nhwc_zero_halo_border`、`block0_conv1`、`block0_conv2_nhwc_halo`、`nhwc_resize_flow_mask_biased`、`warp4`、`concat15`、`nchw_resize`、`block1_concat_nhwc_padded`、`block1_conv1`、`nhwc_conv_k3d1_m128_n16_microdsl_native_probe`、`nhwc_resize2x_flow_mask_biased_cell4`、`no_refine_final_merge`、`nchw_to_surface` 等（最大的 `block1_conv1` 1.125ms）。

**t 注入点**（参数 dump 对比 index 间差异，参数是单块按值结构体）：

- 低：仅 launch #20 `model_small_depth_to_space` 的 word 6 = fp16 t。
- 中：launch #20 `depth_to_space` word 16、#24 `depth_to_space2` word 16（fp16 t）；#28 `warp_coarse_kernel` word 25（fp32 t）。
- 高：仅 launch #130 `block0_concat_nhwc_padded` word 31 与 #141 `block1_concat_nhwc_padded` word 32（fp32 t）。

前缀部分所有 kernel 的入参在 index 间逐字节相同（除输出指针），prefix 输入只来自 SrcImage0/SrcImage1。tail 确实**不读那两张每帧上传的输入 CUarray**（skip 掉每 run 的 2 次上传后输出仍逐字节一致）。

## 3. 核心发现与验证：prefix 跨 index 复用

一个 pair 内 `index>=2` 的 run 与 `index=1` 共享完全相同的 prefix；只有 tail 随 t 变。于是：

- `index=1`：完整跑（prefix+tail），同时把 prefix 结束后的状态准备好。
- `index>=2`：跳过全部 prefix launch（以及每 run 的 2 次输入上传），直接跑 tail。

### 3.1 低/中模式必须做「重叠区还原」(OV restore)

直接跳过 prefix 会出错：低/中模式的 tail 会**复用并覆盖 prefix 的输出缓冲**（tail 写区间与 prefix 写区间有重叠，OV）。以 1080p 实测 OV（device 分配内的 [offset,len)）：

| Mode | 分配内区间（alloc 下标: off, len） | OV 总量 |
| --- | --- | --- |
| 1 中 | `0: 0x29d6000, 4177920` / `1: 0, 4177920` / `2: 0, 8355840` / `2: 0x2fd0000, 1827840` / `2: 0x6f90000, 4177920` / `2: 0xaf50000, 1044480` | 23,761,920 B（6 段） |
| 0 低 | `0: 0, 2088960` / `1: 0, 2088960` | 4,177,920 B（2 段） |
| 2 高 | 无重叠（tail 写到自身工作区，不覆盖 prefix 输出） | 0，无需还原 |

实现：在 index=1 的 prefix 第 19 个 kernel 之后（同一 stream FIFO 顺序）把 6/2 段 DtoD 到 shadow；之后每个 reuse 帧在 tail 前把 shadow DtoD 还原回原区间（medium 23.8MB，low 4.2MB），再跑 9/5 个 tail kernel。

验证（`vfgtrace.exe --restore`，1080p，count=6，reuse 帧与 index=1 全量参考逐字节对比，`diffBytes=0 maxDiff=0`）：

| Mode | full 单帧（wall/sync，ms） | reuse+restore 单帧（wall/sync，ms） | 备注 |
| --- | --- | --- | --- |
| 1 中 | ~0.47–0.74 / ~2.2–2.8 | ~0.17–0.23 / ~0.78–1.16 | 跳过 20 launches + 2 上传 |
| 0 低 | ~0.45–0.50 / ~0.25–0.43 | ~0.10–0.12 / ~0.05–0.22 | 跳过 20 launches + 2 上传 |

高模式无需还原（`vfgtrace.exe --reuse --mode 2`，diff=0）：

| Mode | full 单帧（wall/sync，ms） | reuse 单帧（wall/sync，ms） | 备注 |
| --- | --- | --- | --- |
| 2 高 | ~3.45–4.16 / ~17.6–18.7 | ~1.40–1.45 / ~2.9–3.6 | 跳过 130 launches + 2 上传，约 4.8× |

（sync 值含计时噪声，量级可信；GPU-busy 估算见下。）

### 3.2 分辨率行为（4K 补测）

- 4K（3840×2160）medium 的 OV **段长度与 1080p 完全一致**（4177920/8355840/1827840/1044480/4177920），但 **偏移不同**（`alloc0: 0xa61d000`、`alloc2: 0xbdd8000 / 0x1baf8000 / 0x2b818000`）。→ 不能把 1080p 表硬编码到别的分辨率，必须按 (W,H,mode) 动态发现或按布局公式计算。
- 4K high `--reuse` 同样 `diff=0`，且 full/reuse 时间与 1080p 近似（说明高模式的 tail 与大量 kernel 的计算成本对分辨率不敏感，主要由固定尺寸的 flow/特征网格决定）。
- 4K medium 全量 run 约 0.79–0.81ms wall / 2.3–3.5ms sync。

### 3.3 收益估算（一个 pair，count=6）

用 GPU busy 估：新 pair ≈ full(index1) + 5×(tail + 0.03~0.08ms 归位/拷贝)：

| Mode | 现 pair | 新 pair | pair 加速 |
| --- | --- | --- | --- |
| 0 低 | ~4.4ms | ~1.3ms | ~3.4× |
| 1 中 | ~14.5ms | ~7.2ms | ~2.0× |
| 2 高 | ~107ms | ~36ms | ~3.0× |

单帧（index≥2）加速：低 ~7×、中 ~2.5×、高 ~5×。

## 4. 动态发现 OV 的方案与代价

OV 只能按 (effect, W, H) 发现（各 effect 内存布局不同；offset 非分辨率线性）。已有实验流程（`--mem`）：

1. 记录全部 `cuMemAlloc` 分配；跑一次 full index=1 → 快照 S1；
2. 再跑一次 prefix-only（`g_skipFrom=tailStart`，跳过 tail）→ 快照 S2；
3. `diff(S1, S2)` 即 tail 写入区（低/中实测与其与 prefix 写区的交集 OV 相同，6 段/2 段）；S2 在 OV 处的字节即需保存的还原值。
4. 高模式 OV 为空，不需要发现。

实测代价：快照是整块 DtoH（1080p medium 403MB / 4K medium 1.6GB，3 次快照+主机端 diff 1080p ~1.2s、4K ~5.6s）。直接挂在 `NvVFX_Load` 里会卡首帧；建议：**

- 发现放到后台线程，用独立临时 effect + 同参数跑，完成后切到复用路径；未完成期间主流程走全量 run（不影响正确性）。
- 或只快照被 tail 写的分配（可先用 GPU 端比对 kernel 省 DtoH，属于后续优化）。
- `tailStart` 与各模式 kernel 数、OV 区间在当前引擎包版本固定（low 20/25、medium 20/29、high 130/150）；引擎包更新后需重新核对（可在 `cuModuleGetFunction` 记录 kernel 名协助定位边界）。

## 5. 接入 vs-fg 插件的设计要点

涉及文件（`vs-fg/src/engines/vfg/`）：

- `vfg_plugin_pin.cpp`：现有 `patchIat(model)` 只改写 `cuDeviceGetAttribute`/`cuModuleLoadData` 两个导入槽。需扩展为同时挂钩 `cuLaunchKernel`、`cuMemcpy2DAsync`、`cuMemcpyDtoDAsync`、`cuMemAlloc`/`cuMemFree`（并保留 getProc -real 解析逻辑，避免从已挂钩槽取函数）。挂钩按线程使用 thread-local 状态：插件在调 `NvVFX_Run` 前设置当前 effect 上下文（复用标志、launch 计数、shadow 等信息），钩子只在该上下文生效。
- `vfg_session.cpp`：
  - 找到所有按 `FrameIndex` 循环调 `NvVFX_Run` 的位置（`tween`/`tweenMulti`/`tweenDevice`/异步路径；参考 L842、L1021、L1212、L1280 及 L304 附近注释、L1006-1010 关于多 run 排队注释）。
  - 每 pair：`index=1` 走全量（并在 prefix 结束处捕获 shadow 快照）；`index>=2` 设置 reuse 标志（跳过 prefix + 2 输入上传，low/medium 先 DtoD 还原 OV）。
  - 多 lane 只在 CPU 路径且 lanes>1（L354、L786）；device/resident 路径仅 lane 0。thread-local 上下文天然隔离；多 lane 时要确认各 effect 有各自的 shadow/发现结果（按 effect 指针缓存）。
  - `FrameMultiplier` 改变（新 pair）时内部会重置 pair 状态，必须在首次 index=1 全量 run 后重新捕获 shadow。
- 风险/边界：
  - 依赖随包引擎 DLL 的内部实现（kernel 顺序、参数布局、OV 区间）。这是本插件专用引擎包，版本固定；引擎包升级时需重跑 `work/vfg-re/trace` 验证 kernel 计数与 OV 段表仍成立。
  - 引擎包若遇到未知模式/分辨率：发现失败则回退全量（fail-safe）。
  - `ShotChange` 恒 0（插件已保证），不会触发内部重置；若未来启用自动切镜，需要使 reuse 路径失效。

## 6. 工具与产物索引（`work/vfg-re/`）

- `ida/ida_effects.py`、`ida/ida_engine.py`：针对 `NVVideoEffects.dll` 与 `nvVFXVideoFrameGeneration.dll` 的 IDA 导出（`effects_dump.txt`、`engine_functions.tsv`、`engine_strings.tsv`、`engine_xrefs.tsv`）。
- `static/extract_cubins.py`：从引擎 DLL 抽取 128 个 cubin（`cubins_kernels.tsv` 列出每 cubin 的 kernel 函数名，sm89 + sm120 两套）。
- `trace/vfgtrace.cpp` + `trace/build.bat`：运行期 tracer / 实验器。命令行：
  - `vfgtrace.exe <mode> <W> <H> [pairs] [count]`：抓取每次 run 的 API 流、事件计时、kernel 序列（写 `VFGTRACE_OUT` 指定文件）。
  - `vfgtrace.exe --reuse <mode> <W> <H> <count>`：跳过 prefix 的对照实验（不含还原）。
  - `vfgtrace.exe --restore <mode> <W> <H> <count>`：OV 还原复用实验（内置 1080p OV 表；验证 diff=0）。
  - `vfgtrace.exe --mem <mode> <W> <H>`：内存 diff 发现 OV 与 prefix/tail 写区间。
  - 日志：`trace_m{0,1,2}_1080p.txt`、`trace_m{0,1,2}_params.txt`、`mem_m{0,1,2}.txt`、`mem_m1_4k.txt`、`restore_m{0,1}.txt`、`reuse_m{1,2}.txt`、`reuse_m{1,2}_4k.txt`。

## 7. 结论摘要

1. VFG 一个 pair 的每个中间帧都重算整套 prefix（时间无关，占 62%~86% GPU 时间），这是最大的浪费。
2. 实测用 IAT 钩子跳过 prefix（含 2 次输入上传）+ 低/中模式的少量 OV 还原，可逐字节复现全量结果；单帧 2.5×~5×，pair 整体 2×~3.4×。
3. 低/中模式的 OV 段长度与分辨率无关但偏移随布局变化 → 运行时按 (mode,W,H) 发现；高模式无需发现；发现应放后台，避免卡首帧。
4. 接入点是 `vfg_plugin_pin.cpp`（扩展 IAT 钩子与 thread-local 上下文）和 `vfg_session.cpp`（index≥2 切复用）。已按该设计在插件内实现并通过端到端验证，见第 8 节。

## 8. 插件内实现与端到端验证（2026-12-29）

实现文件（vs-fg 子仓库）：

- 新增 `src/engines/vfg/vfg_reuse.cpp`：前缀复用状态机与 nvcuda IAT 钩子。`VFG_REUSE` 默认开启，设为 `0` 关闭（`reuseOn()`）。
  - 钩住模型 DLL 导入的 `cuLaunchKernel`、`cuMemcpy2DAsync_v2`、`cuMemAlloc_v2`、`cuMemFree_v2`、`cuModuleGetFunction`；`cuMemcpyDtoDAsync_v2` 通过 `GetProcAddress(nvcuda)` 直接解析（模型未导入该符号）。
  - `NvVFX_Load` 区间记录 5 次 scratch 分配：low 校验固定尺寸（与分辨率无关），medium 用 `U = a[0].size / 61` 推导 `61U/32U/96U + 固定 a3/a4`（720p/1080p/1440p/4K 均成立），high 不需要 shadow；按 OV 段表建 `segs`，一次 `cuMemAlloc` 分配 shadow 并切成段。
  - 每个 effect 首次稳态全量 run 校验：launch 总数（low 25 / medium 29 / high 150，high 首跑 173 含 23 个 weight_pack 自动跳过校验）、边界 kernel（`*_attn2` / `dim32_native_prefix_resize`）、尾部 kernel、2 次输入上传，通过后打印 `prefix reuse on: mode=.. WxH prefix=.. tail=.. shadow=.. bytes`；每次校验全量 run 在 boundary 前用 `cuMemcpyDtoDAsync` 把 OV 段快照到 shadow。
  - 同一 pair 后续 run：先按段 `cuMemcpyDtoDAsync` 还原 OV，再跳过 `idx < prefix` 的 launch 和 2 次 DEVICE→ARRAY 上传；输出下载保留。任何 profile 不符 / 还原失败 → 永久关闭该 effect 复用并打 warning（fail-safe 回退全量）。
  - pair 切换（bindPair / tweenDevice / drain / resetLaneCaches）调用 `reuseResetPair` 强制下一 run 走全量以刷新 shadow；`reuseDestroy` 释放 shadow。
- 修改 `src/engines/vfg/vfg_plugin_pin.cpp`（patchIat 内 `reuseResolve()` + `reuseHookFor()`）、`vfg_session.cpp`（Lane 持有 `EffectReuse*`；`runEffect()` 统一包裹 `reuseBeginRun/EndRun`；4 处 `NvVFX_Run` 改为 `runEffect`）、`vfg_internal.h`（声明）、`src/CMakeLists.txt`（加入 `vfg_reuse.cpp`）。
- 端到端测试脚本 `work/vfg-re/e2e_reuse_test.py`：ffms2 读 `media/sintel_trailer_1080p.mp4`（R74 Python `E:\code\VFI\.venv\Scripts\python.exe`），`core.vvfg.FrameGen` 生成后逐帧 blake2b 哈希并统计耗时；用法 `python e2e_reuse_test.py <mode> <multi> <N> [W H]`。

验证结果（同进程参数下 `VFG_REUSE=0` 与默认开启逐帧哈希比对，全部 `diffs=0`）：

| 场景 | 输出帧 | 复用状态 | 哈希差异 |
| --- | --- | --- | --- |
| low 1080p multi6 N3 | 18 | prefix=20 tail=5 shadow=4177920 B | 0 |
| medium 1080p multi6 N4 / N8 | 24 / 48 | prefix=20 tail=9 shadow=23761920 B | 0 / 0 |
| medium 720p multi4 N3 | 12 | prefix=20（U=921600，比例式布局） | 0 |
| medium 4K multi4 N3 | 12 | prefix=20（U≈8.29M） | 0 |
| high 1080p multi6 N4 | 24 | 首跑 173 → 稳态 150，复用跳过 130 | 0 |
| medium 1080p lanes=2 multi6 N4 | 24 | 两个 lane 均 `prefix reuse on` | 0 |

性能观察：

- 端到端单流 `get_frame` 墙钟由 CPU 侧上传/回读主导（R74 走 CPU 路径，每帧回读约 1.8 ms@1080p、13 ms@4K），开关复用的 steady_mean 几乎持平（medium 1080p 3.53 vs 3.59 ms/frame；medium 4K 13.02 vs 13.23；high 1080p 5.97 vs 5.68；低画质 3.41 vs 3.50）。即本测试形态下省下的 GPU 时间被 CPU 传输掩盖。
- GPU 时间收益由 `work/vfg-re/trace/vfgtrace.exe --reuse` 的同步计时给出：high 1080p 约 18–18.7 ms → 3.4–3.6 ms（约 5×）；high 4K 约 16–20 ms → 4.1–4.6 ms（约 4.5×）；medium 1080p 约 2.0–2.5 ms → 1.1–1.3 ms（约 1.8×）。vfgtrace 的 medium 复用实验未做 OV 还原（idx≥2 diffBytes>0），插件实现加了 shadow 还原后 diff=0；high 无 OV 段故 harness 直接 diff=0。
- R74 核心只提供 API 4.2，插件打印 warning 走 CPU 路径；GPU 驻留路径（API 4.3/R82）未在当前 Python 环境验证，其收益应在 GPU 驻留/多请求并发场景更明显。
