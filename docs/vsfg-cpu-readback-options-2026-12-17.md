# vvfg CPU 路径 4K 5× 生成帧回读评估（2026-12-17）

范围：针对 `docs/vsfg-cpu-4k5x-nsys-bottleneck-2026-12-17.md` 中定位的生成帧回读开销，给出可行改法与取舍。
本文件只是评估，未改任何源码。

## 结论先看

- **推荐先做 A：回读拷贝与下一帧推理重叠（独立 copy stream + 对首把所有 run 排完）**。
  不改数据格式、不改输出像素语义、不碰 SDK，只在 `vfg_session.cpp` 内就能把 GPU 侧串行的
  `run → DtoH → run → DtoH` 变成 `run 连续执行、DtoH 在 copy stream 与下一 run 重叠`。
  现瓶颈中每帧 GPU 串行项 = run ~2.93 ms + DtoH 1.411 ms + SDK 内部 copy ~0.37 ms；
  若 4 帧的 DtoH/内部拷贝基本藏进推理，理论可省约 5–7 ms/对（30.5 → 约 22–24 ms/对，即 ~208–227 输出 fps），
  之后主机 unpack 会成为新的关键路径（4×2.2–2.6 ≈ 9–10 ms/对）。
- **B（缩回读体积）价值第二**：当前回读 33.18 MB RGBA（4 B/px）已接近 PCIe 带宽上限（1.411 ms ≈ 23.5 GB/s）。
  若 GPU 侧先转成 8-bit 4:2:0 planar YUV 再回读（12.44 MB，约 0.53 ms），同时省掉主机 2.2–2.6 ms/帧的
  RGB→YUV unpack，一举削掉回读与 host unpack 两个大头。但现有 GPU `rgba_to_yuv` 的色度取子采样块左上像素，
  与 CPU `YuvRowWriter` 的 2×2 平均不一致；需要扩核并做逐像素校验，改动比 A 大（含 cubin/构建）。
- **C（GPU 驻留路径）是架构级根治**：`vvfg` 已有 `resident=1/2` 的 Vulkan↔CUDA 互操作路径（`vfg_gpu.cpp`、
  `yuv_kernels.cu`），生成帧留在 GPU、用 `rgba_to_yuv` 核直接写回导出的 VS 帧平面，根本不发生 PCIe 回读。
  但它要求 GPU 帧（R82 + Vulkan + 宿主愿意保留 GPU 帧），是链路切换而非 CPU 路径修复；且旧测 4K6× GPU 驻留
  ~167 fps 低于 CPU 路径，瓶颈转移到了 fence/导入导出，需要按 4K5× 重测才能判断收益。
- **D（小项）**：`lanes>1` 只是让多个上下文并发推理、吃更多显存，不消除回读；SDK 内部的 3 次/推理
  `cuMemcpy2DAsync` + DtoA/AtoD（~0.37 ms）不是本仓库调用，CPU 路径内改不掉。

## 代码事实（行号为当前工作区）

- `vs-fg/src/vfg_session.cpp:936-963` `issue()`：`nvf.run` → `cuMemcpyDtoHAsync(l.batchHost[index], l.dst[index], frameBytes, l.stream)`
  → `eventRecord(l.done[index], l.stream)`。run 与回读同一条 `l.stream`，`done` 在回读之后才 record。
- `vs-fg/src/vfg_session.cpp:1092-1124` `tweenLane0()`：对首 `bindPair()` + `issue(0)`；每次 serve 先
  `eventSynchronize(done[index-1])`（等的是 **run+DtoH 都完成**），再 `issue(next)`，最后 `unpack()`。
  因此在飞 run 同时只有 1 个；下一 run 必须等上一帧 DtoH 完才入队，DtoH 无法与下一 run 重叠。
- `vs-fg/src/vfg_session.cpp:311-312` 已有 `dst[8]`、`done[8]`；`:909-931` `reserveHost()` 已有每 in-between
  一个 pinned `batchHost[i]`（count × frameBytes）。**做 A 不需要新增显存/主机缓冲**，只需新增
  一个 copy stream 与每槽 `runDone[8]` 事件。
- `vs-fg/src/vfg_session.cpp:512-513,528`：lane 的 stream 在 `createLane()` 创建，effect 用
  `setStream("CudaStream", l.stream)` 绑定。同 context 可另建 copy stream。
- `vs-fg/src/vfg_session.cpp:757-787` `tweenDevice()`：对同一 effect 在循环里连续
  `setImage("DstImage0")` + `setU32("FrameIndex")` + `nvf.run()` + `eventRecord(outDone[i], l.stream)`，
  **不等待前一次 run 完成**。说明同一 effect 上多 run 排队（每帧独立 dst 槽）是 SDK 现有用法；
  CPU 路径只是在每个 run 后面多挂了同流 DtoH 和“等 run 完成再 setImage 下一帧”的串行约束。
- 输出格式：`vs-fg/src/vfg_session.cpp:65,575-591` 只用 `kVfgRgba`（RGBA8）或 `kVfgRgb10a2`（4 B/px），
  `imgDst[8]` 为 interleaved CUDA 图；未发现 NVVFX 直接 YUV 输出的用法（SDK 是否支持需单独验证，B 不依赖它）。
- `vs-fg/src/vfg_session.cpp:1163-1203` `unpack()`：主机端 `unpackRow` + `YuvRowWriter`；8-bit 4:2:0 SDR 的
  `YuvRowWriter::writeBlock8Bit420Avx2`（`vs-fg/src/yuv.h:301-372`）取**2×2 块平均**作色度。
- `vs-fg/src/yuv_kernels.cu:145-177` `rgba_to_yuv`：GPU 核，色度取 `subX×subY` 块左上角像素，
  且按 `eightBit` 处理；与主机 AVX2 的 2×2 平均不逐像素一致（B 若复用必须改核并校验）。
- `vs-fg/src/vfg_gpu.cpp:743`、`vs-fg/src/vfg_gpu_stage.h` 及 `vs-fg/docs/vvfg-gpu-resident.md`：
  GPU 驻留路径用 `rgba_to_yuv` 核从 session 输出面直接写 GPU YUV 平面，不经 DtoH。
- 量化：干净 4K2160p 5× 稳定 30.52 ms/对（163.8 fps）；nsys 单流 GPU busy 63.1%；每 inference
  compute 2.925 ms、DtoH 1.411 ms（33,177,600 B）、DtoA/AtoD 0.37 ms；主机 unpack 2.2–2.6 ms/帧；
  对首 bind/upload 3.2–3.8 ms；对尾 GPU 空闲 gap 8.86 ms。

## A. 独立 copy stream + 对首排队（推荐）

改法（仅 `vfg_session.cpp`）：

1. `Lane` 增加 `CUstream copyStream` 与 `CUevent runDone[8]`；`createLane()` 在同 context 建 copy stream
   和事件，`~Impl()` 销毁。
2. `issue()` 拆两步：
   - 推理流：`setImage(DstImage0)` + `setU32(FrameIndex)` + `nvf.run`（`l.stream`）
     → `eventRecord(runDone[i], l.stream)`；
   - 回读流：`streamWaitEvent(copyStream, runDone[i], 0)` →
     `memcpyDtoHAsync(batchHost[i], dst[i], frameBytes, copyStream)` →
     `eventRecord(done[i], copyStream)`。
3. 对首 `bindPair()` 后一次把 `count` 个 in-between 全部 `issue(i)` 入队（与 `tweenDevice` 的提交方式一致），
   serve 只剩 `eventSynchronize(done[index-1])` + `unpack(batchHost[index-1])`（顺序/乱序请求都不再依赖逐帧 issue）。
4. 复用保护：对首重绑/复用 `dst[]`、`batchHost[]`、`src[]` 之前，等上一对最后一个 `done`（或 last runDone
   若只重绑源面）；`newStream()`/错误路径同步并清空在飞事件；保持 `tweenDevice` 原语义不变。

预期：

- GPU 时间线由 `run0+D2H0 → run1+D2H1 → …`（每帧约 4.7 ms）变为 compute 流连续 `run0..run3`
  （4×2.93≈11.7 ms）与 copy 流 `D2H0..D2H3`（4×1.78≈7.1 ms）重叠；GPU 侧关键的 run+copies 从约
  18.8 ms 降到约 12–13 ms/对（首帧 copy 与尾帧 copy 仍暴露一部分）。
- 墙钟乐观 30.5 → 约 22–24 ms/对（~208–227 fps）；若主机 unpack+对首准备（约 13 ms+）成为主关键路径，
  可能停在 23–25 ms；必须实测。
- 风险：① 同一 effect 连排多 run 在 CPU 批处理路径尚未用过（`tweenDevice` 已同型），需验证与逐帧串行结果
  逐像素一致；② 多事件/多流在异常、reset、seek、不完整对时的清理；③ 如果 SDK 内部有单实例 staging 被
  run/D2H 并发访问，需实测排除（可先 30 分钟判别探针或 `VFG_BATCH` 开关 A/B）；④ 显存/主机内存零增量。

## B. GPU 侧 RGBA→YUV，缩回读并去主机 unpack

- 现回读 4 B/px；若改成 8-bit 4:2:0 planar：Y 8.29 MB + U/V 各 2.07 MB = 12.44 MB，
  DtoH 理论 0.53 ms（按 23.5 GB/s），主机 unpack 只剩三次平面 memcpy（~0.1–0.2 ms/帧，或直接写入 VS 平面），
  省掉 2.2–2.6 ms/帧 CPU 计算。
- 代价：在 `l.stream` 上先跑一个 `rgba_to_yuv` 核（现有核需改成与 `writeBlock8Bit420Avx2` 相同的
  2×2 平均/色度 siting 与 bit-exact 取整）；只对 8-bit 4:2:0 SDR 常用路径启用，其他格式（10 bit、444/422、
  HDR、RGBS float）保留现路径；需改 kernel 与重新生成 cubin，验证像素最大差与性能新增核开销。
- 组合 A+B 时 GPU 多出转换核 ~0.3–0.7 ms/帧（估算），但 D2H 只 0.53 ms 完全被下一 run 藏掉，
  主机侧几乎无计算 → 墙钟理论上限受 GPU `run+convert`（约 3.5–3.8 ms/帧 ×4 ≈ 14–15 ms/对）限制。
- 风险：像素语义变化（色度平均实现）、10-bit/HDR 回退分支、构建产物变多、验证面比 A 大。

## C. 切 GPU 驻留链路（彻底不回读）

- 已有实现：`vvfg` 的 `resident=1/2`，源帧/输出帧是 VS GPU 帧（Vulkan 导出 NT handle 给 CUDA，输出面
  `rgba_to_yuv` 写回导出的 GPU 平面），见 `vs-fg/docs/vvfg-gpu-resident.md`、`vfg_gpu.cpp`。
- 优点：完全没有 `cuMemcpyDtoHAsync`（不占 PCIe，不占主机 unpack）；GPU 驻留下 4K 输出链路是 GPU→GPU。
- 代价/限制：前提是宿主与脚本能提供 GPU 帧（mpv `vo=gpu-next` + Vulkan 链、VS R82 API4.3），普通 CPU 输出
  场景不适用；旧测 4K6× GPU 驻留吞吐约 167.6 fps（低于当时 CPU 路径），瓶颈在 D3D12/CUDA fence 同步、
  输出帧 import/free（~0.9 ms/输出帧）与 GPU 内存记账；`multi=5` 与 4K 表现需要按当前代码重测。
- 若用户的真实播放/渲染管线能全程 GPU 驻留，这是长期正确方向；若最终产物仍需 CPU 帧，则回读不可消除，
  只能走 A+B。

## 建议顺序与验证

1. **先做 A**（默认行为不依赖用户改参数，可加环境变量开关 `VFG_READBACK_OVERLAP=0` 保留回退）。
   验证：MSVC 构建 `vvfg.dll` → 4K2160p 真素材 `perf_ab.py vvfg cpu 64 ... --multi 5` 干净测 62 对墙钟；
   `perf-dump` 与旧路径逐帧 bit-exact 对比；nsys 复查 DtoH 与 compute 的时间重叠、GPU busy 与对墙钟；
   `VFG_TIMING=1` 看 serve wait/unpack 变化；不跑超长任务。
2. **再评估 B**（若 A 后主机 unpack 确为瓶颈且 8-bit 4:2:0 是主要交付格式）：先验证核改与像素一致性，
   单文件 bench 再接入。
3. **C 单独评估**：仅在需要 GPU 帧交付/播放链时做 4K5× GPU 驻留对照测（不与 A 混在一起改）。

## 关键取舍一句话

A 的收益/风险比最好（不改像素、不改格式、不改显存）；B 收益更高但会把颜色转换语义搬上 GPU 并扩大验证面；
C 是换链路根治而非 CPU 路径优化。

## 方案 A 实施与验证（2026-12-17 深夜）

已按 A 修改 `E:/code/dlssg-vfi/vs-fg/src/vfg_session.cpp`（仅此一个源文件；工作区原有其他未提交改动未动）：

- `Lane` 新增 `CUstream copyStream` 与 `CUevent runDone[8]`；`createLane()` 在 lane 的 CUDA context 内创建 copy
  stream 和 8 个 `runDone` 事件；`~Impl()` 先同步 `l.stream` 和 `l.copyStream`，再销毁 effect、全部事件与两条流
  （`done`/`runDone`/`outDone`/`outRead`），最后释放内存。
- `issue()`：在 `l.stream` 上 `setImage(DstImage0)+setU32(FrameIndex)+nvf.run` 后 `eventRecord(runDone[i], l.stream)`；
  `l.copyStream` 先 `streamWaitEvent(runDone[i])`，再 `memcpyDtoHAsync(batchHost[i], dst[i], frameBytes, l.copyStream)`，
  最后 `eventRecord(done[i], l.copyStream)`。`serve()` 仍只等 `done[i]`，完成点语义不变。
- `tweenLane0()` 与 `tweenMulti()` 在一个新对开始时先 `drainLane()`（等上一对两条流排空），再 reserve/bind，
  然后一次把本 lane 的全部 in-between（`0..count-1`，多 lane 按 `k % L` 分配）`issue()` 入队；`serve()`
  只等 `done[slot]` 后 `unpack()`，不再逐帧 `issue(next)`（`issue=%6.2f` 日志保留但显示 0.00）。多 lane
  新对绑定循环对已经绑定并排队过的 lane 用 `batchPair/pairCount` 跳过。
- `resetLaneCaches()`（seek/newStream）先同步两流再清状态；`tweenDevice()` 入口先同步 `copyStream`，避免
  CPU 批量拷贝残留的 D2H 与设备路径共用 `src/dst` 时冲突；`download()`/direct path（`VFG_BATCH=0`/count=1）
  在原流上不变，直接路径新对绑定前也调用 `drainLane()`。
- 未新增显存或 pinned 主机内存；未改格式、引擎包、脚本参数或部署到 `dev/mpv`。

### 编译

使用 `vs-fg/src/build.bat` 中 vvfg profile 的同参数 MSVC 命令单独编译（R82 include、CUDA include、`/DFG_PLUGIN_VVFG /DFG_RESIDENT_BUILD`）：
`vvfg.dll` 303,616 B，2026-12-17 23:24:54，CL 退出码 0（无 warning/error 输出）。

### 一致性（bit-exact）

用工作区改动前的内容重建了旧基线源码（临时目录 `_scratch/vfg-cpu-4k5x-20261217/baseline/vfg_session.cpp`，
因为根仓库工作区在本次改动前已有大量未提交修改，不能直接取 git HEAD），编出 `vvfg_old.dll` 301,568 B。
在真 4K 素材 `测试数据/media/src/2160p_vp9_yuv420p_8bit_sdr_797s_src_【星穹铁道】4.7版本此刻将群星付之一笑4K过场.mkv`
（经硬链接 `_scratch/vfg-cpu-4k5x-20261217/nsys2160/clip2160p.mkv`，3840×2160，VP9，60fps），
`vk-interop/test/perf_ab.py vvfg cpu 64 <plugin-dir> --w 3840 --h 2160 --clip ... --start 10 --multi 5 --hash 1`
（R82 Python `C:/msys64/clang64/bin/python.exe`）各跑 64 源帧（320 输出帧，248 生成帧 + 62 透传 + 10 预热帧）：

- 新/旧输出 310 个测量帧的 SHA-256（`perf-overlap-new.json` 与 `perf-overlap-oldfull.json` 内 `hashes`）**全部一致**，
  证明整对排队 + 独立 copyStream 未改变任何输出像素。

### 性能（2026-12-17 23:29–23:32 的同一轮 A/B）

测试期间机器 GPU 有并发负载（`Endfield` 游戏与 `MobaRTE` 解码、Wallpaper Engine/Chrome 等；nvidia-smi
利用率 38–45%、显存约 8 GB/10 GB），因此绝对值偏高，但新旧在同一环境背靠背对比：

- 稳定 60 对均值（排除 idx41 切镜快速对与 idx61 尾对）：旧 **42.55 ms/对（117.5 输出 fps）** →
  新 **35.99 ms/对（138.9 输出 fps）**，**-6.56 ms/对（-15.4%），输出吞吐 +18.2%**；对中位数 41.99 → 36.09 ms。
- 62 对全量均值 41.62 → 35.24 ms（旧 idx41=19.42/idx61=8.27 ms，新 idx41=20.20/idx61=5.37 ms）。
- 节省量约 6.5 ms/对，与 4 帧 × 1.41 ms 的 **DtoH 33.18 MB/帧**被 4 次 compute 隐藏的预期一致
  （原干净基线 30.52 ms/对，预计 GPU 空闲时新路径约 24 ms/对、约 208 输出 fps，需在 GPU 空闲时复测确认）。
- 复测命令：`C:/msys64/clang64/bin/python.exe vk-interop/test/perf_ab.py vvfg cpu 64 E:/code/dlssg-vfi/vs-fg/bin --w 3840 --h 2160 --clip E:/code/dlssg-vfi/_scratch/vfg-cpu-4k5x-20261217/nsys2160/clip2160p.mkv --start 10 --multi 5 --hash 1 --json <out.json> --dump <dump.json>`
  （GPU 空闲时跑一次即可得到干净绝对值与 nsys 复测）。
- 测试产物：`_scratch/vfg-cpu-4k5x-20261217/perf-overlap-new.json`、`perf-overlap-oldfull.json` 及对应
  `*-dump.json`/`.stdout`；`oldfull/`、`oldbin/` 与 `vs-fg/bin/vvfg_old.dll` 仅是临时基线验证产物，
  不属于交付物（清理后保留上面两个 JSON）。
- 后续动作：不改部署；用户可在 GPU 空闲时复测；如继续做 B/C 再单独立项。
