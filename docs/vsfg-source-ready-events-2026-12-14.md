# 驻留路径：源面就绪事件取代每帧主机排空（2026-12-14）

改动范围：`vs-fg/src/vfg_gpu_filter.cpp`、`vfg_gpu.cpp`、`vfg_gpu_stage.h`、
`vfg_session.cpp`、`vfg_session.h`。非驻留构建（`FG_RESIDENT_BUILD` 之外）代码路径不变。

## 起点

`vfg_gpu_filter.cpp` 的 `prepared = convertSourceCached(...) && convertSourceCached(...) && sync(*stage, error)`：
两个源面转换（yuv → packed RGBA）排进 `stage.stream` 之后，主机 `cuStreamSynchronize` 整条流，
只为保证「引擎的 run 排进 lane 流时，源面内容已就绪」。

## 等待关系（改后）

```
S = stage.stream（滤镜）      L = lane 流（session 的引擎 run）
S: wait outDone(prev) → conv0/conv1 → record srcReady[slot] → wait outDone(slot) → 拷贝 → record outRead → publish
L: wait srcReady[0/1] → run i（每次 run 前 wait outRead[i]）→ record outDone[i]
```

- `srcReady[slot]` 记在本帧 `fromDstSlot` 拷贝**之前**：L 等它不会传导到本帧拷贝。
- 本帧拷贝等的是**本帧 run** 的 `outDone`，而 run 在主机顺序上晚于拷贝入队 → 不存在环。
- 唯一依赖链：`L_prev → S_conv → L_cur`，与 `S_copy ← L_cur` 并列，无环。
- `toSourceSlot` 原有的 `session->waitDeviceRuns(stage.stream)`、`tweenDevice` 入口的 `waitOutDone`
  主机等待、`fromDstSlot` 的 `deviceDstEvent`、每 run 的 `outRead[i]` 全部保留。

## 事件的复用语义

`cuEventRecord` 重记时，此前 `cuStreamWaitEvent` 的等待已按**调用时刻的捕获**快照（CUDA 语义），
不会把旧的等待改接到新记录上。滤镜单线程串行提交：第 k+1 帧的 record 永远发生在第 k 帧的 wait
已经发出之后，因此不会出现「覆盖未被消费的记录」。缓存命中（组内重复源帧）时不重记——上一次记录
仍指向产出当前槽内容的那次转换。

## 实现要点

- `Stage` 增 `CUevent srcReady[2]; bool srcReadyKnown[2];`，`createStage` 建（`CU_EVENT_DISABLE_TIMING`），
  `destroyStage` 在 `streamDestroy` 前销毁。
- `toSourceSlot` 在转换内核 launch 成功后 `cuEventRecord(stage.srcReady[slot], stage.stream)`。
- `tweenDevice(count, wait, sourcePrev, sourceCur, error)`：run 循环前对两个事件
  `cuStreamWaitEvent(l.stream, ev, 0)`（NULL 跳过）。
- `VfgSession::generateDeviceAsync(count, sourcePrev, sourceCur, error)` 传 `CUevent`（`void*` 形，
  与既有事件参数风格一致）；`generateDevice` 走 `wait=true`，传 `nullptr`。

## 验证

- 编译 `.scratch\perf\scene\build_vvfg.bat`：RC=0，无 warning/error（`.scratch\perf\scene\ab\build_srcready.log`）。
- 像素：4K `_perf_vfg_m5_r1.vpy` 60 帧 ffv1，A（部署版，每帧 sync）与 B framemd5 **逐行相同**
  （60 包，31285734 B；`.scratch\perf\scene\ab\srcready_{A,B}.framemd5.txt`，sha256
  `FF9FBE5CF36DCD0197FB450095D122524583DE0E6DBA3B9C46DF6228959E8255`）。
- 稳定性：`_perf_vfg_m5_r1.vpy` 240 帧 ×4 轮，全 `reachedEnd=True`、`filterErrors=0`、无
  `ILLEGAL_ADDRESS`/TDR。m8 未跑（用户游戏占用，显存不足）。
- 计时（vo=null，240 帧，VFG_TIMING 逐帧 ms；外部游戏占卡，util 摆动 4–97%，只作相对参考）：
  8 轮交替（A=每帧 sync，B=事件）：

  | 轮 | Arm | GPU util 采样 | 端到端 ms/输出帧 | FilterMed | FilterMean | N |
  |---|---|---|---|---|---|---|
  | 1 | A1 | 4/4/4 % | 31.27 | 4.73 | 17.85 | 200 |
  | 1 | B1 | 97/91/91 % | 26.85 | 13.43 | 14.06 | 200 |
  | 1 | A2 | 89/89/83 % | 27.94 | 8.14 | 12.56 | 212 |
  | 1 | B2 | 58/58/58 % | 27.74 | 3.78 | 15.01 | 200 |
  | 2 | A1 | 74/73/73 % | 29.70 | 5.90 | 14.15 | 204 |
  | 2 | B1 | 88/88/88 % | 30.04 | 12.58 | 16.10 | 208 |
  | 2 | A2 | 88/91/91 % | 28.09 | 10.30 | 17.91 | 196 |
  | 2 | B2 | 97/97/96 % | 25.89 | 9.18 | 15.46 | 200 |

  `FilterMed` 与外部 util 高度相关（排队时间计入滤镜耗时），跨臂不可比；端到端均值
  A 29.25 / B 27.63 ms，两臂区间重叠 → **提升在噪声内，无回归**。原因是结构性的：任务 1 的源帧
  缓存命中后，原来的每帧 `sync` 在命中帧上几乎空转，只有 cadence 组的首帧要排空约 1.3–1.5 ms 的
  转换，摊到 `multi=5` 个输出帧只有 0.26–0.30 ms；GPU 饱和时它还顺带排空上一帧的延迟拷贝。

## 剩余串行点

不在本次范围：run 自身的 SDK 主机会话（`nvf.run` 提交后 SDK 内部行为）、`fromDstSlot` 的
`deviceDstEvent`（必要：读前必须等 tween）、`publishOutput` 的外部时间线信号（发布本身）。
