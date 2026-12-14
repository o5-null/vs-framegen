# vs-framegen 0.4.0 流水线与并行化审计（2026-12-14）

## 结论

0.4.0 的每条路径都是**「一对帧一次性做完、主机等到底」的串行链**：上传 → 检测 → 推理 →
回写 → 发布，全部在调用线程上首尾相接，每对帧还有 3–6 次主机阻塞等待；GPU 驻留路径
（`vfg_gpu_filter.cpp` / `dlssg_gpu_filter.cpp`）甚至自带一把覆盖整个 `getFrame` 的互斥，
把 VS 核心的并发请求压回 1。0.3.0 的 CPU 路径里有的两件流水线（源面上传缓存、
in-between 的 issue/serve 事件重叠）在 0.4.0 的驻留路径里没有搬过来。

实测（4K 3840×1632、240 输出帧、`VDLSSG_TRACE` 抓 `vfg/pair` span）：

| 场景 | 0.3.0 | 0.4.0 |
|---|---|---|
| CPU 路径 m2 pair 中位 | 0.10 ms（slot0 零拷贝） | 14.95 ms |
| CPU 路径 m2 总忙时 | 6.78 s | 8.17 s |
| pair 并发度（同时在内） | 1 | 1 |
| 强制全 hold（Dup=1.0）pair 中位 | 0.36 ms | 30.05 ms |

并发度 1 不是测量错误：两版在任何时刻都只有一个 pair 在飞，`busy/wall ≈ 0.95`，
pair 之间的空档只有 0.05–0.07 ms。

## 已定位的串行点与可优化项（按 4K 收益排序）

### 1. 主机侧切镜/重复检测（4K 8.5 ms/对；已并行化，见「落地进展」）
- `vs-fg/src/fg_scene.cpp:26-155`：`measureScene` 纯单线程，先把两帧亮度按 step=4 采样进
  `std::vector<float>`（4K 约 4.1 MB，每对 malloc/free），再做 block-max、
  `sqrt/atan2` 直方图三遍。trace 实测 span `vfg/scene` 中位 **8.5 ms**（两版相同）。
- 非驻留路径开 `cadence_threshold>0` 时（k7f 模板把用户 `Dup` 映射成 cadence，`duplicate=0`），
  `vs-fg/src/fg_filter.cpp:293-360` 的 cadence 分支按源帧下标缓存结果（`repeatAt`，16 帧窗口），
  `decidePair` 再测一次（`fg_pair.cpp:169-175`）。trace 里 `vfg/scene` n=121 与「generate 114 +
  cut 7」正好吻合，**没有每对重复测量**；cadence 组内的便宜判定实测 6–8 ms（来自 slot0 的
  `makeSourceFrame` + 缓存检查），不是重复跑 `measureScene`。
- 驻留路径同样走主机 `fg::measureScene`（`vfg_gpu_filter.cpp:301-306`），尽管
  `vfg_gpu.cpp:251-252` 已经加载并校验了 `scene_measure` 内核，从未调用。
- 桥接路径（vvfg Resident≥1）已经在 GPU 上做同一指标：`vfg_bridge_gpu.cpp:230`、
  `:556-626`（只回读 96 字节计数器）——说明 GPU 化可行，VS 滤镜路径没接。
- 期望：检测挪到 GPU 或至少按源帧号缓存 + 行并行，4K 每对省 2–6 ms；cadence 与
  decidePair 的重复测量直接消掉 1 次。

### 2. 驻留路径每个输出帧重做源帧转换（1–3 ms/帧，5× 时 6–8 次）
- `vfg_gpu_filter.cpp:353` 无条件 `toSourceSlot(a,0)/(b,1)` → `yuvToRgba`；
  cadence 组里引擎只跑一次（`:356-368` 命中 `cadenceG/cadenceK` 即跳过），但颜色转换不跳。
- 0.3.0 CPU 路径有源面 2 槽缓存：`vfg_session.cpp:659-673` 的 `source()` 命中
  `sharedIndex[]` 就跳过上传；0.4.0 的 `tweenDevice` 每次把缓存打回 `-1`（`:601-602`）。
- 期望 1–1.5 ms/帧，并减少 6–32 次 import/export（`vsgpu_cu.cpp:127-133` 明确不能跨帧复用，
  每次 `cuImportExternalMemory`/`cuMemFree`）。

### 3. 发布是异步的，但立刻被排空（1–3 ms/帧）
- `vfg_gpu.cpp:582-597` `publishOutput` 只 `cuSignalExternalSemaphoresAsync`，随后
  `:386-387` 两次 `finishImports`（内部 `cuStreamSynchronize`，`:290-298`）把它变回同步。
- 每输出帧共 6 次主机等待：2×`waitGPUFrame`（`vfg_gpu.cpp:306`）、`:354` 的 `sync()`、
  `:546` 的 `finishImports`、`:386-387` 两次。
- 这与项目规范冲突：`docs/vs-plugin-gpu-resident-spec.md:142-146` 禁止帧函数里的主机阻塞等待。

### 4. 没有跨 pair 流水（潜在 3–6 ms/对）
- `vfg_gpu_filter.cpp:174` 的 `stage->lock`、`dlssg_gpu_filter.cpp:197` 的 `Stage::lock`
  覆盖整段 getFrame；CPU 路径另有全局 `g_lock`（`ngx_session_impl.h:43`，
  `ngx_session.cpp:52`、`ngx_generate.cpp:52`、`ngx_resident.cpp:49/278`）。
- `fg_create.cpp:886-887` 用 `fmUnordered`（等价串行）；注释 `:868-872` 记录了
  `fmParallelRequests` 在 10 GB 卡上被 WDDM 换页（9 ms → 700 ms）的历史。
- 全仓库没有 inflight / queue depth / double buffer 参数。
- 若恢复 ≥2 对在飞：每 lane 10 面 × 33 MB ≈ 332 MB，`fg_create.cpp:869-870` 记录过
  5 lane ≈1.4 GB 时的换页，需要按显存预算限流。

### 5. 引擎提交未流水化（驻留路径）
- `vfg_session.cpp:583-600` `tweenDevice` 把 NvVFX_Run 排完再单次 `cuStreamSynchronize`；
  0.3.0 与 0.4.0 的 CPU 路径都有 issue/serve 重叠（`:708-736`、`:973-1013`，
  1080p 实测 medium 26%/high 7%），驻留路径没用；`done[8]` 事件从未等待。
- NGX/D3D12 侧同样是逐 pass 等待：`ngx_session.cpp:396` evaluate → `:415` `endAndWait`，
  `d3d12_ctx.cpp:689-719` `SetEventOnCompletion`+`WaitForSingleObject(INFINITE)`。
  0.3.0 注释（`ngx_session.cpp:2661-2662`）说明「批成一个 list 再等」被验证为错，
  可行方向是跨 pair 等待（上传下一对时等上一对 fence），而不是同对合批。

### 6. 回读解包单线程（1–3 ms/对，0.3.0 是并行的）
- `vs-fg/src/ngx_color_io.cpp:167-263`：4:2:0 打包回读后 Y 平面逐行 `memcpy`、chroma 逐 word
  拆 U/V，裸单线程；同文件非打包分支（`:294`、`:328`、`:366`）都用了 `parallelRows`。
  0.3.0 对应路径三条全并行（`v0.3.0:vs-dlssg/src/ngx_session.cpp:1207/1228/1263`）。

### 7. 行池被复制成两份、各带一把 job 锁（并发时 1–2 ms/帧）
- `row_pool.h:126` 的 `job_` 注释：整个 `run()` 期间持有，两幅图不会并行布局；
  `fg_io.cpp:72-180` 又复制了一份同样的 `RowPool`，两把锁互不相干但同样串行。

### 8. 小但确定的问题
- 每对 `std::vector<float>(count*2)`（`fg_scene.cpp:41`）→ 改成员缓冲。
- 桥接 `vfg_bridge_gpu.cpp:922-933` 输入 blits 后 `waitIdle`，`:960-968` 引擎前后又两次
  `ctxPushCurrent`+排空；`:839` 限制 `count>kOutMax(8)`，`kMaxMulti` 由桥接声明。
- `dlssg_gpu_filter.cpp:306-319` 隐患：有外部 `_SceneChange*` 且 `duplicateThreshold>0` 时，
  `needsMeasure=false` 会把 GPU 帧交给 CPU `measureScene` 读 `getReadPtr`。
- 驻留路径未接 PQ/HLG 线性化（`vfg_gpu.cpp:457-501` 只做矩阵+量化，`transfer.h` 未使用）。

## 与「0.3.0 vfg 4K 5× 24fps 稳定」的对照

本次统一口径（4K 3840×1632、30 fps 源、240 输出帧、mpv gpu-next、无窗口遮挡）：

| 路径 | 0.3.0 | 0.4.0 |
|---|---|---|
| dlssg m2 Resident=0（cadence 检测走 CPU） | 14.55 / 13.97 ms | 16.72 / 16.60 ms |
| dlssg m2 Resident=1 | 22.8 / 27.8 ms | 18.95 / 18.23 ms |
| dlssg m5 Resident=1（INI 临时改 5） | 24.97 / 21.93 ms | 16.48 / 16.58 ms |
| dlssg m2 / m5 Resident=2 | 25.9 / 24.7 ms | 18.9 / 16.6 ms |
| vfg m5 Resident=1 / 2 | 32.3 / 32.4 ms | 23.35 / 22.36 ms |

即：**非驻留时 0.4.0 更慢**（cadence 检测重复测量 + slot0 重算，见第 1、2 条），
**走驻留路径时 0.4.0 反而快 20–35%**（0.3.0 的驻留路径在这种工程里没有对应实现）。
30 fps 源 5× 需要 6 ms/输出帧，实测 16–22 ms，两版都达不到纯吞吐意义上的「5× 实时」。
用户所说的 0.3.0「4K 5× 24fps 稳定」需要对齐具体配置（引擎是 vvfg 还是 vdlssg、
是否 `pre_h` 降分辨率、输出分辨率、Resident 档位、是否 SDR 8bit）才能复现。

## 验证方法

- `VDLSSG_TRACE=1`（命名管道 `\\.\pipe\mpv_threadwatch`，`vtrace.h:92`）→ 抓 `vfg/pair`、
  `vfg/scene`、`vfg/generate`（`fg_filter.cpp:579-599` 带 `eval/upload/readback/gpu/copy/wall`）；
  `.scratch/perf/trace_run.py` + `analyze_trace.py` 已能出并发度、忙时、空档。注意驻留路径
  **没有接 vtrace**，需要补打点。
- `VFG_TIMING=1`、`VFG_DIAG`、`VFG_MEM_TRACE`、`VSGPU_IMPORT_TRACE`（`vsgpu_cu.cpp:75`
  打 import HIT/次数）、`VFG_BATCH`（只作用于 CPU 路径）。
- A/B 口径固定：4K 素材、`--untimed --frames=240`、`init→finished playback`、
  看门狗 kill；跨时段只比紧邻对。

## 采集脚本与数据

- `.scratch/perf/trace_run.py`（管道的 ctypes 服务端 + mpv 启动）、`analyze_trace.py`
- `.scratch/perf/trace040.jsonl`、`trace030.jsonl`、`trace040_dup0.jsonl`、
  `trace_dupall_pkg030/040.jsonl`

## 落地进展（本地提交，未 push）

- `04a1de9` 检测并行化：`fg_scene.cpp` 的采样与 blockMax/方向直方图两遍都走
  `vdlssg::parallelRows`，band 各自累积后合并一次；`atan2` 改为数 `tan(kπ/9)` 边界穿越
  （`-0.0` 的非对称边界显式保留）；luma 网格改为 4 块上限的 scratch 池（一次播放有 24 个
  VS 工作线程会调用，`thread_local` 会各留 4 MB）。`vfg/scene` 中位 **7.13 → 1.20 ms**，
  p90 9.81 → 2.31；110 组合成用例 `blockMax` 逐位相同、`hog` Δ ≤ 3e-13，真实 4K 的 7 个
  cut 事件（帧号 + hog）逐字相同。端到端 4K/2× −14%（同一负载窗口）。
- `4aa85d8` 源帧转换按帧号缓存：`vfg_gpu_filter.cpp` 的 `convertSourceCached()` 以
  「源帧号 + slot 基址 + 完整格式」为键，同组内每个源帧只转一次（旧逻辑是
  `2*(k*multi-1)` 次）。60 帧 4K/5× 的 framemd5 逐帧相同；中间槽单帧 6.1/6.8/7.0 →
  3.4/3.8/4.1 ms。显存零增量（槽本来就存在）。
- `0edf19b` 延迟回收：`finishImports` 的 `streamSynchronize` 只为 `cuMemFree` 的合法性，
  改为 6 槽事件环 + 完成后再归还；`destroyStage` 先 `drainAllPending` 再清 imports。
  帧引用必须在 plane 导出循环**之后**取（先取会让 `planeExportable` 看到 refcount≠1，
  mpv 报 `Only a plane handed to the foreign API can be exported` 并禁用滤镜）。framemd5
  不变，4×240 帧无 `ILLEGAL_ADDRESS`、`pendingWaits` 0；滤镜级约 −0.95 ms/输出帧。

## 测量口径修正

- `run-mpv.ps1` 固定 `--geometry=4000:3000 --vo=gpu-next`，4K 呈现本身约 11 ms/帧，滤镜收益
  会被 VO 吃掉（`m5_r1` 端到端 A/B 因此看不到差异）。**滤镜级吞吐一律用 `-Vo null`**；
  滤镜内部耗时看 `VFG_TIMING` 逐帧输出。
- 同机若有游戏/壁纸进程占 GPU（本例 `SilverPalaceClient` 曾把 util 拉到 91–99%），只能做
  相邻交替的相对比较；绝对值等负载干净后再取。


## 干净负载终测（2026-12-14 17:19–17:21，GPU util 1–14%，无游戏）

同一 4K 3840×1632 / 30 fps 素材，240 帧，`run-mpv.ps1` 的 init→finished 口径，
每臂两轮、按 030/040/040/030 交替；040 为本文六项优化后的本地构建。

| vo | vpy | 0.3.0 ms/帧 | 040+fix ms/帧 | 差 |
|---|---|---|---|---|
| null | `_perf_dlssg_m2`（vdlssg 2×） | 13.27 | **11.32** | −15% |
| null | `_perf_vfg_m5_r1`（vvfg 驻留 5×） | 20.47 | **6.91** | −66% |
| gpu-next | `_perf_dlssg_m2` | 14.11 | **12.25** | −13% |
| gpu-next | `_perf_vfg_m5_r1` | 21.67 | **8.93** | −59% |

- `m5_r1` 在 `-Vo null` 达 144 fps，gpu-next 实际呈现路径 112 fps（≈ 24 fps×5 所需 120 fps 的
  93%）；0.3.0 同配置只有 46–50 fps，此前「0.3.0 4K 5× 24 fps 稳定」的说法在这套模板上不成立。
- `m2` 两版都受解码/呈现限制：040 只在 `-Vo null` 上领先 15%，gpu-next 下差距缩到 13%，
  与 4K 呈现本身 ~2 ms 的固定成本一致。
