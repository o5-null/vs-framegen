# vsfg FilterMode / 请求模式 / 缓存策略审查与 nsys 瓶颈检查（2026-12-17）

对照 material：三份设计建议文本（FilterMode 选择原则、上传下载/异步流水线、瓶颈优先级）。
检查对象：`vs-fg\src`（工作树，含未提交性能改动；`vs-fg\bin` 12-16 15:40 构建）。
工具：Nsight Systems 2025.6.3（`nsys profile --trace=cuda,dx12`；wddm/vulkan 需管理员权限未启用；机器无 nvprof）。测试命令：

- `perf_ab.py vdlssg gpu 8 vs-fg\bin --w 3840 --h 2160 --clip testmedia_2160p_vp9.mkv --start 10 --multi 6 --scene 0 --duplicate 0` → 3.98 ms/帧 mean，3.72 median，251 fps（passthru 4.35 ms）。
- `perf_ab.py vvfg gpu 8` 同参数 → 7.39 ms mean，7.14 median，135 fps；5 帧时 5.76 ms/帧（预热占比高）；passthru 2.61–5.23 ms（**即 GPUDownload 输出下载成本**）。
- nsys 报告：`nsys_vdlssg_4k`、`nsys_vvfg_4k`（临时目录，5 源帧×6=30 输出帧，4K6x）。

## 1. FilterMode 与请求模式现状

| 滤镜 | FilterMode | deps / 请求模式 | 依据 |
|---|---|---|---|
| FrameGen（GPU 驻留 `FG_RESIDENT_NS::getFrame`，vvfg/vdlssg 共用） | `fmUnordered` | `{src, rpGeneral}`, `{mv, rpGeneral}` | `fg_create.cpp:865-873`（注释）、`fg_create.cpp:886-887` |
| FrameGen（CPU 路径 `getFrame`） | `fmUnordered` | 同上 | `fg_create.cpp:896` |
| vsgpucopy Copy/ToRgb/FromRgb/Interp | `fmParallel` | `rpStrictSpatial` | `vsgpu_pilot.cpp:1307-1322` |
| vsgpucopy Scene/Cadence | `fmUnordered` | `rpGeneral` | 同上 |

- 缓存策略：源码没有显式 `cmForceDisable`/`cm...` 选项，由核心按 `VSFilterMode` 自动管理（cmAuto）。文本建议的“让核心按请求模式自动管理”已经在做。
- `fmUnordered` 的原因（`fg_create.cpp:868-872` 注释）：`fmParallelRequests` 让核心同时保活多个 in-flight 输出帧；10 GB 卡上 5 lane（每 lane ~1.4 GB）已占满显存，in-flight 保活触发 WDDM paging，9 ms 的插帧变 ~700 ms/帧。改成 `fmUnordered` 保证一次一个请求。**对照文本建议**：文本推荐 `fmParallel/fmParallelRequests` 来自吞吐视角，未计入 VapourSynth 对 in-flight 输出帧的保活成本；在 10 GB 显存下回退 `fmUnordered` 是必要取舍，代价是放弃多帧并发（这正是文本所说“primary 方向”与显存约束的冲突点）。除非显存预算增加（更大显存或减少 lane 显存），否则维持 `fmUnordered` 合理。
- 请求模式 `rpGeneral` 合理：一帧需要 `srcA`、`srcA+1`（cadence 时 ±3 窗口）、可选 `mvNode`，且按需通过 `getFrameFilter` 拉取，非 rpStrictSpatial。
- **设计问题（vsgpu_pilot）**：
  1. `Interp` 声明 `fmParallel + rpStrictSpatial`，但 `getFrameInterp`（`vsgpu_pilot.cpp:725-797`）在 arInitial 请求 `n/2` 与 `n%2==1 ? n/2+1`，并非“只请求帧 n”；`rpStrictSpatial` 语义不成立，应为 `rpGeneral`。
  2. `getFrameInterp` 全程 `std::lock_guard<std::mutex> guard(d->lock)`（`:750`），`fmParallel` 的并发收益被互斥抵消（多个线程只是排队）；内部还调用阻塞版 `generateDevice(1,...)`（`:783`）与 `toSessionSlot` 的 `streamSynchronize`（`:612`）。这个辅助滤镜实际是串行滤镜，更像 `fmUnordered` + `rpGeneral` 或直接复用 vfg resident 路径。属“声明与实现不符”的次级问题，非主路径（主路径是 `vs-fg` FrameGen，不是 pilot 的 6 个帧生成辅助模式）。
  3. 文本建议用 `fmParallel` 时保证零共享可变状态、每线程缓冲区、锁范围极短——`vsgpu_pilot` 的 `d->lock` 是进程级实例锁；如果保留 `fmParallel` 则违背文本原则。

## 2. 请求/缓存策略与文本逐条对照

1. **FilterMode**：当前 fmUnordered（主路径）+ fmParallel（辅助滤镜），不是文本首推的 fmParallel。原因：显存保活导致 WDDM paging（见上）；文本未考虑 VapourSynth 对 in-flight 输出帧的引用保持。
2. **线程安全/锁**：主路径 `vfg_gpu_filter.cpp:200` 有 `stage->lock`、`dlssg_gpu_filter.cpp` 同（单请求串行下锁无竞争）；文本的“每线程缓冲/零共享”在 fmUnordered 下不需要。`vsgpu_pilot` 的 `d->lock` 与 fmParallel 冲突（见上）。
3. **请求模式**：主路径 `rpGeneral` 正确；vsgpu_pilot Interp 的 `rpStrictSpatial` 不准确。
4. **缓存策略**：无 `cmForceDisable`，核心自动管理；未发现问题。
5. **上传下载与 pinned**：
   - `vfg_session.cpp:476` `cuMemAllocHost` 分配 `packed`（2×4K 帧），上传 `cuMemcpyHtoDAsync`（`:703-758`），并用 `packedDone[2]` 事件 double-buffer 防覆盖（`:717`）。符合文本“Pinned Memory + async copy + double buffer”。
   - `vdlssg` GPU 驻留路径无主机↔设备拷贝（数据全在显存，CUDA/NGX 通过 D3D12 共享缓冲交换）。
   - 输出端 `std.GPUDownload` 是 4K 每帧成本大头：perf_ab 的 passthru 帧（只有 GPUDownload）vvfg 约 2.6 ms、vdlssg 约 4.3 ms（含 passthru 核心等待）；vvfg 端到端 5.76–7.39 ms/帧中约 2–3 ms 是输出下载。**这与文本“上传下载耗时占比超过一半”一致，但发生在输出节点 GPUDownload（VS Vulkan 库实现），不在插件内部**。插件内已没有可消除的上传/下载。
6. **同步/传输延迟**：
   - nsys CUDA 同步统计（vdlssg，30 输出帧）：EVENT_SYNCHRONIZE 93 次 total 0.242 ms（max 69.8 µs），CONTEXT_SYNCHRONIZE 1 次 29 µs；**无 STREAM_SYNCHRONIZE / STREAM_WAIT_EVENT 记录**（无 cuStreamSynchronize、无 cuStreamWaitEvent 时长统计）；无 cuMemcpy* 主机拷贝记录。→ vdlssg GPU 驻留路径已消除同步拷贝/整条流排空。
   - vvfg（30 输出帧）：EVENT_SYNCHRONIZE 113 次 0.42 ms，STREAM_WAIT_EVENT 85 次 0.49 ms（max 315 µs），CONTEXT_SYNC 1 次 0.06 ms；`cuEventSynchronize` 19 次 0.30 ms（waitOutDone 实际几乎不等，因为每帧间隔足够长）；`cuMemcpy2DAsync_v2` 60 次 2.41 ms（max 116 µs，源面的 packed 上传/转换，pinned 异步）；`cuMemcpyHtoD_v2` 2 次 1.02 ms（同步 HtoD，一次性/初始化）。
   - 文本所说“关键路径上的同步 cudaMemcpy”在插件内已不存在；旧的 `residentRun endAndWait`（等待 D3D12 队列）在 vdlssg pass1/pass2 仍存在（见文档 `gpu-4k-upload-download-perf-2026-12-16.md`，pass1 0.63 ms / pass2 0.65 ms host 等待）——这是 D3D12 侧 `WaitForSingleObject(fenceEvent, INFINITE)`（`d3d12_ctx.cpp:579 beginSlot`），nsys 的 dx12 trace 记录 `SetEventOnCompletion` 20 次（0 ms）、`ExecuteCommandLists` 41 次 13.1 ms（含首帧 6.9 ms）；CPU 的等待本身不在 D3D12 API 表里（是内核 `WaitForSingleObject`），但由 perf timing 记录其 ~0.6 ms/次。
7. **多引擎**：文本建议“先降传输延迟再考虑多引擎”。当前仍是单引擎串行（`fmUnordered`）；engines 数量不是当前瓶颈：vdlssg 3.98 ms/帧中引擎 D3D12 队列等待 ~1.3 ms（2 次 pass）+ GPU 计算小；vvfg GPU kernel 忙 ~2.2 ms/帧（nsys：608 kernel 忙 65.97 ms / 30 帧，span 198.5 ms → GPU busy 33%），端到端 5.76–7.39 ms → 每帧 3–5 ms 在主机侧（GPUDownload 2.6 ms + 驱动 API + 等待）。
8. **`measureScene` 主机读 GPU 帧（潜在 AV）**：
   - `vfg_gpu_filter.cpp:327-331`：`needsMeasure = !holdOnly && !haveCadence && (sceneThreshold>0 || duplicateThreshold>0)`；`fg_create.cpp:616-627` 默认 `sceneThreshold=0.12`、`duplicateThreshold=0.005`。没有 `_CadenceStart/_CadenceRun`（k7 GPU_CADENCE 未跑/无属性）且未关闭阈值时，会调用 `fg::measureScene(...)`，它用 `vsapi->getReadPtr(a,0)` 直接解引用 `getExportableFrameFilter` 返回的 GPU 帧平面——主机不可读，正是文档记录的 `measurePairHost` AV 访问违例（`docs/vsfg-4k-6x-gpu-resident-2026-12-16.md` §33-40）根因。`fg_create.cpp:718-723` 只在 `resident==2` 打 warning 说 scene/cadence 阈值被忽略，但 `vfg_gpu_filter.cpp` 仍走 `needsMeasure` 分支，逻辑不一致。验证：`perf_ab.py vdlssg gpu 5 --w 1920 --h 816`（未给 `--scene 0 --duplicate 0`，默认阈值）打出了 `source frames carry no _SceneChangePrev/_SceneChangeNext; falling back to the built-in scene detector (scene_threshold)` 并接着运行（未立即崩，因 816p 帧有 host 映射/或 GPU 帧 read 返回映射；4K GPU 帧无映射）。**这是文本之外但审查中发现的真实设计缺陷**：需要把 `needsMeasure` 分支限制为 GPU 可用度量（`measurePair` GPU 回读，曾被 `cuMemcpy2DAsync(measure) failed` 困扰）或 `resident==2` 时强制 `haveCadence`/显式禁用内置检测（`fg_create.cpp:718-723` 的语义要贯彻到 filter getFrame）。
   - **vdlssg 也调用了 `fg::measureScene`？** `dlssg_gpu.cpp:36/598` 有 `measureScene` 引用（`dlssg_gpu.cpp:598` 是 `measurePair` 注释），主路径 `dlssg_gpu_filter.cpp` 需要看是否同样调用；目前 NSYS 运行 `vdlssg gpu` 用的是 `--scene 0 --duplicate 0`，绕过了该分支；因此 nsys 未覆盖此分支。
9. **`cuExternalMemoryGetMappedBuffer` 成本**：nsys 中 vdlssg `cuExternalMemoryGetMappedBuffer` 31 次 5.63 ms（avg 182 µs，max 547 µs）+ `cuImportExternalMemory` 31 次 0.54 ms + `cuCtxSetCurrent` 231 次 2.22 ms；vvfg 26 次 5.17 ms（avg 199 µs，max 920 µs）+ `cuMemAllocHost_v2` 9.3 ms（一次性）+ `cuMemAlloc_v2` 7 ms（一次性）。即每帧一次外部内存映射/导入约 0.18–0.20 ms 驱动开销（vdlssg 每帧 import 输出/源帧平面），这是可优化项（缓存 VS 输出帧的 import 或复用 VS 池块）。文本没提这点，但它是 GPU 驻留路径主机侧第二大项（在 GPUDownload 之后）。
10. **`vsgpu_pilot` / `vfg_gpu.cpp` 的 `deferRelease`/事件化**：与文本“用 GPU 侧事件/栅栏做跨帧同步，CPU 只提交”一致；实测同步 API 总时长不到 1 ms/30 帧（除 context sync 一次）。

## 3. nsys 瓶颈结论（4K 6x，30 输出帧）

- **vdlssg GPU 驻留**：3.98 ms/帧（251 fps）。CUDA kernel 只有 yuv_to_rgb10 40 次 4.95 ms（124 µs 每次）+ rgb10_to_yuv 20 次 2.06 ms（103 µs）——GPU 计算总 7.0 ms/30 帧 ≈ 0.23 ms/帧。GPU 忙比例极低，时间主要花在（a）CPU/驱动 API（`cuExternalMemoryGetMappedBuffer` 5.6 ms、`cuCtxSetCurrent` 2.2 ms、`cuLaunchKernel` 2.8 ms 合计约 10.6 ms/30 帧 ≈ 0.35 ms/帧），（b）D3D12 `ExecuteCommandLists` 41 次 13.1 ms（含首帧 6.9 ms），（c）两次 `residentRun` 的 CPU 阻塞等待 D3D12 队列（perf timing ~0.6 ms×2），（d）GPUDownload 输出下载（passthru 4.35 ms/帧）。
- **vvfg GPU 驻留**：GPU kernel 忙 65.97 ms / 30 帧 ≈ 2.2 ms/帧（model_medium_attn2 10.2 ms、conv_out2 9.4 ms、depth_to_space2 9.0 ms、downscale 5.5 ms、warp_coarse 5.5 ms 等，608 kernel）。GPU busy 33%，每帧主机侧 ~3–5 ms（GPUDownload ~2.6 ms、`cuExternalMemoryGetMappedBuffer` 0.17 ms/帧、`cuMemcpy2DAsync` 0.08 ms/帧、`cuLaunchKernel` 0.27 ms/帧、`cuCtxSetCurrent` 0.07 ms/帧、event sync 0.01 ms/帧）。vvfg 的瓶颈是 **GPU 模型计算（2.2 ms/帧）与主机/驱动开销 + GPUDownload 叠加**，不是同步等待（`cuEventSynchronize` 只在 waitOutDone 19 次 0.30 ms 总）。
- 文本“同步与传输耗时远超计算（<1ms 引擎）”在 **vdlssg** 上基本成立（引擎 GPU 计算小，主机/D3D12 等待/下载是大头）；在 **vvfg** 上引擎 GPU 计算 2.2 ms/帧不再是 <1 ms，且 GPUDownload 2.6 ms 是固定大头。
- “先消除 CPU 端同步阻塞 → pinned memory → 双缓冲 → 才考虑多引擎”：前两步（pinned、事件化、异步 HtoD、双缓冲）已实现；剩余同步阻塞点是 vdlssg 的 D3D12 `residentRun` 两次 `endAndWait`（`beginSlot` WaitForSingleObject INFINITE）——可改为 D3D12 事件 + CPU 不阻塞（但 pass1→pass2 之间有数据依赖，需 ring 化才能隐藏）；以及每帧的 `cuExternalMemoryGetMappedBuffer`（import 输出帧缓存）与 GPUDownload（VS 库层）。

## 4. 需要修复/关注项（按优先级）

1. `vfg_gpu_filter.cpp:327-331` 在 `resident==2` 且无 cadence 属性时调用 `fg::measureScene` 主机读 GPU 导出帧 → AV 访问违例（文档已记，代码仍未修）；应在 resident GPU 路径禁用或改为 `measurePair`（GPU 回读结构体）并验证 `cuMemcpy2DAsync(measure)` 失败根因。`fg_create.cpp:718-723` 的 warning 已声称 scene 阈值被忽略，与 `needsMeasure` 分支矛盾。
2. `vsgpu_pilot.cpp` 的 `Interp`：FilterMode 标 `fmParallel`，但有全实例 `d->lock` 串行化 + `rpStrictSpatial` 与 `n/2, n/2+1` 请求不符；要么改 `fmUnordered`+`rpGeneral`，要么按文本去锁+每线程状态。
3. 驱动 API 开销：`cuExternalMemoryGetMappedBuffer`/`cuImportExternalMemory` 每帧 1 次（~0.2 ms/帧）；若输出帧 import 缓存可复用（VS 帧池），可省。
4. GPUDownload 输出 4K 下载 ~2.6 ms/帧（passthru vvfg 实测；vdlssg 4.35 ms/帧 passthru 含 D3D12 passthru 等待）—— 与文本“下载占过半”一致，是插件之外（VS 标准库 GPUDownload）的固定成本；可考虑输出保持 GPU 帧交给 mpv/Vulkan VO（若下游支持）。
5. vdlssg `residentRun` 的两次 `endAndWait`（D3D12 队列等待 ~0.6 ms/次）仍为串行主机阻塞；需 ring/双队列才能与下一 pass 重叠（或把 pass1 的结果等待改为 fence 事件而不阻塞 CPU）。已在 docs `gpu-4k-upload-download-perf-2026-12-16.md` 提过。
6. `vvfg` 的 `cuMemcpy2DAsync_v2` 60 次 2.41 ms 与 `waitOutDone`（cuEventSynchronize 19 次 0.30 ms）不是主瓶颈；vvfg 主要瓶颈是 GPU 模型 kernel（2.2 ms/帧）与 GPUDownload。
7. `fg_create.cpp:868-872` 回退 fmParallelRequests 的结论仍有效（显存保活导致 WDDM paging），除非显存预算变化。

## 5. 环境/限制
- nsys `wddm` 和 `vulkan` trace 需要管理员权限（未获）；因此 GPU 时间线只含 CUDA/GPU kernel、D3D12 API/ExecuteCommandLists，没有 WDDM 队列/分页和 Vulkan 的 GPUDownload 时间线（GPUDownload 成本由 perf_ab passthru 反推）。
- 未使用 ncu（需 replay CUDA kernel，D3D12/NGX 互操作环境下风险高）；nsys 已足够判断瓶颈。
- 本报告仅记录审查与 nsys 数据，无代码修改。
