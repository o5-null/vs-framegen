# vsfg 检测（scene / duplicate / cadence）并行化与流水线化实验（2026-12-15）

## 结论

1. **采纳（核心）**：`vs-fg/src/row_pool.h:31` 的并行门槛 `band < 16` 改为 `band < 4`。
   1080p（1920×816）检测网格 rows=204 时 band=13 原来直接退回单线程，`fg::measureScene`
   整体耗时 1.386 ms → 0.368 ms（4.4×，sample 0.316→0.121 ms，reduce 1.043→0.193 ms），
   结果（hog / blockMax）与改前逐帧一致。2K/4K（rows≥216）本来就并行，不受影响。
2. **采纳（次要，正确性去重）**：`vs-fg/src/vsgpu_pilot.cpp` 去掉每帧重复的
   `cuStreamSynchronize`（measureScenePair 成功路径归还导入不再二次同步；getFrameScene、
   getFrameCadence 尾部不再重复同步）。分支行为等价，pilot_scene/pilot_cadence 通过，
   实测收益在噪声内（见下表）。
3. **否决/未采纳**：见「各方向结论」。
4. 数值判据、默认阈值、`resident=2` 里 scene/cadence 被忽略的行为均未改动。

## 测量条件

- 机器 RTX 3080 10GB；测试期间 `nvidia-smi` GPU 利用率 17–61%、显存 4.4–9.3 GB
  （桌面上有其它负载/其它任务在跑），单轮噪声大，所以每项至少 2 轮交替取比对。
- 脚本：`vk-interop/test/perf_ab.py <engine> cpu 120 vs-fg\bin --multi 2 [--scene 0 --duplicate 0 --cadence 0]`，
  播放帧 120，源 1920×816、multi=2，指标为 JSON 的 `ms_per_generated`（ms/生成帧，下同）。
- 运输工具：`work/run_det_ab.py`（包装 perf_ab 做 default/off 交替）、
  `work/bench_vsgpucopy_scene.py`（vsgpucopy.Scene 每帧 get_frame 计时，n=58）。
- 编译：`vs-fg\src\build.bat`（MSVC x64 + CUDA 13.2 + sm_86 cubin）与
  `vs-fg\src\build_pilot.bat`（vsgpucopy.dll），均 exit 0。

## 实测对比表

### A. `row_pool.h` band<16 → band<4（改前 base vs band4；同时对比检测 on/off）

| 引擎 | 轮 | base default | base off | band4 default | band4 off |
|---|---|---|---|---|---|
| vdlssg | r1 | 7.79 | 6.52 | 7.18 | 6.89 |
| vdlssg | r2 | 9.75 | 8.41 | 6.28 | 6.10 |
| vvfg | r1 | 11.22 | 10.89 | 10.13 | 9.79 |
| vvfg | r2 | 10.83 | 9.63 | 10.72 | 9.18 |

（base = 改前 vs-fg\bin 备份；band4 = 改后；均为 CPU 路径。default vs off 在改动后
差 0.1–0.7 ms，落在噪声内；改动前 vdlssg 的 default 比 off 多约 1.3 ms，正是单线程
measureScene 的成本被消除。）

### B. 最终构建（band<4 + vsgpu_pilot 同步去重），2 轮交替 default vs off（检测全关）

| 引擎 | 轮 | default | off | GPU 负载（轮后 nvidia-smi） |
|---|---|---|---|---|
| vdlssg | r1 | 6.27 | 6.96 | 38% util / 6.8 GB |
| vdlssg | r2 | 6.58 | 6.27 | 34% util / 6.8 GB |
| vvfg | r1 | 10.92 | 10.00 | 34% util / 6.8 GB |
| vvfg | r2 | 10.34 | 10.47 | 53% util / 6.7 GB |

### C. vsgpucopy.Scene（pilot，逐个 get_frame，n=58，ms/帧，2 轮）

| 版本 | 轮 | mean | median |
|---|---|---|---|
| base（改前 vsgpucopy.dll，109568 B） | r1 | 2.296 | 2.062 |
| 改后（去重同步，111104 B） | r1 | 1.658 | 1.526 |
| base | r2 | 1.887 | 1.828 |
| 改后 | r2 | 2.072 | 2.091 |

（另一轮交替：base mean 2.379/median 2.175，改后 mean 2.306/median 2.165。空流上的
`cuStreamSynchronize` 成本极低，故去重同步无显著收益，但不退化。）

## 各方向结论

| # | 方向 | 结论 | 原因 / 位置 |
|---|---|---|---|
| 1 | vsgpu_pilot 每帧全局锁 → 每 worker 独立 stream/measure 池 | 否决（不改） | `vsgpu_pilot.cpp:932-934` 的 `d->lock` 是每实例一份，保护的是实例单份 stream/measure；bench 单请求下无竞争，改动需复制 stream/import 表，风险大收益未证。 |
| 2 | 把 measureScenePair 的导入/测量/归还移到独立 stream 与下一帧重叠 | 否决（不改） | 需要在跨 filter 请求间排队与 VK timeline 同步（每帧一次 `waitInput` 已在 `vsgpu_pilot.cpp:305`），且 bench 只串行请求；不改现状。 |
| 3 | fg_filter 检测提前一帧预取 | 否决 | `fg_filter.cpp:338/386` 用 `frameCtx` 的 `bag.get` 同步取帧；延迟结果驱动当前决策会改语义。band<4 后每对 0.12 ms 量级，收益小于风险。 |
| 4 | LumaScratchPool 竞争（fg_scene.cpp） | 否决 | 锁只包一次 vector move/push（获取/归还各一次），临界区极短；改 thread_local 会让 4K 每个 VS worker 常驻数 MB。 |
| 5 | GPU 路径 scene 测量与 CPU 路径重复 | 无重复 | vdlssg resident 走 `dlssg_gpu.cpp:551 measurePair`（GPU kernel + 回读 88 B）；vvfg resident 在 `vfg_gpu_filter.cpp:327-332` 走 host `fg::measureScene`（受 band<4 受益）；`vfg_gpu.cpp:546` 的 host luma 是另一调用点。 |
| 6 | row_pool 并行门槛（本实验采纳项） | 采纳 | 1080p 下 `band=13<16` 导致检测单线程；改为 4 后 4.4×，值一致。 |

## 最终保留的改动

### `vs-fg/src/row_pool.h:31`

```diff
-    if (threads <= 1 || band < 16) {
+    if (threads <= 1 || band < 4) {
```

### `vs-fg/src/vsgpu_pilot.cpp`

- `measureScenePair`（~832-843）：成功路径新增 `releaseNoSync`（`imports.releaseOne` 同一逻辑但
  不 `streamSynchronize`），在 881 行 `streamSynchronize` 成功后用它归还两帧导入；
  错误路径仍用 `releaseBoth()`（经 `frameReleaseAllRef` 带同步）。
- `getFrameScene`（~976-980）：删除 measureScenePair 之后多余的 `streamSynchronize`。
- `getFrameCadence`（~1084-1088）：删除归还 exported take 帧前多余的 `streamSynchronize`。

### 未改动（已恢复原样）

- `vs-fg/src/fg_scene.cpp`、`vs-fg/src/fg_pair.cpp`：实验期计时日志（`VFG_TIMING`）与
  `VFG_SCENE_ST` 开关已移除，与 HEAD 一致。
- 主会话的 `vs-fg/src/vfg_session.cpp`（upload 异步化）与 `vs-fg/src/yuv.h` 未触碰。

## 验证

- `vs-fg\src\build.bat` → exit 0（vdlssg.dll 487936 B / vvfg.dll 288768 B 新时间戳）。
- `vs-fg\src\build_pilot.bat` → exit 0（vsgpucopy.dll 111104 B）。
- `vk-interop\test\pilot_scene.py` → `cut flags: [(0, None), (1, None), (0, None), (0, None)]` OK。
- `vk-interop\test\pilot_cadence.py` → on-three `[(0, 3)]*3 + [(3, 3)]*3` OK。
- 数值一致性：改前/改后 hog = 0.1288 / 0.1020 / 0.0969，blockMax = 0.6210 / 0.6484 / 0.6712（前 3 帧，逐帧一致）。
- A/B 脚本：`work\run_det_ab.py`、`work\bench_vsgpucopy_scene.py`（临时工具，未入库）。
