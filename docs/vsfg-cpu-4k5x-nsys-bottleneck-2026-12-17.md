# VFG（vvfg）VS CPU 路径 4K 5× 性能诊断（Nsight Systems，2026-12-17）

> 宿主：VapourSynth R82 / API 4.3（`C:\msys64\clang64\bin\python.exe`），脚本 `vk-interop/test/perf_ab.py`。
> 路径：`vvfg` CPU 路径（`resident=0`，源帧在 CPU、未 `GPUUpload`；非 GPU 驻留/互操作）。
> 被测 DLL：`E:\code\dlssg-vfi\vs-fg\bin\vvfg.dll`（2026-12-17 20:44:22，301,568 B，工作区构建）。
> 工具：Nsight Systems 2025.6.3（`nsys profile --trace=cuda`）；`nvprof` 已不可用；本环境无管理员权限，
> CPU sampling / context switch 追踪不可用，且 Windows 不支持 `osrt` trace，故这份分析是 GPU 侧 kernel/拷贝 +
> CUDA API 计时，结合无 profiler 的 `--multi 5` 墙钟与 `VFG_TIMING` 数据得出。

## 结论

1. **真 4K（3840×2160）5× 输出通过，但余量约 9%**：无 profiler 干净复测（真 3840×2160 yuv420p8 SDR 素材）
   稳定 60 对平均 **30.52 ms/对 → 163.8 输出 fps**，预算 150 fps（30 fps×5 = 33.33 ms/对），余量 **+9.2%**。
   （同期 nsys 运行下为 31.4 ms/对、159 fps，差 ~3%，见偶发慢 kernel 段。）
2. **GPU 没有跑满**：nsys 中 GPU 活动跨度 1986.3 ms，kernel+memcpy 合计 1252.9 ms → **GPU busy 63.1%**
   （按对统计 20.43/31.43 ms = **65.4%**）；全部任务串在**单 CUDA stream**，计算与拷贝之间零重叠
   （union busy == sum）。GPU 侧时间构成为 compute 57.9% + memcpy 42.1%。
3. **瓶颈优先级**：
   - **GPU 侧最大单项是生成帧回读**：每帧 `cuMemcpyDtoHAsync` 33.18 MB（3840×2160×4 RGBA）耗时 1.41 ms，
     + DtoA/AtoD 0.37 ms，4 帧累计约 **5.9–7.1 ms/对**（其中 ~1.6 ms/帧，按 4 帧纯拷贝 + 转换占 GPU 跨度约 20%）。
     这可与下一推理重叠或减少打包体积。
   - **每对边界的 host 暴露（GPU 空闲 gap）约 8.9 ms/对**：上一对末帧 unpack（2.2–2.6 ms）+ 下一对
     bind/upload/prepare（~3.3 ms）+ Python/VS 框架与调度开销；除此之外，对内 unpack 已与 GPU 计算重叠。
   - **单对 first-frame 同步与 host 串行**：`cuEventSynchronize` 每对约 5 次，合计 515 ms；每对首帧前要等
     上一对收尾+本对准备，形成典型 31 ms 周期中的 ~20 ms GPU 忙 + ~9 ms 空档。
   - **计算 kernel 无单一大头**：29 launches/inference、2.93 ms/inference；`attn2`(19%)、`depth_to_space2`(11.2%)、
     `downscale_kernel`(11.1%)、`warp_coarse`(8.9%)、`conv_out2`(8.7%) 等，空间采样类合计 >30%，优化需动模型侧
     或换引擎档位，而不是某个 kernel 的性能异常。
4. **偶发慢 kernel 值得排查**：稳态 145/6960 个 kernel >500 µs（103.9 ms = compute 的 14.8%），集中在每个
   inference 的 0 号 downscale 与 24 号 depth_to_space2，平均耗时被少数慢实例抬高约 2.5 倍（中位 vs 均值）。
   更像外部 GPU 竞争/WDDM 时间片/时钟抖动（干净运行比 nsys 快 ~3% 亦支持），需单独验证。

## 素材纠正（影响 2026-12-17 早前报告）

上一份报告 `docs/vsfg-vs-cpu-4k-5x-2026-12-17.md` 及更早测试所用素材
`E:\code\dlssg-vfi\测试数据\media\codec\2160p_vp9_yuv420p_8bit_sdr_189s_mtx_vp9_2160p.mkv`
经 ffprobe 证实实际为 **VP9 3840×1632**、30 fps，而非 3840×2160。`perf_ab.py --w 3840 --h 2160`
按 796 MB 需求读 ffmpeg 的 601 MB 原始流（3840×1632×1.5×64 帧），后面帧读出为空白→被引擎当重复帧快速复制，
导致旧 r1–r5 的数据混入 12–15 对非推理对且几何与内容都不纯。**旧报告的数字只保留作 3840×2160 形态的参考，
素材分辨率已在本报告用真 4K 素材重测并纠正。**

本次使用的真 3840×2160 素材（3840×2160、SDR yuv420p 8-bit、VP9 60 fps，797s 版本）：
`E:\code\dlssg-vfi\测试数据\media\src\2160p_vp9_yuv420p_8bit_sdr_797s_src_【星穹铁道】4.7版本此刻将群星付之一笑4K过场.mkv`
（ASCII 硬链接：`_scratch\vfg-cpu-4k5x-20261217\nsys2160\clip2160p.mkv`）；
其 raw 缓存 `%TEMP%\perf-ab-clip2160p_3840x2160_10000.yuv` = 796,262,400 B（64 帧完整）。

## 运行条件

```
nsys profile --trace=cuda --force-overwrite=true \
  -o _scratch\vfg-cpu-4k5x-20261217\nsys2160\vvfg_cpu_2160p5x_64f \
  C:\msys64\clang64\bin\python.exe vk-interop\test\perf_ab.py vvfg cpu 64 vs-fg\bin \
  --w 3840 --h 2160 --clip _scratch\vfg-cpu-4k5x-20261217\nsys2160\clip2160p.mkv \
  --start 10 --multi 5 --json perf.json --dump perf-dump.json
```

干净基线（无 nsys）同参数，输出到 `nsys2160\perf-clean.json` / `perf-dump-clean.json`。
测量 62 对（`frames=64`，预热 10 帧）：其中 2 对为快速路径：idx 41 = 源 43→44 切镜（raw 帧差
meanabs=69、max=191，scene-cut copy），idx 61 = 尾对 hold。故实际 GPU 推理对 = 62（2 预热 + 60 测量），
共 248 次 inference。

### 干净成绩（真 4K 3840×2160，60 次推理对）

| 口径 | 数值 |
|---|---|
| 稳定对（60 对，排除切镜/尾对） | **30.52 ms/对 → 163.8 输出 fps**（预算 33.33 ms/对，+9.2%） |
| `perf_ab.py` 生成帧均值 / 中位 / p95 | 7.439 ms / 4.867 ms / 17.005 ms（生成帧口径 fps 134.4） |
| `first_ms`（首个生成帧） | 5.275 ms |

## nsys 数据（真 4K，248 次 inference）

- **Kernel**：7192 次，总 725.32 ms（稳态去预热 6960 次 / 702.02 ms → **2.925 ms/inference**，29 kernels/inference）。
- **Memcpy**：1058 次，总 527.63 ms：
  - `cuMemcpyDtoHAsync_v2`：248 次 × 1.411 ms = 349.92 ms，负载 33,177,600 B（3840×2160×4 RGBA；有效 ~23.5 GB/s）。
  - `cuMemcpyHtoDAsync_v2`：66 次 × 1.310 ms = 86.46 ms（稳态 60 次 × 1.327 ms = 79.61 ms；含初装小拷贝 131,072 / 9,473,536 B）。
  - `cuMemcpyDtoAAsync`（kind 7，即 memcpy2D DtoA）：496 次 × 112.37 µs = 55.74 ms（稳态 478 次 / 53.66 ms，2 次/inference）。
  - `cuMemcpyAtoDAsync`（kind 6）：248 次 × 143.21 µs = 35.52 ms（稳态 240 次 / 34.36 ms，1 次/inference）。
- **并行度**：除 2 次初始化拷贝在 stream 7 外，所有 kernel 与 memcpy 都在 **streamId=13**；并集繁忙时间 == 求和 1252.9 ms。
  GPU 活动跨度 1986.3 ms（8.121 s → 10.070 s）→ **63.1%**（按对 busy/span 均值 20.43/31.43 ms = 65.4%）。
- **单对时间线（pair 20，29.32 ms）**：4 次推理各 ~2.9 ms 连续 kernel，各自紧跟 DtoA 0.10 + DtoH 1.26–1.30 +
  2×AtoD 0.11 ms（~1.6 ms/帧）；最后一次 DtoH 后出现 **8.86 ms GPU 空闲 gap**（末帧 host unpack 2.2–2.6 ms +
  下一对 bind/upload/prepare ~3.3 ms + Python/框架），随后下一对首个 HtoD 1.31 ms 才启动 kernel。
  对内下一推理先 issue 再 unpack，unpack 与计算重叠，只有每对末帧的 unpack 暴露。
- **CUDA API（测量窗）**：`cuEventSynchronize` 310 次 515.35 ms（均值 1.66 / 中位 0.724 / 最大 12.88 ms，约 5 次/对）；
  `cuLaunchKernel` 7192 次 61.77 ms（均 8.6 µs，发射开销非瓶颈）；`cuMemcpy2DAsync_v2` 744 次 25.87 ms；
  `cuMemcpyDtoHAsync_v2` 248 次 3.54 ms；`cuMemcpyHtoDAsync_v2` 64 次 3.52 ms；`cuEventRecord` 312 次 3.35 ms。
  初始化：`cuCtxCreate_v2` 1 次 131.06 ms（引擎/上下文懒初始化），`cuModuleLoadData` 25 次 9.2 ms，
  `cuMemAllocHost` 6 次 19.1 ms，`cuMemcpyHtoD_v2` 2 次 11.61 ms（不进入稳态）。

### 计算 kernel 前 9（稳态 702.02 ms 口径）

| kernel | 总 ms | 占比 | 每 inference / 均值 |
|---|---:|---:|---|
| attn2 | 133.1 | 19.0% | ×4，138.6 µs |
| depth_to_space2 | 78.3 | 11.2% | ×4，326.4 µs（中位 256） |
| downscale_kernel | 78.0 | 11.1% | ×4，324.8 µs（中位 230） |
| warp_coarse | 62.1 | 8.9% | ×4，258.9 µs |
| conv_out2 | 61.0 | 8.7% | ×2，127.1 µs |
| attn1 | 47.9 | 6.8% | ×4，49.9 µs |
| conv_out1_b | 30.2 | 4.3% | ×2，126.0 µs |
| conv_proj2 | 29.2 | 4.2% | ×2，121.8 µs |
| conv_out3 | 29.9（全量） | 4.1% | ×2，60.4 µs |

### 偶发慢 kernel

稳态 kernel 中有 145/6960 个 >500 µs，合计 103.9 ms = 稳态 compute 的 **14.8%**；分布在 81 个簇/1.86 s 内，
集中在校准位置 0（downscale，43 次）与 24（depth_to_space2，38 次），其后 conv7(15)、conv_out2(11)、
conv_proj2(9) 等；102/240 次 inference 被波及。均值与中位差异大（downscale 325 vs 230 µs；depth_to_space2 326 vs
256 µs；conv7 101 vs 50 µs），说明不是某 kernel 固定慢，而是外部负载/WDDM 抢占/GPU 时钟或采样抖动；
干净复测 30.52 ms/对 vs nsys 下 31.4 ms/对（~3%）也说明影响真实但幅度有限。若需 kernel 级归因，需在独占
GPU 的安静环境用 Nsight Compute（注意 replay 的权限与风险）。

## 建议的优化方向（按收益/成本排序，未改动代码）

1. **重叠或缩小每帧回读**：33.18 MB RGBA DtoH 1.41 ms + plane 转换 0.37 ms 是单帧最大 GPU 项；可放到独立 stream
   与下一 inference 并行，或直接以更小格式/plane 布局回读（若解码侧支持）。
2. **隐藏每对边界 host gap（8.9 ms）**：把下一对的 upload/bind/prepare 提前到上一对最后一次推理期间执行，
   或减少末帧 host unpack 暴露（异步 lookahead / 多 lane，当前默认 `lanes=1`；需确认引擎/上下文约束与显存代价）。
3. **优化 host unpack（每帧 2.2–2.6 ms，4 帧约 9.6 ms/对）**：向量化/多线程 RGBA→YUV 打包与直通帧路径，
   降低每对边界暴露的 CPU 时间。
4. **计算侧**：无单一大头，29 次 launch/inference 的发射开销可忽略；若需更高余量只能换更轻引擎档位/模型
   或进一步融合空间采样算子，收益不确定。
5. **慢 kernel 抖动排查**：安静/独占环境下复测，确认是否后台进程、WDDM 抢占或 GPU 降频引起。

## 数据与产物

`_scratch\vfg-cpu-4k5x-20261217\nsys2160\`（工作区临时目录，不入库）：
`vvfg_cpu_2160p5x_64f.nsys-rep`（462,881 B）、`vvfg_cpu_2160p5x_64f.sqlite`（1,355,776 B）、
`cuda_api_sum.csv`、`cuda_gpu_kern_sum.csv`、`cuda_gpu_mem_time_sum.csv`、`analysis.txt`、`nanalysis.txt`、
`perf.json`、`perf-dump.json`、`perf-clean.json`、`perf-dump-clean.json`、`clean-stdout.txt`、`clip2160p.mkv`（硬链接）。
分析脚本：`_scratch\vfg-cpu-4k5x-20261217\nsys_analyze.py`（nsys-metrics 查询 + csv 聚合）。
首次误用 3840×1632 素材的 nsys 产物保留在 `_scratch\vfg-cpu-4k5x-20261217\nsys\`（仅作问题复现证据）。
