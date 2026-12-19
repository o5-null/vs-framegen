# 互操作 / GPU 驻留路径为什么没有更快（2026-12-19 分析）

## 结论先行

1. **"CPU 路径"并不是 CPU 生成**：DLSS-G/VFG 算法两边都在 GPU 上执行；CPU 路径只表示输入上传/结果回读走 CPU。GPU 驻留省掉的只是拷贝，而拷贝在当前 CPU 路径里已被异步流水线掩盖，不是瓶颈。
2. **perf_ab 的 GPU 模式口径放大了差距**：`perf_ab.py` 的 GPU 模式链尾是 `GPUDownload`，每个输出帧（包括直通帧）都要把 4K 帧回读到 CPU。12-19 4K5x 低背景轮：CPU 180.7 fps（pair 27.67 ms = 4×6.901 + 0.067），GPU 166.6 fps（pair 30.02 ms = 4×6.116 + 5.556）。
   - 仅直通帧回读差就有 5.556 − 0.067 ≈ **5.5 ms/对**，比两边 pair 总差（2.35 ms）还大；生成帧的 6.116 ms 里也含 GPUDownload。
   - 真实 `Resident=2` 是零拷贝输出，没有这一步，所以 perf_ab 的 "GPU 慢 7–8%" 不能当作驻留路径真实吞吐。
3. **真实 mpv 端到端并没有慢 1.7 s**：12-19 报告用 `finished playback` 的绝对时间比较，但互操作的 Vulkan VO 初始化比 VS `output timing` 晚约 1.5 s。统一按 `first video frame after restart shown → finished playback` 重算：
   - 官方 CPU realtime 5s：4.511 → 9.789 = **5.278 s**，44 次 `dropping one`；
   - 互操作 GPU realtime 5s：6.010 → 11.467 = **5.457 s**，819 帧入队、0 丢帧；
   - 官方 CPU untimed 2s：4.629 → 6.902 = **2.273 s**；互操作 GPU：6.021 → 8.424 = **2.403 s**（约 +5%）。
   即真实播放下互操作只慢约 3–5%，且实时轮反而没有丢帧。
4. **互操作目前仍不更快 / 略慢的真实原因，是驻留路径自身仍有串行同步与额外 GPU 工作**（GPU 利用率仅 29–34% 平均、峰值 63–64%，GPU 在等 fence 而不是算满）：
   - vdlssg 每个生成帧：pass2 `residentRun(..., async=false)` 主机阻塞等 D3D12 队列（`dlssg_gpu_filter.cpp:445`），随后 `waitFence` + `fromOutputBuffer`（:470）。
   - **当前工作树的 vdlssg 没有接上 12-16 的延迟归还**（已在同日后续修复，见下节）：`dlssg_gpu_stage.h:108-122` 定义了 `PendingRelease`，但 `dlssg_gpu.cpp:434-441` 的 `finishImports` 仍是每次 `cuStreamSynchronize` + `releaseOne`；`fromOutputBuffer` 里（:740）还会为输出帧再同步一次。每帧 2–3 次主机等流，异步 pass1 的收益被抵消。`vfg_gpu.cpp:143` 的 `deferRelease` 只用于 vvfg。
   - resident 路径每个输出帧都跑一次 reset pass（`dlssg_gpu_filter.cpp:406-418` 每帧 `pass1.reset=true`）；CPU 路径同一对只 reset 一次（`ngx_generate.cpp:80-85`），并用 async pass ring + prefetch 把下一帧评估与当前帧回读重叠（:344-356）。
   - `GPU_SCENE` / `GPU_CADENCE` 节点每个源帧 `cuStreamSynchronize` 回读 88 字节测量块（`vsgpu_pilot.cpp:893-916`，由 :977、:1078 调用），把检测挪到了串行关键路径上，而 CPU 路径的内建检测在 CPU/异步侧。
   - 输入并非零拷贝：日志 `input: fmt=yuv420p hwctx=0000000000000000`，nvdec/Vulkan 解码后仍下载到 CPU，再由 `GPUUpLoad` 上传；只有输出端零拷贝。
   - 互操作还多占约 1.7–2.7 GB 显存（峰值约 6.0 GB vs 3.3–4.3 GB）。
5. **测试环境与配置差异**使绝对比较失真：两边 VO/解码配置不同（官方 D3D11 d3d11va + 最小化窗口；互操作 Vulkan nvdec + 屏幕外窗口 + `framedrop=decoder+vo`），测试期间后台 GPU 占用 9–43%，12-18 vvfg 实时轮还出现 A/V 失步（另案，不能与 12-19 直接比）。

## 为什么 CPU 路径已经够快

- 12-16 记录：vdlssg CPU 路径开 async pass ring 时 220–225 fps，关掉 `VDLSSG_ASYNC=0` 掉到 163.7 fps，说明异步重叠已经吃掉了"提交→等 GPU"这一段。
- 12-17/18 又做了融合 AVX2 unpack、`RowPool` 并行解包等优化；12-19 CPU 生成帧中位数 3.5–4.0 ms（长尾 p95 20–27 ms 被异步掩盖），4K5x 达到 180 fps，高于 150 fps 目标。
- 因此互操作想更快，必须同时在同步/流水线上不退化；当前它省掉的拷贝收益，被 vdlssg 每帧同步、每帧 reset、GPU 检测同步抵消掉了。

## 下一步可做的判别实验（未改代码）

1. 给 perf_ab 加 `--no-download` / GPU 输出 sink，比较真正的零拷贝滤镜吞吐（排除 GPUDownload 口径）。
2. 把 12-16 的延迟归还真正补回 `dlssg_gpu.cpp` 的 `finishImports`（照 `vfg_gpu.cpp` 的 `deferRelease`），用 `VDLSSG_TIMING=1` 看 `import/release/pass2/readback` 分段。
3. 临时关掉模板里的 `GPU_SCENE` / `GPU_CADENCE`（或只留一个），量化每源帧同步的代价。
4. 在同一个互操作宿主里用同一 Vulkan 配置分别跑 `Resident=0` 与 `Resident=2`，剥离宿主/驱动差异。
5. 真实 mpv A/B 统一按 `first video frame shown → finished playback` 计时，并记录丢帧数。

## 证据位置

- 对比报告：`docs/vsfg-dlssg-cpu-interop-4k5x-2026-12-19.md`、`docs/vsfg-interop-4k5x-2026-12-18.md`
- perf_ab 口径：`vk-interop/test/perf_ab.py:143-158`
- resident 链：`vs-fg/src/dlssg_gpu_filter.cpp:406-478`；`vs-fg/src/dlssg_gpu.cpp:434-441, 698-741`；`vs-fg/src/ngx_resident.cpp:93-177`
- CPU 异步环：`vs-fg/src/ngx_generate.cpp:80-85, 117-125, 344-356`
- 检测节点：`vs-fg/src/vsgpu_pilot.cpp:893-916, 977, 1078`；`k7sfunc/src/k7sfunc/mod_vpy.py:1021-1061`
- 12-19 日志：`_scratch/dlssg-4k5x-20261219/*.mpvlog`、`batch2.txt`、`batch3.txt`

## 同日后续：修复与验证（21:00–21:30）

### 已实施

1. **perf_ab 增加 `--no-download`**（`vk-interop/test/perf_ab.py`）
   - GPU 模式直接以 GPU 输出节点为 sink，不再每帧 `GPUDownload`；与 `--hash` 互斥。
   - 结果 JSON 增加 `no_download` 字段。
2. **恢复 vdlssg 延迟归还**（`vs-fg/src/dlssg_gpu.cpp`，+140/-4）
   - 照 `vfg_gpu.cpp` 补齐 `CuEvents`、`releasePending` / `drainCompleted` / `deferRelease` / `drainAllPending` / `destroyPendingEvents`。
   - `finishImports` 通过 CUDA event 延迟归还 import 槽，不再每帧 `cuStreamSynchronize`；destroy 时统一 drain。
   - `importFrame` / `importField` / `importOutput` 补错误清理，并在导出循环后用 `addFrameRef` 持有源帧引用。
   - 旧 DLL 备份：`_scratch/vdlssg-20261217.bak.dll`（513,536 B）；新 DLL：`vs-fg/bin/vdlssg.dll`（516,608 B，SHA256 `957F66A3…520853`），并同步到隔离互操作包 `_scratch/vfg-interop-20261218/mpv-resident/vs-plugins/vdlssg.dll`。
   - `vs-fg/src/build.bat` 编译退出 0（158 s）；`vk-interop/test/vdlssg_resident.py` PASS，16 帧 luma 与 CPU 路径最大差 1，真实插帧、resident=2/1 拒收和运动拒绝均通过。
   - 未改 `dev/mpv`，未提交/推送。

### 数值结果（4K 30fps→5×，背景 GPU 约 40–67%）

- **perf_ab 口径**：改前 GPU-dl `pair 39.1–41.9 ms`，GPU-nodl `pair 26.3–30.7 ms`；改后 GPU-nodl `pair 24.75 ms`（gen 5.353 ms/pt 3.344 ms），接近 CPU 的 `pair 33.13 ms` 之外仍有约 25% 纯滤镜优势。GPUDownload 仍贡献约 2.5 ms/帧，证明旧口径确实放大了差距。
- **旧 DLL vs 新 DLL（同一隔离 interop 宿主交替）**：
  - untimed 2s：`output timing→finished` 旧 5.35 s（5.795/4.910），新 5.00 s（5.017/4.983），约 **-6.6%**；`first→finished` 旧 3.16 s，新 2.85 s。
  - realtime 5s：旧 `7.860 s` / 810 帧，新 `7.635 s` / 819 帧，约 **-3%**；两组均 0 丢帧、0 desync。
  - 显存峰值增量新旧均约 4.08–4.13 GiB，无持续累积迹象。
- **official vs interop（成对）**：
  - untimed 2s `first→finished`：高背景轮 official 3.32/3.58 s，interop 新 DLL 2.67/2.57 s；清洁基线轮 official 2.27/2.27 s，interop 2.40/2.47 s（互操作略慢 5–8%）。
  - realtime 5s：official `first→finished` 6.04/7.34 s、丢帧 50/52、desync 1/1；interop 5.72/5.76 s、丢帧 0/0、desync 0/0。
- **同宿主 `Resident=0` vs `Resident=2`（interop 宿主，背景约 49–55%）**：
  - untimed 2s `timing→finished`：r0 6.064 s → r2 4.878 s（**-19.6%**）；`first→finished` 3.863 → 2.716 s。
  - realtime 5s：r0 `8.963/6.645 s`、desync 1；r2 `8.726/5.929 s`、desync 0；两者 `dropping one` 均为 0。说明 official 的 50 帧丢帧还受其宿主配置（D3D11 + 最小化窗口）影响，不能全归因于 CPU 路径。
- **检测节点开销（同宿主 r2，关掉 `GPU_SCENE`/`GPU_CADENCE`）**：
  - untimed 2s `timing→finished` 4.878 → 4.546 s（**-6.8%**），`first→finished` 2.716 → 2.539 s。
  - realtime 5s `timing→finished` 8.726 → 7.747 s（**-11%**），`first→finished` 5.929 → 5.566 s。
  - 两节点每源帧的 `cuStreamSynchronize` 回读（`vsgpu_pilot.cpp:893-916`）约占总吞吐 5–7%，是当前驻留路径最明确的下一步优化点。

### 当前判断

延迟归还修复后，**同一宿主内**驻留路径已明显快于 CPU 路径（untimed 约 -20%）；但相对 official 端到端仍有约 1.5–2.5 s 的 Vulkan/VO/VS 首帧启动开销，且 `GPU_SCENE`/`GPU_CADENCE` 同步、每帧 reset、输入仍经 CPU 上传等成本仍在，因此“从启动到 finished 的总时间”不一定领先。用户看到“互操作没有更快”，主要是旧口径（GPUDownload）、启动开销和检测同步叠加的结果，而不是 GPU 驻留本身没有收益。

### 后续建议

1. 异步化/消除 `GPU_SCENE` 与 `GPU_CADENCE` 的每源帧 `cuStreamSynchronize`（优先，约 5–7%）。
2. 把 resident 路径每帧 reset 改为每对一次，并评估 pass2 `async=false` 能否与下一对预取重叠。
3. 处理 Vulkan/VS 首帧启动延迟（shader 预编译/缓存、VO 初始化）。
4. 单独跟踪 `perf_ab` GPU 模式偶发退出 `3221225477`（0xC0000005）；该现象在改延迟归还前就存在，不是本次改动引入。
5. 输入仍为 `hwdec=auto` 下载后 `GPUUpload` 上传；若要进一步减拷贝，需要解码端 Vulkan/D3D 帧直接导入。

## GPU_SCENE / GPU_CADENCE 异步回读改造（vsgpu_pilot，2026-12-19）

### 改动

- 新增 `vs-fg/src/vsgpu_detect.{h,cpp}`：`DetectAsync` 单槽异步检测，设备缓冲 `VfgGpuMeasure` + `cuMemHostAlloc` 页锁定主机缓冲 + CUDA event；`launch()` 只提交导出/导入、`waitInput`、测量 kernel、`cuMemcpy2DAsync` 和 `eventRecord`，`finishPending()` 再等待 event、归约并释放 imports/帧引用。
- `vsgpu_cu.{h,cpp}` 增加 host alloc/free 与 event 符号加载；`vsgpu_pilot.cpp` 的 `getFrameScene`/`getFrameCadence` 改为预取下一对边界，并调整 `requestFrameFilter` 次数为 `N+1` 以防源帧被原地交权（`HandOff::Input`）导致上游缓存失效。
- `build_pilot.bat` 加入 `vsgpu_detect.cpp`。旧 DLL 保留在 `_scratch/vfg-interop-20261218/mpv-resident/vs-plugins/vsgpucopy.dll`。

### 热稳态结果（4K 3840×2160，clip2160p_30fps，每节点独立进程）

- 基准：`_scratch/dlssg-4k5x-20261219/bench_detect.py` 预热 8 帧，仅统计第 8–31 帧（24 样本）；每节点独立进程避免 VapourSynth 帧缓存串扰（同一进程内 `both` 曾出现 1.6 ms 的伪结果）。
- 语义：`pilot_scene.py` / `pilot_cadence.py` 通过；32 帧 Scene/Cadence 属性新旧 DLL 逐帧完全一致。
- 5 轮交替配对（背景 GPU 利用率 35–48%，噪声较大）：
  - `scene`：旧 mean 均值 6.091 ms，新 6.138 ms，配对差 +0.047 ms（新快 2/5）。
  - `cadence`：旧 6.056 ms，新 5.970 ms，配对差 -0.085 ms（新快 4/5），基本持平。
  - `both`（Scene→Cadence 串联）：旧 8.145 ms（median 8.416，p95 12.560），新 6.621 ms（median 7.233，p95 10.615），配对平均 **-1.525 ms（约 -18.7%）**，5 轮 4 胜。

### 单槽初版结论

单节点顺序取帧时，单槽实现仍要等上一 pair 的 event 才提交下一 pair，GPU 在 CPU 导出/发射间隙可能空转；单槽测试下 `both` 有一定收益，但受后台噪声影响较大。

### 双槽跟进（2026-12-19）

- `DetectAsync` 扩为双槽：两套设备/页锁定主机缓冲与两个 CUDA event；`launch()` 优先用空闲槽，两槽都占用时自动完成最旧 pending 到 `outcomes_` 后复用；新增 `finishIndex(index)` / `hasPendingFor(index)`。
- `Scene` 与 `Cadence` 均改为本帧先把下一 pair / 下一预取边界提交到另一个槽，再按索引等待本帧需要的结果；冷启动/乱序仍先提交当前 pair，避免队列反序。
- 语义：`pilot_scene.py` / `pilot_cadence.py`、32 帧属性与旧 DLL 完全一致；另做倒序 + 41 次乱序取样（覆盖双槽强制完成路径），0 mismatch。
- 10 轮新旧交替热稳态配对（warmup=8，n=24，背景 GPU 34–46%）：
  - `scene`：旧 mean 均值 5.641 ms，新 5.120 ms；配对差中位数 **-0.675 ms（-12.4%）**，9/10 轮新快。
  - `cadence`：旧 5.009 ms，新 5.061 ms；配对差中位数 -0.035 ms，5/10 轮新快，基本持平。
  - `both`：旧 6.000 ms，新 6.158 ms；配对差中位数 +0.092 ms，5/10 轮新快，无明显变化（受背景 GPU 波动影响）。
- 当前判断：双槽对 `scene` 的异步回读掩盖了 CPU 导出/发射间隙，收益稳定；`cadence`/`both` 主要受 GPU 工作与背景噪声限制，未观察到可重复的额外收益。
- 槽位淘汰修正：`acquireFreeSlot` 在双槽均占用时优先完成 `pending.index > requestIndex` 中索引最大的过期未来槽，避免 backward seek 后旧高索引 pending 长期占槽；重建后 `pilot_scene.py` / `pilot_cadence.py` 通过，32 帧属性哈希与旧 DLL 一致，41 次乱序取样 0 mismatch；随后 3 轮快速热稳态 sanity（背景波动较大）中 scene 新快 2/3、cadence 新快 3/3，主结论仍以 10 轮配对为准。
