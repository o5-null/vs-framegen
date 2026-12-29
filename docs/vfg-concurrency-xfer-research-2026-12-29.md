# VFG 多请求并发与 CPU 传输降噪调研（2026-12-29）

环境：RTX 3080 10GB；VapourSynth R82（`.venv`，API 4.3，core 默认 24 线程、`max_cache_size=16340`）；
`vs-fg\bin\vvfg.dll` 含 `FG_RESIDENT_BUILD` GPU 驻留分支与 prefix 复用（commit `2693392`）。
本文合并两路只读调研子代理的结论；实验脚本/原始日志在 `work\vfg-re\`（并发）、`work\vfg-re\xfer\`（传输）。
未修改插件源码。

---

## 1. 多请求并发

### 1.1 结论

- **当前 vvfg 不会真正并行处理多个帧请求。** `FrameGen` 以 `fmUnordered` 注册（`vs-fg/src/common/fg_create.cpp:1307-1341`）。
  R82 线程池对 `fmUnordered` 的 `arInitial` 与 `arAllFramesReady` 都持**实例级串行锁**
  （`work/vs-src/vsthreadpool.cpp:214-215`；另见 `docs/vsfg-vs-prefetch-research-2026-12-16.md:8-12`），
  同一滤镜实例一次只进入一个 `getFrame`。
- 第二层串行化：进程唯一 `VfgSession` + `g_sessionLock`（`vfg_session.cpp:1487-1489`，`acquire` 1492-1563，
  同一进程只支持一种尺寸/布局/档位），`Impl::lock`（394），且 `VfgSession::generate` 全程持 `s.lock`
  （1723）；GPU 驻留路径同样持锁（`vfg_gpu_filter.cpp:70`、`vfg_session.cpp:1629-1692`）。
- 实测（`work\vfg-re\concurrent_probe.py`，high 1080p multi6，R82）：
  - 串行 4 帧 29.8 ms；4 线程并发（同 pair 连续 targets）`TOTAL_WALL_MS 49.6`，**反而慢 66%**；
    日志逐帧串行、实际执行顺序 5→3→4→2，出现 `host wait slot=1 16.45 ms`（乱序请求抛弃了预取）。
  - 跨 pair 并发（`PROBE_PICK=spread`）同样逐帧串行，反复 `host prepare`/全量 run，wall 57.4 ms。
  - `fmParallelRequests` 只让 `arInitial` 并行，`arAllFramesReady` 仍串行；此前真实 vvfg 变异构建实测无收益
    （`docs/vsfg-vs-prefetch-research-2026-12-16.md:162-200`）。真并行必须 `fmParallel`。
- mpv 侧其实一直在发多请求：`vf_vapoursynth.c` 的 `max_requests` 默认 `av_cpu_count()`（本机 24），
  `gpu-in && maxrequests<0` 时收紧为 2（`docs/vsfg-vs-prefetch-research-2026-12-16.md:85-102` 引用
  `vk-interop/mpv-src/video/filter/vf_vapoursynth.c:756-776,1446-1454`）；是插件/VS 的串行锁让它们排队。

### 1.2 prefix 复用与并发的冲突点

`EffectReuse` 是每 lane/effect 一份（`vfg_reuse.cpp:38-73`），但同一 effect 同一时刻只能有一个 `NvVFX_Run`、
只能绑定一个 pair：`reuseResetPair`（403-408）在 `bindPair`、`tweenDevice`、`drainLane`、`hostDrain`、
`resetLaneCaches` 时把 `pairHasFull=false`；`reuseBeginRun/EndRun`（410-492）通过 thread-local `g_active`
（127）修改同一份 `launchIdx/pairHasFull/shadow`。同一 effect 并发 Run 会竞争同一 scratch/shadow 与 SDK
pair 状态；不同 pair 在同一 effect 上交错会反复触发全量 run（实测 lanes=2 时同一 pair 拆给两条 lane，
每条 lane 各跑一次全量校验/shadow：`sync=3.87/2.73 ms`，GPU 工作量 +40%）。

### 1.3 方案对比

| 方案 | 做法 | 真实并行 | 改动/风险 | 预期 |
| --- | --- | --- | --- | --- |
| A 多 Lane/多 effect 并行 | 改 `fmParallel`；按 `(streamId,pairIndex)` 把请求亲和到固定 lane；同 pair 串行在同一 lane 保留复用，不同 pair 并行；per-lane 锁替换 `generate` 全局锁；packed 缓冲 per-lane 或加锁 | 多 effect 可并行不同 pair；同 pair 仍串行 | 高：注册模式、session/lane 生命周期、共享 packed 缓冲（`vfg_session.cpp:368-375,899-980`）、`arInitial` 并发只读安全、VRAM/加载抖动；GPU 驻留路径目前只用 lane0 需拒绝/忽略 lanes>1 | medium/low 多 pair 并发理论 1.2–1.6×；high 1080p GPU 已 ~80% 饱和几乎无收益；同 pair 无收益甚至因重复全量变差 |
| B 单 effect + 按 pair 分组/请求队列 | 保持 `fmUnordered`；插件层对同 pair 并发/乱序请求按 `mfIndex` 排序合并，避免乱序切 pair 与过期预取；`EffectReuse` 加 `(streamId,pairIndex,mfCount,format)` 校验和线程断言 | 无并行，只消除乱序回退 | 中低：`vfg_session.cpp`+`cpu_schedule.cpp` 请求队列/排序；与现有两槽预取统一 | 实测并发乱序 49.6 → 串行 29.8 ms（约 1.66× 回退修复空间）；跨 pair 首帧全量成本仍在 |
| C 单 effect + 主机/GPU 流水化 | 保持现状（`fmUnordered` + `HostScheduler` 两槽环 + prefix 复用），继续优化 CPU 传输/预取 | 无并行（已有异步重叠） | 低 | 已接近平台期；`multi=2` 时每对只有一个 tween，prefix 完全无命中；剩余收益主要来自 §2 传输优化 |

显存/加载代价（10GB 卡）：每 lane medium 1080p ≈546–714 MiB、4K ≈1.57–1.9 GiB；high 1080p ≈1.4 GB、
4K ≈2 GB（`vs-fg/docs/engines.md:139-162,255-287`）。每 lane 首次加载 medium 1.6–2.3 s、low 1.4–1.9 s、
high 0.42–0.68 s，需懒建。`ensureLane` 已有显存守卫（`vfg_session.cpp:667-696`，余量 256 MiB）。

### 1.4 建议

1. **短期先做 B**：加同 pair 请求队列/排序，修乱序导致的过期预取与重复全量；`EffectReuse` 增加 pair key
   与同 effect 重入断言；保持 `VFG_REUSE=0/1` 逐帧哈希一致。
2. **确需多请求并行再做 A 原型**（限定 2 lane、medium/low、按 pair 亲和，复用
   `vs-fg/test/probe/vfgmultiefx.cpp` 先验证多 effect 语义），以「多 pair 并发吞吐提升 >15–20%、不触发
   WDDM 分页、逐字节一致」为切换门槛；high 档保持单 lane。
3. 现成验证脚本：`work\vfg-re\concurrent_probe.py`（serial/pool、`PROBE_PICK=spread`、`VFG_LANES`）。

---

## 2. CPU 路径传输/格式转换降噪

### 2.1 现状数据流（file:line）

- CPU 路径**没有任何 GPU 侧格式转换**：打包/解包/转换全在 CPU，GPU 只做 `HtoD → NvVFX_Run → DtoH`。
  所有 host 缓冲已用 pinned 内存（`cuMemAllocHost`）与异步拷贝 API，但存在同步点打断流水。
- 入口 `fg_filter.cpp:188-250`（`arInitial` 198-249 请求 srcA/srcA+1，按 lookahead 请求 srcA+2）；
  `generate`（`vfg_session.cpp:1723` 起，`fg_filter.cpp:622-625` 调用）。
- `hostPreparePair`（`vfg_session.cpp:1262-1285`）：`ensureLane`（660-713）→`drainLane`（749-764，两次
  `cuStreamSynchronize`）→`reserveHost`（1007-1027，`batchHost` pinned 每中间帧一份）→`bindPair`
  （1076-1100，`reuseResetPair`）。
- `upload`（1036-1071）：`packShared`（899-980）：RGBS 直接拷贝进 pinned `packed`
  （场景 `vfg_session.cpp:949-951`）；YUV 逐行 `fg::yuvRowToRgb`（944）+`fg::packRow`（954）成 RGB float 再打包。
  `packed` 双槽 pinned（700-709）→`cuMemcpyHtoDAsync_v2`（975）+`cuEventRecord packedDone`（977）。
- `hostSubmit`（1287-1327）：设 DstImage0/FrameIndex → `runEffect`（1385-1391，包 `reuseBeginRun/EndRun`
  与 `nvf.run`）→`cuEventRecord runDone`（1310-1313）→copyStream `cuStreamWaitEvent`（1314-1319）→
  `cuMemcpyDtoHAsync_v2` 到 `batchHost`（1320-1324）→`cuEventRecord done`（1325）。
- 下一槽预取 `cpu_schedule.cpp:79-93`；`hostWait`（1329-1348，`cuEventSynchronize done`）；
  `hostUnpack`（1350-1361）→`unpack`（1401-1455）：RGBS 并行 `fg::unpackRow`（1408-1415）；
  YUV 用 `YuvRowWriter`（1420-1421），**仅 8-bit 420 有 AVX2 融合写回**
  （`writeBlock8Bit420PackedAvx2`，1422-1434），**10-bit/通用路径逐 chroma band 建临时
  `vector<float> rgb` 再写**（1436-1453）。
- 非批处理/多 lane 路径：`tweenLane0`（1184-1255，issue 1036-1071、download 1461-1482，`hostOut` pinned
  554），`tweenMulti`（1109-1166，共享 packed 两槽、仅 lane0 的 ctx 分配）。
- `VFG_TIMING` 的 `rb_ms` 实际测的是 **CPU unpack（含格式转换）**，不是 DtoH 拷贝本身；`up_ms` 包含
  `packShared` + HtoD（已摊入每帧均值）。
- 已知原因：10-bit 无融合解包、pack 先建临时 RGB float、每对 `drainLane` 两次 stream 同步阻断跨对
  预取、每帧 100 MB 输出的首次触碰页错误（4K RGBS 的 unpack 呈 7.3 ms 与 27–31 ms 双峰）。

### 2.2 实测量级（medium multi=6，R82，合成/实片源）

| 输入格式/分辨率 | wall/帧 | unpack(rb) | up（每对） | steady eval | 备注 |
| --- | --- | --- | --- | --- | --- |
| RGBS 1080p | 2.93 ms | 1.75 ms（~60%） | 1.57 ms | 0.17 ms | 合成源 stdout 均值 3.57 / 中位 2.81 |
| RGBS 4K | 19.55 ms | 16.90 ms | 5.72 ms | 0.25 ms | unpack 双峰 7.3 与 27–31 ms；stdout 23.2 / 26.0 |
| YUV420P10 1080p | 2.98 ms | 1.60 ms | 2.85 ms | 0.14 ms | rb 稳态 ≈1.57，stdout 2.95 / 2.04 |
| YUV420P10 4K | 9.60 ms | 6.04 ms | 10.85 ms | 0.14 ms | prep 10.83 ms；stdout 9.18 / 7.12 |

### 2.3 R82 GPU 驻留路径

- `std.GPUUpload` → `core.vvfg.FrameGen(..., resident=2)` → `std.GPUDownload` 在 R82 下**无需改插件即可运行**：
  `getVulkanAPI`/GPU 帧导出导入链路正常，`resident=2` 只接受 3-plane YUV 帧（RGBS 输入报错）。
  探测日志：`mode=1 640x360 prefix reuse on`、`device submit count=1 1.05 ms`、`gpu-resident 6.46 ms`（冷）。
- 1080p YUV10 对比（`xfer_gpu_bench.py`）：CPU 路径 stdout 3.386/2.400 ms（eval 0.86、rb 1.84、wall 3.28）；
  GPU 帧直出 stdout 2.923/3.175 ms（gpu-resident 2.86 ms、device submit 0.23 ms、wait 0.00）；
  GPU+`GPUDownload` stdout 3.997/4.111 ms（插件 gpu-resident 0.79 ms，GPUDownload 等待+回读 ≈3.2 ms/帧）。
  即**纯 Python 下 `Resident=1`（尾端下载）反而更慢**；只有宿主零拷贝（`Resident=2`）才可能显著收益。
- 正确性：10-bit CPU 与 GPU 路径的输出哈希 35 个生成帧全部不同，`max|diff|` 尚未量化（文档称 GPU 路径
  8-bit 逐字节一致、10-bit ≤1 LSB，需后续实测复核）；4K GPU 路径未测；GPU 路径 2.9 ms 的分段构成未测。
- 宿主侧：`vk-interop` 的 `vfg_bridge_gpu.cpp` 走 D3D11 NV12/P010 texture + `ID3D11Fence`，
  blit→RGB tex→`cuMemcpy2D`→VFG→`cuMemcpy2D`→blit（mpv 的共享纹理无法直接 register CUDA，所以有中间拷贝）；
  k7 模板 `MEMC_VFG_NV.vpy` 的 `Resident=0/1/2` 选项已存在（37-52 行）。真实 mpv 零拷贝宿主是否已可用未验证。

### 2.4 优化方案与预期

1. **CPU 路径内（低风险，优先）**：
   - `vfg_session.cpp:1420-1453` 补 10-bit YUV 的 AVX2 融合解包（YUV420P10/422/444 通用），目标 4K unpack
     6.0→≤2 ms、1080p 1.6→≤0.6 ms。
   - 融合 pack（903-958）：YUV→RGBA 一步写进 pinned `packed`，省临时 RGB float 与一次内存遍历；4K prep
     10.85→≤7 ms。
   - 跨对预取：利用现有 `hostCanPrefetchNextPair/hostPrefetchNextPair` 钩子（`cpu_schedule.h:63-75`）和
     src[2] 双缓冲，让下一对首帧在等待当前对时启动（注意 `drainLane` 的两次 `cuStreamSynchronize` 需改为
     event 等待，否则预取无效）。
   - 缓解 4K 每帧 100 MB 输出页错误双峰：预热输出缓冲/复用；`VFG_DIAG=1` 可观测。
   - 输入选 YUV420P10 而非 RGBS，传输/转换成本约减半；若上游是 RGB 则先评估转换归属。
2. **GPU 驻留路径**：补分段计时（2.9 ms 构成）、4K GPU 驻留实测、10-bit `max|diff|` 像素复核；
   确认 mpv/`vk-interop` 是否已支持 API 4.3 GPU 帧零拷贝直通（`Resident=2` 无回读）。
3. **成功判据**：1080p CPU 路径总传输+转换 ≤0.5–1 ms/帧（目标 2.9→~1.5 ms）、4K YUV10 ≤3–4 ms/帧；
   GPU 驻留零拷贝下插件端只计引擎时间；所有模式/分辨率逐帧哈希与基线一致（10-bit GPU 路径需先量化容差）。

---

## 3. 下一步建议（综合两路）

1. 传输线先做 CPU 路径融合解包（10-bit AVX2）+ 融合 pack + `drainLane` 改事件等待 + 跨对预取（风险低、
   收益直接），同时修并发线的乱序请求排序/过期预取问题（方案 B）。
2. 之后视需求做 `fmParallel` + 双 lane 按 pair 亲和的并发原型（方案 A，限定 medium/low）。
3. GPU 驻留线先完成 10-bit 像素差复核、4K 与零拷贝宿主确认，再决定是否把主线推到 `Resident=2`。

---

## 4. 实现记录：YUV420P10 融合转换（2026-12-29）

已落地 CPU 路径的 10-bit 全量转换优化，改动均在 `vs-fg` 子仓库（未 push）：

- `vs-fg/src/common/yuv_pack420.h`：新增 `writeBlock10Bit420PackedAvx2(chromaRow, row0, row1,
  eightBit)`，直接从 packed `R10G10B10A2` 两行生成 `uint16_t` 平面 YUV420P10（luma/chroma 运算顺序与
  `writeBlockScalar` 完全一致：左结合矩阵、按行预累加再求和、除以 `2*(1-k)`、clamp→+0.5→trunc），
  chroma 尾部条带按标量处理并用 `yuvStoreSample(..., 2, ...)` 保持舍入一致。
- `vs-fg/src/engines/vfg/vfg_session.cpp`：`unpack()` 的 AVX2 融合分支从 8-bit 扩到 8/10-bit 4:2:0
  SDR（`plain.bits == 10` 时调用 `writeBlock10Bit420PackedAvx2`），8-bit 路径不变。
- `vs-fg/src/common/yuv_matrix.h`：把现有 4:2:0 AVX2 行转换重构为 `template <bool ApplyCurve>
  yuvRowToRgb420Avx2`；PQ/HLG 仍走 `<true>`，新增 SDR `bytes == 2` 入口走 `<false>`，使
  `packShared()` 的 YUV420P10→RGB 行转换由逐像素标量变为 AVX2，再用 `packRow` 打包。

### 4.1 逐位一致验证

- 测试脚本 `work/vfg-re/yuv10_exact_test.py`：322×182 非常规对齐 YUV420P10（4×3 色块 + Bicubic 缩放，
  含空间/逐帧变化色度与 AVX 尾部），multi=2、6 源帧 → 12 输出帧，逐帧全部平面 blake2b。
  - 默认 limited BT.709：基线 `HASHES 1a4ef56b50879ae43d6748b0a4f2a5f3`，新 DLL `reuse=0` 与
    `reuse=1` 均完全一致。
  - `_Matrix=6, _ColorRange=1`（full-range BT.601）：基线/新 DLL 均
    `HASHES 54ea0acea5fafebcb71039d16a71744f`。
  - `_Transfer=16, _Primaries=9`（HDR 属性）：基线/新 DLL 哈希一致（CPU 路径 pack/unpack 用
    `plain.transfer=2` 不套曲线，HDR 模板路径另由 d3d12 `fg_io.cpp` 使用并保持原语义）。
- 全量 `build.bat` 8 个目标全部编译成功。

### 4.2 性能实测（R82，合成源，medium multi=6，VFG_TIMING 热稳态）

| 格式/分辨率 | 指标 | 优化前 | 优化后 | 变化 |
| --- | --- | --- | --- | --- |
| YUV420P10 1080p | `host prepare`（每 pair，含打包+上传） | 2.55 ms | 0.58 ms | -77% |
| YUV420P10 1080p | `host unpack`（每帧） | 1.75 ms | 0.56 ms | -68% |
| YUV420P10 1080p | stdout 墙钟 pass1 均值/中位 | 2.83 / 2.275 ms | 1.63 / 1.107 ms | -42% |
| YUV420P10 4K | `host prepare` | 9.3–9.6 ms | 2.47–2.68 ms | -72% |
| YUV420P10 4K | `host unpack` | 5.8–6.1 ms | 2.32–2.83 ms | -60% |
| YUV420P10 4K | stdout 墙钟 pass1 均值/中位 | 7.19 / 6.798 ms | 4.16 / 3.671 ms | -42% |

（`xfer_cpu_bench.py` 增加可选 `VFG_DLL` 环境变量以直接跑基线/新 DLL 对比。）

### 4.3 否决的实验

- 在 `writeBlock10Bit420PackedAvx2` 中用非临时写（`_mm_stream_si128/_mm_stream_si64` + 每线程
  `_mm_sfence()`，16 字节对齐时启用）试图省 RFO 读：4K 墙钟均值反升到 4.69 ms（中位 4.53 ms），
  多线程流式写相互干扰，已撤销。

### 4.4 现状与剩余项

- 打包与解包均已接近主机内存带宽下限：4K 每帧读写约 58 MB（打包 33 MB + 回读/解包 25 MB），
  ~2.4 ms ≈ 24 GB/s。再压 CPU 路径收益有限，下阶段应转向 GPU 驻留零拷贝（`Resident=2`）或
  更小的回读格式。
- 并发线（`fmParallel` + 多 lane/pair 亲和、`EffectReuse` pair key、乱序请求/过期预取整理）尚未实现；
  跨对预取还需补「下一对第二个源帧」的取帧路径。当前默认仍为单 lane 串行（fmUnordered）。
