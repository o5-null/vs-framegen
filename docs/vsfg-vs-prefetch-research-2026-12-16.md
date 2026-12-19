# vsfg VapourSynth 帧预取与固定耗时隐藏调研（2026-12-16）

## 结论

1. **VapourSynth 核心没有内置的「帧预取（prefetch）」机制，也没有 `core.std.Prefetch`。**
   - 所谓 prefetch 只能由宿主发起：宿主通过 `getFrameAsync` 同时请求多个输出帧（Python 绑定的 `frames(prefetch=, backlog=)` 只是这个循环的封装），或滤镜在 `arInitial` 里用 `requestFrameFilter` 提前请求上游源帧。
   - 插件无法让 core 提前生成/调度自己的输出帧；`getFrame` 必须返回当前帧，或带着未完成请求返回 `nullptr` 等待 core 再次进入 `arAllFramesReady`。
2. **`fmUnordered` 与 `fmParallelRequests` 的准确差异**（R82 `work/vs-src/vsthreadpool.cpp:214-215`）：
   - `fmUnordered`：同一滤镜实例的 `arInitial` 和 `arAllFramesReady` 都持实例串行锁。
   - `fmParallelRequests`：只有 `arAllFramesReady`（以及后续再次进入的 `arAllFramesReady`）持串行锁，`arInitial` 可并发执行。
   - `fmParallel`：完全不持实例锁；`fmFrameState`：单帧状态锁（仅一个帧上下文能进入）。
   - API4/R82 的 `VapourSynth4.h:177-182` 只有以上 4 种；`fmSerial` 只存在于旧 API3 的 `VapourSynth.h:150-154`，R82 核心没有 `fmSerial`。
3. **当前 vsfg 的固定处理耗时不是瓶颈，且不能靠 VS 侧预取「消灭」，只能靠宿主缓冲或与上游工作重叠来隐藏。**
   - 实测当前 `vvfg.dll`（1080p、multi=2、CPU 路径、合成内存源）生成帧稳态间隔约 **6.0–6.4 ms**（此前记录的 10ms 是旧数据；当前工作区已有 upload 异步化 / AVX2 yuv / 检测并行化等改动）。
   - 60fps 下 multi=2 的输出预算是 16.7 ms/输出帧（33 ms/对），生成帧 6ms 远低于预算；`mpv` 默认 CPU 路径并发请求数为 `av_cpu_count()`（本机 24），已经用宿主多帧请求把单帧延迟藏在队列里。
   - 当宿主请求窗口只有 2（mpv `gpu-in` 自动收紧到 2）且上游有明显解码耗时时，真正的杠杆是**提高宿主并发窗口**，不是改滤镜模式：10ms 上游延迟下，prefetch 2→3 把平均输出间隔从 **8.58 ms 降到 5.49 ms**。
4. **`fmParallelRequests` 临时构建在当前单 lane 代码上实测没有吞吐收益，不建议切换。**
   - 之前回退的根因是旧 5 lane 设计（10GB 卡上 5 × ~1.4GB 进 WDDM 分页，9ms→~700ms/帧）；现在 `vfg_session.cpp:322` 是单个 `std::unique_ptr<Lane>`，这个内存灾难前提已不存在。
   - 但真实 vvfg 临时变体与 `fmUnordered` 基线在 prefetch=2/3/4/6、无延迟/10ms 延迟下基本一致（生成帧间隔差异在噪声内），且 multi=2 的输出模式使 prefetch=2 窗口内的下一帧并不请求新源帧，`arInitial` 并发没有可重叠的新上游请求。
5. **`arInitial` 提前请求更远源帧（方案 B）可以流水化上游解码，但隐藏不了引擎自身耗时，且会增加当前帧等待与内存占用。** 合成实验在 decode=10ms、engine=10ms、prefetch=2、lookahead=1 时，`fmUnordered` 的稳态间隔从 14.76 ms 降到 13.62 ms，收益有限，且仍不如 `fmParallelRequests`（10.36 ms）；真实 vsfg 上代价大于收益。
6. **插件内提前做下一对/下一帧引擎工作（方案 A）不被 VS 直接支持，只能自建后台线程/异步流 + 结果队列。** 它不减少总工作量，只把工作前移；在当前 6ms/帧、预算 16.7ms/帧的余量下没有必要，并会引入 seek、乱序、错误传播和显存/内存驻留复杂度。

---

## 依据

### 1. VapourSynth 请求/调度模型

头文件与 R82 源码位于 `C:\msys64\clang64\include\vapoursynth\` 与 `E:\code\dlssg-vfi\work\vs-src\`（R82 tag，commit `2b621093c383b97d639457706e1e06a6b9bced56`）。

**滤镜模式语义**

- `VapourSynth4.h:177-182`：
  - `fmParallel = 0`：完全并行；
  - `fmParallelRequests = 1`：单线程处理，但可以提前请求一帧或多帧所需输入；
  - `fmUnordered = 2`：每次请求修改内部状态（如读文件的源滤镜）；
  - `fmFrameState = 3`：仅单帧处理状态，外部兼容用。
- `VapourSynth.h:150-154`（旧 API3）：`fmUnordered = 300`、`fmSerial = 400`；API4 已无 `fmSerial`。
- `work/vs-src/vsthreadpool.cpp:214-215`：
  ```cpp
  // Does the filter need the per instance mutex? fmFrameState, fmUnordered and fmParallelRequests (when in the arAllFramesReady state) use this
  bool useSerialLock = (filterMode == fmFrameState || filterMode == fmUnordered || (filterMode == fmParallelRequests && !frameContext->first));
  ```
  `!frameContext->first` 即 `arAllFramesReady` 及之后的重入；`arInitial` 时 `first` 为 true。
- `work/vs-src/vsthreadpool.cpp:220-240`：`useSerialLock` 时 `node->serialMutex.try_lock()` 失败会 `continue` 跳过该任务，等锁释放后再被调度；`fmFrameState` 还限制 `serialFrame/serialOwner` 只能一个帧上下文持有。
- `work/vs-src/vsthreadpool.cpp:76-78`：任务按 `reqOrder`、再按帧号排序：
  ```cpp
  return (a->reqOrder < b->reqOrder) || (a->reqOrder == b->reqOrder && a->key.second < b->key.second);
  ```
- `work/vs-src/vsthreadpool.cpp:471-474`：外部请求递增 `reqOrder`；`work/vs-src/vsthreadpool.cpp:526-534`：内部请求继承 notify 的 `reqOrder`（已有则取 `min`）。因此输出帧 n 的源帧请求优先级不高于 n，后续输出帧的 `arInitial` 会被排在当前帧的 `arAllFramesReady` 之后/被串行锁挡住。

**`requestFrameFilter` / `getFrameFilter` / `nullptr` 返回值**

- `VapourSynth4.h:428-431`：`getFrameFilter`、`requestFrameFilter`、`releaseFrameEarly` 的注释都写明“only use inside a filter's getframe function”；`n` 会被 clamp 到 clip 范围；请求的帧默认保留到当前帧处理结束，除非调用 `releaseFrameEarly`。
- `work/vs-src/vsapi.cpp:140-143`：`requestFrameFilter` 只是把 `(node, clamped n)` 追加到 `frameCtx->reqList`，不会立即同步执行。
- `work/vs-src/vsapi.cpp:145-158`：`getFrameFilter` 只在当前上下文的 `availableFrames` 里查找；找不到返回 `nullptr`，不会触发阻塞等待。
- `work/vs-src/vsthreadpool.cpp:266-286`：
  ```cpp
  bool frameProcessingDone = f || frameContext->hasError();
  if (f && frameContext->reqList.size() > 0)
      core->logFatal("A frame was returned at the end of processing by " + node->name + " but there are still outstanding requests");
  bool requestedFrames = frameContext->reqList.size() > 0 && !frameProcessingDone;
  ```
- `work/vs-src/vsthreadpool.cpp:308-319`：`requestedFrames` 时逐个 `startInternalRequest`，并把 `numFrameRequests` 设为请求数；请求全部完成后通知当前上下文重新入队。
- `work/vs-src/vsthreadpool.cpp:360-371`：如果返回 `nullptr`、没有错误、也没有未完成请求：
  ```cpp
  std::string message = "No frame returned at the end of processing by " + node->name;
  core->logFatal(message);
  ```
- 推论：
  - 在 `arInitial` 中调用 `requestFrameFilter` 后返回 `nullptr` 合法，core 会等待所有请求帧就绪后再次调用该上下文的 `arAllFramesReady`。
  - 在 `arAllFramesReady` 中也可以调用 `requestFrameFilter`，但必须返回 `nullptr`（不能同时返回帧，否则 fatal），core 会等待新请求并再次进入 `arAllFramesReady`；这等于**阻塞当前输出帧**去等额外请求，不能用来后台预取当前帧。
  - 未调用 `requestFrameFilter` 直接返回 `nullptr` 会 fatal（`No frame returned...`），不会自动重试。

**缓存与预取**

- `VapourSynth4.h:506`：`setMaxCacheSize` 只是“更积极回收内存的软上限，不是硬限制”。
- `work/vs-src/vsapi.cpp:713-718`：`setMaxCacheSize(bytes <= 0)` 返回当前 limit，否则 `set_limit(bytes)`。
- `work/vs-src/vscore.h:803-804`：默认 `defaultCacheSize = 20` 帧、`cacheHistoryLookahead = 100`。
- `work/vs-src/vscore.cpp:1129-1136`：`cacheEnabled = (consumers.size() != 1) || (consumers.size() == 1 && consumers[0].requestPattern != rpStrictSpatial && consumers[0].requestPattern != rpNoFrameReuse)`；普通 `rpGeneral` 会保留缓存。
- `work/vs-src/vscore.cpp:1305-1380`：`VSNode::getFrameInternal` 返回帧时若 `cacheEnabled` 则插入该节点缓存。上游帧被缓存后，后续同一帧号的请求可直接命中，但缓存受软上限与回收策略影响，不是保证。
- 无 `Prefetch` 过滤器：`grep -rn Prefetch work/vs-src` 无结果；本机 `core.std` 只有 `SetAudioCache` / `SetVideoCache`（`internalfilters.cpp:232-233`），Python 侧 `vapoursynth.pyx:2702-2805` 的 `frames(prefetch, backlog)` 是宿主用 `getFrameAsync` 并发请求并限制重排队列的循环。
- `mpv` 在 `vf_vapoursynth.c:980-984` teardown 时调用 `setMaxCacheSize(1 << 14)`（16 KB，故意压小缓存以释放输入滤镜引用）并 `clearCoreCaches`；不能依赖 VS 缓存长期保留多帧。

### 2. mpv 侧如何请求帧

- `vk-interop/mpv-src/video/filter/vf_vapoursynth.c:756-776`：`process` 里循环 `for (int n = 0; n < p->max_requests; n++)`，对未请求槽调用 `getFrameAsync(p->out_frameno + n, ...)`；即 mpv 本身已经一次性向 VS 请求多帧。
- `vk-interop/mpv-src/video/filter/vf_vapoursynth.c:740-745`：按顺序取 `requested[0]` 输出并前移队列。
- `vk-interop/mpv-src/video/filter/vf_vapoursynth.c:1446-1454`：
  ```c
  p->max_requests_default = p->opts->maxrequests;
  if (p->max_requests_default < 0)
      p->max_requests_default = av_cpu_count();
  p->max_requests = p->max_requests_default;
  // 解码器池只有约 6 张 Vulkan 帧，4 路并发会抽干 -> "decoder frame not ready"。
  // ...
  if (p->opts->gpu_in && p->opts->maxrequests < 0)
      p->max_requests = 2;
  ```
  `concurrent-frames` 选项默认 `auto`（`-1`），范围 1–99（`vf_vapoursynth.c:1518-1522`）；`buffered-frames` 默认 4，实际缓冲为 `maxbuffer * max_requests`。
- `vk-interop/mpv-src/video/filter/vf_vsgpu.c:634`：`vf_process` 只是把上游帧上传/透传到 Vulkan，不向 VS 请求帧；向 VS 请求帧的是 `vf_vapoursynth.c`。
- 因此 mpv 侧**能**提前触发多帧请求，且默认已经在做；`gpu-in` 路径在 `auto` 时被限制为 2 路，用户可通过 `concurrent-frames` 显式覆盖（需要自行承担解码器池与显存风险）。

### 3. 当前 vsfg 源码事实

- `vs-fg/src/fg_create.cpp:863-897`：`FrameGen` 以 `fmUnordered` 注册（CPU 路径 `createVideoFilter2(..., fmUnordered, ...)`，GPU 输出路径 `createVideoFilterEx2(..., fmUnordered, ...)`）；注释 866-872 记录此前试过 `fmParallelRequests` 并因 5 lane × 1.4GB 进 WDDM 分页（9ms→~700ms/帧）回退。
- `vs-fg/src/fg_filter.cpp:197-245`：`arInitial` 请求 `srcA`、`slot != 0` 时 `srcA+1`、`kFeedAhead` 时 `srcA+2`、mv 帧以及 cadence 检测的 `srcA-2..srcA+3` 各两次。
- `vs-fg/src/fg_filter.cpp:247-330`：`arAllFramesReady` 中 `getFrameFilter` 取源帧、检测并调用 `session->generate(...)`；`slot == 0` 直接 `makeSourceFrame` 返回源帧（无引擎）。
- `vs-fg/src/vfg_session.cpp:322`：Impl 只有单个 `std::unique_ptr<Lane> lane`；`vfg_session.cpp:303-318` 的 Lane 有 `src[2]`、`dst[8]`、`done[8]`、`outDone[8]`、`outRead[8]` 等。
- `vs-fg/src/vfg_session.cpp:813-941`：CPU `tween()` 同步路径；`bindPair` 上传两源并绑定，`issue` 入队 run + D2H + event；batch 且 `count>1` 时会在等待当前帧后先 `issue` 下一张再 `unpack` 当前帧；`count==1`（multi=2 时每对一个 in-between）走 direct 路径 bind→run→download 同步。
- `vs-fg/src/vfg_session.cpp:1237-1263`：`VfgSession::generate` 持 `s.lock` 同步调用 `tween`。
- `vs-fg/src/vfg_gpu_filter.cpp:199-205`：GPU 驻留滤镜的 `arAllFramesReady` 用 `stage->lock` 串行。
- `vs-fg/src/vfg_session.cpp:1154-1185` 已有 `generateDeviceAsync` 等 GPU 设备异步接口（供 GPU 驻留路径）；CPU `generate` 目前是同步的。

---

## 实验

所有实验产物在 `E:\code\dlssg-vfi\work\` 下；每次测试都限帧（12–48 输出帧）并在结束时立即退出进程，未出现 TDR/硬复位。

### 实验 1：合成插件验证 VS 调度（CPU，无 GPU）

文件：

- 插件源码 `E:\code\dlssg-vfi\work\pfx-exp\pfx.cpp`（`src` 源滤镜、`gate` 模拟引擎滤镜、`delay` 上游延迟滤镜）
- 宿主脚本 `E:\code\dlssg-vfi\work\pfx-exp\run_pfx.py`

编译命令：

```powershell
C:/msys64/clang64/bin/clang++.exe -shared -O2 -std=c++17 `
  -I C:/msys64/clang64/include/vapoursynth `
  -o E:/code/dlssg-vfi/work/pfx-exp/pfx.dll `
  E:/code/dlssg-vfi/work/pfx-exp/pfx.cpp -lwinmm
```

运行示例：

```powershell
C:\msys64\clang64\bin\python.exe work\pfx-exp\run_pfx.py <mode> <prefetch> <decode_ms> <engine_ms> <lookahead> 12 <log>
# mode: 2=fmUnordered, 1=fmParallelRequests
```

结果（12 帧，`engine_ms=10`，`lookahead=0`；`avg_gap_ms` 为第 3 帧之后的稳态输出间隔）：

| decode_ms | mode | prefetch=1 | prefetch=2 | prefetch=3 | prefetch=4 |
|---|---|---|---|---|---|
| 5 | fmUnordered(2) | 15.64 | 12.53 | 11.98 | 11.34 |
| 5 | fmParallelRequests(1) | 15.58 | 10.17 | 10.16 | 10.18 |
| 10 | fmUnordered(2) | 20.69 | 14.76 | 13.77 | — |
| 10 | fmParallelRequests(1) | 20.60 | 10.36 | 10.29 | — |
| 15 | fmUnordered(2) | — | 16.95 | — | — |
| 15 | fmParallelRequests(1) | — | 12.53 | — | — |

`decode_ms=10, engine_ms=10, prefetch=2, lookahead=1`：

- `fmUnordered`：总耗时 170.1 ms，稳态间隔 13.62 ms（lookahead=0 为 189.6 ms / 14.76 ms）
- `fmParallelRequests`：总耗时 140.1 ms，稳态间隔 10.31 ms（lookahead=0 为 140.2 ms / 10.36 ms）

解读：合成源是每个输出帧都请求新源帧的 1:1 模式，所以 `fmParallelRequests` 能让下一帧 `arInitial` 在当前帧 `arAllFramesReady` 期间请求新源帧，隐藏约 `min(decode, engine)` 的上游耗时；`fmUnordered` 下 `arInitial` 被串行锁挡住。`lookahead=1` 能让 `fmUnordered` 略微流水化，但仍明显差于 `fmParallelRequests`。该实验证明机制，不代表 vsfg 的实际请求模式（vsfg multi=2 每 2 个输出帧才需要 1 个新源帧）。

### 实验 2：真实 vvfg 临时 `fmParallelRequests` 变体

临时源码与构建：

- 复制 `vs-fg/src` 到 `E:\code\dlssg-vfi\work\vvfg-prefetch-exp\exp-src`，仅把 `fg_create.cpp` 中两处 `fmUnordered` 改为 `fmParallelRequests`（含注释字符串；未改生产源码）。
- 构建脚本 `E:\code\dlssg-vfi\work\vvfg-prefetch-exp\build_exp.bat`，输出 `work\vvfg-prefetch-exp\exp-bin\vvfg.dll`，`vfg` 引擎目录用 junction 指向 `vs-fg\bin\vfg`。
- 构建结果：exit 0，DLL 288768 字节，与生产 `vs-fg\bin\vvfg.dll` 同尺寸。

宿主脚本 `E:\code\dlssg-vfi\work\vvfg-prefetch-exp\run_vvfg.py`（复用 `vk-interop/test/perf_ab.py` 的解码/源帧构造；1080p 1920×816、multi=2、CPU 路径、`gpu=0`；用 `node.frames(prefetch=N)` 并发请求；可选 `pfx.delay` 给上游每帧加延迟）：

```powershell
C:\msys64\clang64\bin\python.exe run_vvfg.py <prefetch> 24 <plugin_dir> 2 vvfg.dll [delay_ms]
```

基线（生产 `vs-fg\bin\vvfg.dll`，无上游延迟，24 源帧=48 输出帧）：

| prefetch | total_ms | steady_avg_gap | gen_avg_gap |
|---|---|---|---|
| 1 | 1705.8 | 3.29 | 6.36 |
| 2 | 1938.9 | 3.32 | 6.36 |
| 4 | 1677.2 | 3.13 | 5.98 |
| 8 | 1748.2 | 3.22 | 6.16 |

（total 包含约 1.6s 的引擎首次加载；gen_avg_gap 是生成帧与前一个输出帧的间隔，稳态约 6.0–6.4 ms。）

上游延迟 `pfx.delay` 10 ms 下，`fmUnordered` 基线与 `fmParallelRequests` 临时变体对比（`gen_avg_gap` / `steady_avg_gap`，单位 ms）：

| prefetch | 基线 gen / steady | exp gen / steady |
|---|---|---|
| 2 | 16.59 / 8.58 | 16.68 / 8.61 |
| 3 | 10.64 / 5.49 | 11.06 / 5.74 |
| 4 | 9.99 / 5.19 | 10.53 / 5.46 |
| 6 | 9.26 / 4.80 | 9.06 / 4.68 |

解读：

- 当前单 lane vvfg 下，`fmParallelRequests` 与 `fmUnordered` 在真实 CPU 路径上没有可复现的吞吐收益（差异在 ±0.5ms 噪声内）。
- 原因与 vsfg 的输出模式有关：multi=2 时每 2 个输出帧为 `slot0` 源帧 + `slot1` 生成帧，新源帧 `srcA+2` 由下一个生成帧（如 n=3）的 `arInitial` 请求；在 prefetch=2 窗口里，当前生成帧执行时在途的下一帧是 `slot0`（只需已请求的 `srcA+1`），不会发起新源帧请求，所以 `arInitial` 并发没有可重叠的对象。
- 提高 prefetch 深度比改模式更有效：10ms 上游延迟下，prefetch 2→3 使平均输出间隔从 8.58 ms 降到 5.49 ms；prefetch 4/6 进一步到 5.19/4.80 ms。

---

## 方案对比

| 方案 | VS 是否允许 | 能否隐藏延时 | 预估收益 | 代价与风险 | 建议 |
|---|---|---|---|---|---|
| **A. 插件内提前启动下一对/下一帧引擎异步工作** | 不能直接「提前返回未来帧」；只能在插件内自建后台线程/异步 CUDA stream 预计算并缓存结果，`getFrame` 仍须等待当前帧结果或返回 `nullptr` 等请求完成 | 只把引擎工作前移，不减少总工作量；在当前 6ms/帧、预算 16.7ms/帧下对吞吐无必要，可能降低首帧/seek 延迟 | 若跨 pair 预提交，可把下一次 bind/upload/run 与当前 unpack 重叠，理论上省 1–3ms/生成帧（需双缓冲与源帧 lookahead） | 需要结果队列、按帧号缓存、seek/乱序清理、错误传播；多占 1–2 个输出/源帧内存或显存；改动 `vfg_session`/滤镜状态机复杂 | **暂不做**；当前余量充足，优先用宿主并发窗口解决上游延迟 |
| **B. `arInitial` 提前请求更远源帧（如 srcA+2/srcA+3）** | 允许；`requestFrameFilter` 会 clamp，请求帧默认保留到当前帧结束（可 `releaseFrameEarly`） | 可让上游解码提前跑，但不能隐藏引擎自身耗时；当前帧会等待所有已请求帧就绪 | 合成实验 decode=10/engine=10/prefetch=2/lookahead=1：稳态 14.76→13.62ms；真实 vsfg 可能隐藏部分上游解码 | 若 lookahead 帧尚未缓存会直接增加当前帧延迟；每多请求一帧多占源帧引用/缓存（1080p YUV ~3MB，4K ~9.4MB；GPU 驻留时占显存）；cadence 路径已有 ±3 帧多重请求 | **不优先**；只有在实测上游解码是瓶颈且宿主并发无法调高时，才考虑在 pair 边界做 1 帧 lookahead 并限帧测内存 |
| **C. `fmParallelRequests` + 插件内 gate 限制并发** | 允许；core 只对 `arAllFramesReady` 串行，`arInitial` 并发；插件仍可用 `stage->lock`/session 锁串行引擎 | 仅当宿主在途窗口内存在需要新上游源的帧时，可隐藏该源帧解码；对引擎本身串行时间无帮助 | 合成 1:1 模式 prefetch=2：12.53→10.17ms/帧（隐藏约 2.4ms）；真实 vvfg multi=2 prefetch=2/3/4/6 下无收益（16.59 vs 16.68、10.64 vs 11.06 等） | 旧 700ms 问题是 5 lane×1.4GB，现已单 lane（~1.4GB）不再复现，但 core 会同时持有多在途输出帧，增加缓存/显存占用；`arInitial` 并发要求 FilterData 只读安全；24 路并发时多线程可能阻塞在 session 锁上；gate 增加复杂度 | **不切换，保持 `fmUnordered`**；如未来再评估，必须加 in-flight gate 并测 GPU-in 显存与 4K 场景 |

## 建议

1. **保持 `fmUnordered` 和现有同步 `generate` 路径**，不引入插件内 prefetch/预计算。当前 1080p multi=2 CPU 路径实测生成帧约 6ms，远低于 16.7ms/输出帧预算；VS 核心也没有可用的自动预取机制。
2. **如需改善浅队列下的上游延迟，先调宿主并发**：
   - CPU 路径 `mpv` 默认 `concurrent-frames=auto` → `av_cpu_count()`（本机 24），已经足够深；
   - GPU-in 路径在 `auto` 时被 `vf_vapoursynth.c:1453-1454` 固定为 2；实验显示 prefetch 2→3 在上游 10ms 延迟下可把平均输出间隔从 8.58ms 降到 5.49ms。可尝试显式 `concurrent-frames=3`，但必须同时监控解码器池（约 6 张 Vulkan 帧）与 GPU 驻留显存帧数；若出现 `decoder frame not ready` 或显存上涨/分页，回退到 2。
3. **不要在未做真实播放测量前改滤镜模式或加 lookahead**：`fmParallelRequests` 临时构建无收益，方案 B 会增加当前帧等待与源帧驻留；方案 A 复杂度最高。若后续 4K/高 multi 使引擎耗时接近预算，再针对 pair 边界做最小原型（只对 `count==1` 的 multi=2 路径做跨 pair 双缓冲 + 源帧 1 帧 lookahead），并用 `perf_ab` 风格限帧脚本 + 真实窗口验证。
4. **验证边界**：本次实验用合成 `pfx.delay` 模拟上游解码，未在真实 mpv 窗口/真实 GPU-in 路径上测；`fmParallelRequests` 变体仅用于 `work/` 下临时构建，未改生产源码与 `bin/`。结论中「mpv 默认已经预取」基于 `vf_vapoursynth.c` 源码与宿主并发脚本复现。
