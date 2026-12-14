# 驻留滤镜 tween 提交事件化（方案 B）— 2026-12-14

接 `docs/vsfg-two-pairs-in-flight-2026-12-14.md`：那份设计先判定「两对在飞」需要第二套引擎提交，停在设计层面；本次改做其中**不依赖第二 effect** 的部分——把 `tweenDevice` 末尾"整条 lane 流排空"换成 per-run 完成事件，让本帧的其余主机工作（导入、导出、measure、下一帧的 tween 提交）与上一轮的 run 重叠。

## 等待点结论（改前）

驻留路径每输出帧的主机等待：

| 位置 | 为了什么等 | 处理 |
|---|---|---|
| `vfg_gpu_filter.cpp:433-437`（`importFrame` 的 `waitGPUFrame`） | 跨 API 写入对主机可见；主机随后读 luma 做 measure，导入映射立即使用 | **保留**（不可推迟） |
| `vfg_gpu_filter.cpp:385`（`sync(*stage)`） | 源转换（`stage.stream`）与 run（session 流）跨流，源必须先写完 | **保留**，但这是下一次改造的主点（换成"源就绪事件"，run 流等它） |
| `fromDstSlot` → `finishImports` → `cuStreamSynchronize` | 释放 import 映射前必须无在飞访问 | **已推迟**（第三项，事件化回收） |
| `tweenDevice` 末尾整条 `cuStreamSynchronize(l.stream)` | 下一次重绑前要保证 `SrcImage0/1` 不再被读、`shared[0/1]` 不被写、`dst[]` 可复用 | **本次改掉**：per-run 事件 + 读前等待 + 下一轮入口才主机等 |
| `destroyStage` 的排空 | 析构 | 保留 |
| session 自身 `generateDevice` 末尾排空 | CPU/pilot 调用者的阻塞契约 | 保留为阻塞版本 |

`vfg_session.cpp` 末尾那条排空同时兜着六件事（`dst` 可读性、`SrcImage0/1` 重绑、`shared` 改写、`dst` 复用、记账复位、析构顺序），见设计文档；所以不能直接删等，只能把"等"挪到需要它的地方。

## 改动

`vs-fg/src/vfg_session.cpp` / `vfg_session.h`：

- `CudaApi` 增加 `streamWaitEvent`。
- `Lane` 增加 `outDone[8] / outRead[8] / outDoneKnown[8] / outReadKnown[8] / outCount`。**不复用 CPU batch 的 `done[]`**：`done[i]` 在 `issue()` 里是 D2H 之后才 record（`isDone` 语义 = 结果可读），而 tween 的事件在 run 之后立刻 record（语义 = run 完成），混用会破坏非驻留路径的 `isDone`。
- `tweenDevice(count, wait, error)`：
  - 入口 `waitOutDone()`：主机等上一轮最后一个 `outDone`，打 `[vvfg] device prev wait %.2f ms`（`VFG_TIMING` 下）；
  - 每 run：`cuStreamWaitEvent(l.stream, l.outRead[i])` → `setImage(DstImage0)`/`FrameIndex`/`run` → `cuEventRecord(l.outDone[i])`；
  - `wait` 为真时等本轮最后一笔（旧契约）。
- 新增 `generateDeviceAsync(count, error)`（提交即返回）、`deviceDstEvent(slot)`、`markDstRead(slot, stream)`、`waitDeviceRuns(stream)`。
- `generateDevice` 保留，内部 `generateDeviceAsync` + 主机等本轮 —— 非驻留/pilot 行为不变。

`vs-fg/src/vfg_gpu.cpp`：

- 本地 `CuEvents` 增加 `cuStreamWaitEvent`；
- `fromDstSlot` 读 `dst[slot]` 前 `cuStreamWaitEvent(stage.stream, deviceDstEvent(slot), 0)`；内核后 `markDstRead(slot, stage.stream)`；
- `toSourceSlot` 写 `shared[slot]` 前 `waitDeviceRuns(stage.stream)`（`srcSlots` 缓存命中时该轮已在上一次 `fromDstSlot` 里等过）。

`vs-fg/src/vfg_gpu_filter.cpp`：两处 `generateDevice(` → `generateDeviceAsync(`（`:389`、`:397`）。

显存增量 0（事件对象 2×8 个，主机侧）。帧内无新增主机等待：新加的等待全部由事件替换原有排空。

## 三个坑

1. `Lane` 是 `VfgSession::Impl` 的嵌套类型，session 成员函数里必须写 `Impl::Lane&`。
2. `stage.cu`（`vsgpu::Cu`）不带 `streamWaitEvent`，要用 `vfg_gpu.cpp` 本地的 `cuEvents(stage.cu.lib)` 表。
3. `cuStreamWaitEvent(stream, event, unsigned flags)` 是**三个参数**；漏掉 flags 拿到寄存器垃圾会返回 `CUDA_ERROR_INVALID_VALUE`，表现为每帧 `an output slot's reader could not be waited for`、滤镜被禁用。并且本机驱动对"从未 record 过的事件"等待也报错，所以用 `outDoneKnown/outReadKnown` 自记。

## 验证

- 编译：`.scratch\perf\scene\build_vvfg.bat`，退出码 0，无 warning；产物 `.scratch\perf\build\vvfg.dll`（md5 `59B7C2115CB991EA24A0CF7311AEEB29`），只投 `.scratch\perf\pkg040\vs-plugins\vvfg.dll`。
- 像素：同一 vpy 60 帧，A（`vvfg.dll.bak-before-drain`，`40289A808BFC08B9ACFF477E2221DAB0`）/B 各 `--ovc=ffv1` + `ffmpeg -f framemd5` → **A=B=`8D888AF8C9473F8C705C5A7C2B925AE7`**，`filterDisabled=False`。
- 稳定性：`_perf_vfg_m5_r1.vpy`（4K、Multi=5、Resident=1）240 帧 ×4，全部到达 `finished playback`，`filterErrors=0`，无 ILLEGAL_ADDRESS/TDR。m8 压测跳过：显存仅剩 522 MiB（GPU 被用户游戏占用）。
- 计时（GPU util 98–99%，用户游戏在跑，只做交替相对比较；vo=null 端到端）：

| 臂 | 轮 | 端到端 ms/帧 | 滤镜内中位 ms | prev wait 中位/最大 | 单轮提交中位 ms |
|---|---|---|---|---|---|
| A（整条排空） | 1 | 31.36 | 7.07 | – | – |
| B（事件） | 1 | 27.83 | 9.22 | 0.00 / 0.02 | 6.93 |
| A | 2 | 32.18 | 6.96 | – | – |
| B | 2 | 26.75 | 8.62 | 0.00 / 0.04 | 7.01 |

端到端约 **−4.5 ms/帧（14–17%）**。`prev wait ≈ 0` 即"上一轮在下一帧的主机工作期间已跑完"，重叠成立；滤镜自统计变长是因为"等上一轮"从帧尾挪到了下一帧入口，管线总时长才是收益所在。

## 后续

- 下一次收益在 `vfg_gpu_filter.cpp:385` 的每帧 `sync(*stage)`：把它换成"源就绪事件"（run 流等它），才真正全程事件化；否则每帧的主机 sync 又会被上一帧的拷贝内核（它们在等本轮 run）拖住。
- VS 滤镜析构会挂住（`vsreap` 打印 `freeFilter` 错误后不退），测脚本必须按日志 `finished playback` 判定再杀进程；杀后台测试要连 `pwsh`/`mpv` 子进程一起杀，否则孤儿进程抢 GPU 干扰计时。
