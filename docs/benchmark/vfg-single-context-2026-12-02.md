# VFG 为什么要缓存 5 个 CUDA context，以及为什么不必 — 2026-12-02

本轮只做调研（读代码 + 联网取证），不改实现。结论：**多 context 不是 SDK 的要求，是
`run()` 每次重绑 SrcImage0/SrcImage1、又用 `Timestep` 只请求一张所造成的**；官方支持的多帧
用法是一个 effect 绑一次对、`FrameMultiplier` + `FrameIndex` 连续 Run。若改成单 context，
显存与首次加载各降约 5 倍，并让 4K high 6×（以及 8×）从"放不下"变成"可行"。

## 一、现状：谁在缓存 context，为什么

`vs-dlssg/src/vfg_session.cpp:517-520` 的注释就是设计依据：

> The model remembers, in CUDA context state, the frame its last run took as SrcImage1, and only
> interpolates a pair whose SrcImage0 is that frame; any other run is passed through as the current
> frame. No parameter resets it, but a fresh context starts clean. So each in-between of a pair gets
> a context of its own (a lane) and runs once per pair: every lane then advances in step with the
> stream and never needs another reset.

配套结构：

| 位置 | 内容 |
| --- | --- |
| `vfg_session.cpp:521-527` | `struct Lane { CUcontext ctx; CUstream stream; void* effect; CUdeviceptr src[2]; CUdeviceptr dst; }` |
| `vfg_session.cpp:636-710` | `createLane`：每 lane 一次 `cuCtxCreate`(644)、`NvVFX_CreateEffect`(658)、`cuStreamCreate`(664)、`NvVFX_Load`(673)、`FrameMultiplier=0`(674)、`cuMemAlloc(dst)`(694) |
| `vfg_session.cpp:712-722` | `ensureLane` 按需建；lane 数 = multi-1（最多 5，`fg_types.h:49` 把 VFG 的 upper bound 定为 6） |
| `vfg_session.cpp:924-940` | `run()` 每次调用都重绑 `SrcImage0`/`SrcImage1`/`DstImage0`，然后 `ShotChange=0`、`setF32("Timestep", t)`、`NvVFX_Run` |
| `vfg_session.cpp:831-895` | 批量流水：一对开始时只 `issue(0)`；`serve i` 顺序是 sync i → `issue(i+1)` → unpack i |

也就是说：**每个 context 每对只跑一次，跑完这张就再也用不到这一对**；状态"干净"是靠
context 的生命周期（fresh context starts clean）而不是靠参数复位。

## 二、外部证据

### 2.1 官方文档（Video Frame Generation，1.3.0 / latest 同文）

| 选择器 | 用法 | 位置 |
| --- | --- | --- |
| Multiplier | `FrameMultiplier=M`（2..8），每次 Run 前设 `FrameIndex=i`（1..M-1） | `t = i / M` |
| Explicit timestep | `FrameMultiplier=0`，每次 Run 前设 `Timestep` | `t = Timestep` |

原文：「For example, multiplier mode with `M=4` requires three calls to `NvVFX_Run()`, using frame
indices 1, 2, and 3. The calls generate frames at `t=0.25`, `t=0.5`, and `t=0.75`. VFG writes each
result to the same output buffer, so the application must consume or copy the result before the next
run.」以及「Setting `FrameMultiplier`, including setting it to 0, resets `FrameIndex` and
`Timestep`.」

即：**一次绑定的一对、同一个 effect、连续 M-1 次 Run 是文档写法**，不是"一个 context 一张"。

### 2.2 NVIDIA MIT sample 的坑（Veyra-NRVideo 代码注释转述）

`Veyra-NRVideo/src/pipeline/VfgBackend.cpp`（main）`cudaJob()` 里的原文注释：

> NVIDIA MIT sample, commit 52011f89c1741d06b40ea312af1f20be8be9ec62,
> VideoFrameGenerationEffectApp: both input images must be rebound for each NEW pair, even when
> their pointers are unchanged. Rebinding for every subframe instead starts a new pair inside the
> SDK. Keep the same pair bound while selecting its remaining intermediate frames.

这正是我们踩的坑：`run()` 每个 subframe 都重绑一次 → SDK 认为"又开了一对" → 保存的那一帧
不是新对的 SrcImage0 → pass-through。

### 2.3 Veyra-NRVideo 的实现（单 context 反例）

同上文件：

- **一个** CUDA context（`cuDevicePrimaryCtxRetain`；只有 Ada Medium/调试才 `cuCtxCreate_v2`
  隔离）**+ 一个** stream（`CU_STREAM_NON_BLOCKING`）。
- 模型缓存粒度是 *effect* 而不是 context：`struct Effect {void* handle; unsigned mode; uint64_t
  boundPair; unsigned boundMultiplier;}`。`boundPair != pairSerial` 时才重绑两张输入图，然后
  每张 subframe 只改 `DstImage0` + `setU32("FrameIndex", sub)` 再 Run。
- 输出每 subframe 一个共享 buffer（`kOutputs = 2*(FrameBatch::Capacity-1)`），D3D12 共享
  handle + 生产者/完成 fence 桥接，CUDA 侧只做 `cuWaitExternalSemaphoresAsync` / `Signal`。
- 混合档用 **两个 effect 共享同一 context/stream**（一个跑中间那张，一个跑其余），说明
  "历史"至少不是"一个 context 只能有一条"，而是跟着绑定的一对走。

## 三、根因：不是 context 数量，是"重绑 = 新的一对"

1. 每次 Run 都 `SetImage` 三张 → SDK 把这次 Run 当成新一对的第一张；下一张同一对时 SrcImage0
   已经不是"上一张的 SrcImage1"，只能 pass-through。
2. 用 `Timestep` 而不是 multiplier 模式，本来就没有"同一对的第 i 张"这个语义（Timestep 是
   "在一对里选一个位置"，但每次新对只能出一张）。
3. 于是"同一 context 出不了第二张"被解释成"状态记在 context 上"，用多 context 绕开：每个
   context 的第一张永远合法，代价是 5 份权重、5 份加载、5 份 dst。

一个仍未解释的点：`docs/benchmark/vfg-perf-ceiling-2026-11-25.md` §4.3 记录"同一 context 里
第二个 effect 仍走 pass-through"，与 Veyra 的混合档（两个 effect 同 context）矛盾。可能是那
次实验也重绑了输入，或对比基准取错。它不影响"单 effect"方案，但 probe 时值得顺带验一下。

## 四、收益量化（按已有实测折算）

权重常驻显存（每 context 一份，`NvVFX_Load` 时整份加载）：

| 场景 | 5 lane（现状） | 单 context | 差额 |
| --- | --- | --- | --- |
| 1080p high multi=6 | 5 × 1406 = 7030 MiB | 1406 MiB | −5.5 GB |
| 1080p medium multi=6 | 5 × 714 = 3570 MiB | 714 MiB | −2.8 GB |
| 1080p low multi=6 | 5 × 354 = 1770 MiB | 354 MiB | −1.4 GB |
| 4K high multi=6 | 5 × 1990 ≈ 9950 MiB | 1990 MiB | −7.8 GB（现在 10GB 卡放不下） |

首次挂载（`NvVFX_Load` 的累计）：

| 档位（1080p） | 5 lane | 单 context |
| --- | --- | --- |
| high | ≈3.8 s（751 ms × 5） | ≈0.75 s |
| medium | ≈11.3 s（2269 ms × 5） | ≈2.3 s |
| low | ≈9.0 s（1798 ms × 5） | ≈1.8 s |

这解释了 `vfg-mode-release-2026-11-25.md` 里"首次挂载 1080p 6× medium 约 10 s"的初始化尖峰。

能力面：

- 4K high 6× 从"权重就占满 10 GB"变成"2 GB 权重 + 输出/共享 buffer"，可行。
- 文档允许 M 到 8；`tween()` 已接受 count ≤ 7，只是 `fg_types.h:49` 把 VFG 封在 6。单 context
  后 8× high 4K 也只多一张 dst/pinned 槽，显存不是瓶颈。

吞吐：**预期持平**。现流水本来就一次只跑一个 Run（`issue(i+1)` 在 `sync i` 之后），GPU 已是
串行；换单 stream 后 Run 与 D2H 同序，不增加等待。唯一要实测的风险是：5 个 context 的 kernel
是否曾在 SM 上互相填空洞（§6.2 记 SM 44%）。若确有交叠，单 context 会损失一点；若没有，则略
赚（少 5 次 context 切换）。

顺带：单 context 后 `shared[2]` 不再需要 `cuMemAllocManaged`（那是为了跨 context 共享），可以
换普通 device 内存 + 每对一次 `cuMemcpyHtoDAsync`，少一层 managed 页管理。

## 五、落地设计（若要做）

- 结构：`context`/`stream`/`effect` 各一个；`dst[count]` 仍每张一个（总量与现在的 lane.dst 相同）；
  pinned 槽数量不变（每对最多 7 × frameBytes）。
- 每对开始：`source()` 上传两帧 → `SetImage SrcImage0/SrcImage1` 一次 → 若 count 变化
  `SetU32 FrameMultiplier=count+1`（会重置 FrameIndex）→ `ShotChange=0`。
- 每张：`SetImage DstImage0=dst[i]` → `SetU32 FrameIndex=i` → `Run(0)` →
  `cuMemcpyDtoHAsync` → `cuEventRecord`。
- serve i：`cuEventSynchronize(ev[i])` → unpack(i)。保留 §7 的 26% 重叠，只是把"每 lane 一条
  stream"换成"一条 stream + 每张一个 event"。
- 可再进一步：一对开始时把 5 个 Run 全排进 stream（GPU 不再等宿主），再逐张等 event；这能拿回
  §7 里仍串行的宿主段（4K 解包 5.45 ms/张已与 GPU 同量级）。
- `release()`/`keepSessionAcrossFilters` 不变，只是销毁一个 effect 而不是 5 组。

## 六、风险与未验证

1. multiplier 与 timestep 两条路径的输出是否一致（t 相同，理论应一致；需 A/B 的 PSNR/md5）——**已由 7.1 证实逐位相同**。
2. 单 stream 是否损失跨 context 的 kernel 交叠（唯一可能变慢的点）。
3. 文档要求"下次 Run 前取走结果"：我们每张独立 `DstImage0`，且 D2H 与 Run 同 stream 排在中间，
   满足；但"同一输出 buffer"的措辞在换 dst 时是否完全等价，需 probe 确认——**已由 7.1 证实（每张独立 dst 正常出帧）**。
4. 两个 effect 共享 context 的混合档行为（per-effect 还是 per-context 状态）未定论。
5. 8× 需要放开 `fg_types.h:49` 与参数面，并重测显存/吞吐。

## 七、验证计划（最小、可判死）

1. probe（`vs-dlssg/test/probe/`，沿用现有 SDK 桥）：单 context + 单 effect，medium，1080p，
   固定一对帧；`FrameMultiplier=6`，`FrameIndex=1..5`，**不重绑输入**；每张拷回。
   - 判据 A：5 张两两不同，且与"当前帧"差异显著（不是 pass-through）。
   - 判据 B：与现 5-lane 同 index 输出 PSNR > 40 dB（或 md5 相同）。
   - 记录每张 Run + D2H 耗时、首张延迟。
2. 整滤镜 A/B：加 `VFG_LANES=1` 开关，跑 1080p medium/high multi=6 与 4K high multi=4/6，
   对比 ms/输出帧、峰值显存、首次挂载耗时；顺带看 SM 利用率是否变化。

### 7.1 已跑：`vfgctxprobe`（2026-12-02，RTX 3080 10GB）

探针 `vs-dlssg/test/probe/vfgctxprobe.cpp`（`#include "../../src/vfg_session.cpp"`，复用解锁/加载器/打包；
构建 `build_vfgctxprobe.bat`，运行 `vfgctxprobe.exe --dump`）。条件：medium（Mode=1）、1920x1080、
R10G10B10A2、固定一对合成帧（渐变 + 120px 方块平移 60px）、count=5、multiplier=6。

| 路径 | 模型加载 | 单张 Run+D2H |
| --- | --- | --- |
| B 单 context + FrameMultiplier/FrameIndex（输入只绑一次） | 1282 / 1304 ms | 2.82-3.58 ms（首张 6.45-7.87） |
| A 现设计：5 context，每 lane Timestep 一次 | 1424-1464 ms x 5，约 7.2 s | 6.41-7.83 ms（含该 context 首次 Run 冷启动） |

结果：

- B 的 5 张与 A 逐张 **md5 完全相同**（i=1..5）：
  `A4EA5FA0ECB506E7336EBBB2E7AB1933B5D98726E62A2359C8B4B8B96D431B8C`、
  `F0F4E84444515EF924D0BE9DB4FDB8EE60D06D42F495E4D352978762CCFB18AA`、
  `0B638D0C5ECECDC5DC02459F19AA51625DF46E7C5C341078E9B8138D66870BF4`、
  `F1DCE6B3C8D460121F20FB51A679FBE5FF795838F56838B8D87970DEB9D5AF20`、
  `3D70D8DEA42F0163F61C34278E8D3D52B4BB852025925C067D72014170E93984`。
  探针内 PSNR 报 99.00 dB，那是它 mse==0 的哨兵，即逐位相同。
- 5 张两两不同；与"当前帧"PSNR 25.42/26.01/27.28/29.04/31.78 dB，逐像素相同率 1.4-2.5%，不是 pass-through。
- A 的 6.4 ms 是每个 context 首次 Run 的冷启动（插件里每 lane 只付一次）；稳态单张两边都约 2.84 ms，
  所以单 context 不损失单帧吞吐，收益在显存与加载：5x714 MiB -> 714 MiB，约 7.2 s -> 约 1.3 s。
- 还可能有吞吐收益：把一对的 5 个 Run 全部排进同一条 stream（GPU 不必等宿主逐张提交），本 probe 未测。

原始 dump（每张 8.29 MB）比对后已删除，哈希可用 `--dump` 复现。

## 八、已落地：单 context 改造与整滤镜 A/B（2026-12-02）

### 8.1 改动

`vs-dlssg/src/vfg_session.cpp`：

- `CudaApi` 增加 `cuEventCreate/Record/Synchronize/Destroy`（`cuEventDestroy_v2` 回退）；`Lane` 从每 in-between 一个改成整个 session 一个，含 `dst[8]`、`done[8]`、`imgSrc[2]/imgDst[8]` 常驻描述符。
- `createLane()` 只建一个 context/stream/effect，模型只 `NvVFX_Load` 一次；不再设 `FrameMultiplier=0`。
- 新 `bindPair()`：上传两帧后 **只绑一次** `SrcImage0/SrcImage1`，设 `FrameMultiplier = count+1`、`ShotChange=0`；`newStream()` 重置绑定状态。
- `issue(index)` 只换 `DstImage0` + `FrameIndex = index+1`，Run 后 `cuMemcpyDtoHAsync` 到该帧的 pinned 槽并 `cuEventRecord`。批量 serve 改成 `eventSynchronize(done[i-1])` → `issue(i)` → `unpack(i)`，保留解包与 GPU 的重叠；`VFG_BATCH=0` 与 `count==1` 的 direct 路径也走 `bindPair + FrameIndex`。
- 删除旧 `run()`（每张重绑三图 + `Timestep`）。`download()` 改为按 slot 取 `lane.dst[slot]`。

`vs-dlssg/bin/vvfg.dll` 已用 `cl /std:c++17 /EHsc /O2 /MD /arch:AVX2 /DFG_PLUGIN_VVFG ...` 重编；源码只改了 vfg_session.cpp，未提交。

### 8.2 整滤镜 A/B（同一进程、同一源码、仅 vfg_session.cpp 为 HEAD 旧版 vs 新版）

_NEW_ 与 _OLD_ 是两份独立编译的 `vvfg.dll`，分别在同一 Python/VapourSynth 脚本中加载，源片
`media/sintel_trailer_1080p.mp4`、`Trim(90,93)`、RGBS、10-bit、proxy_dir=`vs-dlssg/bin/vfg`。
输出逐帧二进制由 numpy 逐元素比较（`vfg_ab_dump.py` / `vfg_ab_compare.py`，临时脚本）。

| 场景 | 输出 | 逐帧比对 | 旧版首帧 | 新版首帧 | 旧版空闲显存 | 新版空闲显存 |
| --- | --- | --- | --- | --- | --- | --- |
| 1080p medium multi=6（batch 开） | 24 帧 | **24/24 逐位相同**，max diff 0.0 | 4156.82 ms（含 5 次 load） | 2066.61 ms（含 1 次 load） | 5889 MiB（5 lane 后） | 8625 MiB |
| 1080p medium multi=6，`VFG_BATCH=0` | 24 帧 | **24/24 逐位相同**，max diff 0.0 | 2122.49 ms | 2281.01 ms | 5889 MiB | 8625 MiB |
| 1080p medium multi=2（count=1，direct 路径） | 8 帧 | **8/8 逐位相同**，max diff 0.0 | 2338.05 ms | 2017.96 ms | 8681 MiB（仅 1 lane） | 8625 MiB |
| 1080p high multi=6（batch 开） | 24 帧 | 新版本身逐帧互异；末尾 5 帧重复是片尾越界的既有行为，旧版 medium 同样如此 | — | 873.51 ms | 旧版预计 5x1.4 GB 不可行 | 8829 MiB |
| 3840x1632 high multi=6 | 18 帧 | 冒烟通过，帧均值/方差随插值递进 | — | 1151.79 ms | 旧版 5x~2 GB 超出 10 GB | 8669 MiB |

稳态速度两边一致：medium 1080p 单帧约 2.8-3.6 ms，high 1080p 约 5-6 ms，4K high 约 8-11 ms/输出帧；
`eventSynchronize` 取代原来的整 stream 同步后，批量重叠保持（serve 的 sync/issue/unpack 分段仍可在
`VFG_TIMING=1` 下看到）。4K high 单 context 只占约 1.6 GB 显存，旧设计 5 lane 需要约 10 GB，本机 3080 10GB 上不可能。

### 8.3 结论

- 多 context 的代价（5 份权重、5 次加载、显存）已消除；输出与旧路径逐位相同，三条路径（批量、direct、count=1）都验过。
- 首帧延迟实测：medium 1080p 4156.82 ms → 2066.61 ms；high 1080p 新版 873.51 ms（旧版 5 lane 需约 7 GB 权重，未做同条件首帧 A/B）。显存从 5 份模型权重降为 1 份（medium 1080p 714 MiB ×5 → 714 MiB）。
- 吞吐没有变化，符合 probe 的预期：瓶颈在 GPU 串行 Run + 宿主解包，不在 context 数。
- 遗留：perf-ceiling §4.3"同 context 第二个 effect 仍 pass-through"仍未重测；本次只验证单 effect。
  4K high 8x（count=7）未测，理论上显存足够但 dst[8] 上限 7 已覆盖。

## 九、8× 支持与实测（2026-12-02）

### 9.1 改动

- `vs-dlssg/src/fg_types.h:49`：`engineMaxMulti(Vfg)` 由 6 改为 8（每对 7 个 in-between）。`vs-dlssg/src/frame_gen.cpp:5` 更新倍率范围注释。
- session 无需改容量：`vfg_session.cpp` 的 `dst[8]/done[8]/imgDst[8]` 与 `count > 7` 检查本就按 8× 设计；`tween()` 把 `FrameMultiplier=count+1=8`、`FrameIndex=1..7` 交给 SDK。
- 复用 `benchmark.md` 的 sintel 1080p 源、`Trim(90,93)`（4 源帧 → 8× 共 32 输出帧），单一新 DLL 重编（`build_vvfg_only.bat` 成功）。

### 9.2 实测（RTX 3080 10GB；空闲显存为插件打印的 CUDA `cuMemGetInfo` 余量，约等于 10240 − 占用）

| 场景 | 模型加载 | 空闲显存 | 生成帧 gen（插件分段） | Python 稳态中位 | 7 张互异 |
| --- | --- | --- | --- | --- | --- |
| 1080p medium 8×（batch 开） | 1746 / 1700 ms | 8625 MiB | 2.51–3.49 ms | 11.40 ms/帧（含源帧槽） | 是 |
| 1080p high 8×（batch 开） | 633 ms | 8829 MiB | 2.00–5.82 ms | 12.13 ms/帧 | 是 |
| 3840×1632 high 8×（batch 开） | 644 ms | 8669 MiB | 4.84–9.63 ms | 40.35 ms/帧 | 是 |
| 3840×1632 medium 8×（batch 开） | 1722 ms | 7711 MiB | 5.65–7.97 ms | 38.76 ms/帧 | 是 |
| 1080p medium 8×，`VFG_BATCH=0` | 1700 ms | 8625 MiB | 5.11–6.48 ms | 14.31 ms/帧 | 是 |

说明：

- SDK 确实接受 `FrameMultiplier=8`：direct 路径打印 `t = 0.125 / 0.250 / ... / 0.875`，32 帧输出齐全；首对 7 张连续帧平均绝对差均为正（0.0006–0.0021），不是 pass-through，也不是重复帧。
- 与 6× 对比：同档同分辨率空闲显存完全相同（1080p medium 8625、high 8829、4K high 8669 MiB），因为占用由一份模型权重主导，7 张输出面只多几十 MB。每帧 gen 也与 6× 持平（medium 1080p 2.5–3.5 ms、high 1080p 约 5 ms、4K high 7–9 ms）—— 8× 多出的两张帧没有让单帧变慢。
- `VFG_BATCH=0` 的 direct 路径每帧 5–6 ms，约为 batch（2.5–3.5 ms）的两倍，验证批量重叠仍然有效。
- 旧设计无法做到的 4K high 6×/8× 现在都在 10 GB 卡上冒烟通过；片尾 `multi-1` 个槽位重复最后一帧仍是框架既有行为，与倍率无关。

### 9.3 mpv 实播验证（dev/mpv，Sintel 1080p，180 Hz 显示器）

`dev/mpv` 同步当天 k7sfunc 脚本并换成 12:29 的 `vvfg.dll` 后，用 `mpv.com`/`mpv.exe`
直接播 `media/sintel_trailer_1080p.mp4`，8× 由 `portable_config/_cache/k7f_multi.json`
（`k7f_multi.lua` 的持久状态）提供，与界面选倍数走同一条路径。通过 `--input-ipc-server`
在播放中读取 `time-pos`、`frame-drop-count`、`display-fps`，每 4 s 采样一次：

| 倍率 | 采样期间的丢帧 | 实际推进（相对墙钟） | 结论 |
| --- | --- | --- | --- |
| 2× | 0（4 s × 4 次采样） | 1.00× | 完全流畅，48 fps |
| 4× | 4（仅启动瞬间） | 1.00× | 流畅，96 fps |
| 8× | 132 → 726 → 1310 → 1926（约 150 帧/s） | 0.78–0.85× | 追不上 192 fps，画面持续掉帧 |

无 timing 日志的 untimed 空 VO 基准（600 输出帧，含约 1.9 s 模型加载）：
2× 76 fps、4× 83 fps、8× 90 fps；扣掉加载后约 100–126 fps。分帧看，`batch serve`
的 `unpack` 占 3.5–4.5 ms、`issue` 0.3–0.6 ms、`sync` 0.02 ms，每对 7 张再加
`pair start` 的 5–6 ms，合计约 40 ms/对（8 帧），即 ~195 fps 理论值；mpv/VapourSynth
侧的取帧与输出拷贝把实际值压到 120–150 fps。因此 1080p medium 的 8× 在本机是
**约 0.8× 实时**，4× 是干净可用的上限；要 8× 实时，需要多 effect 并发（实测 1.26×）
把 150 fps 推到 ~190 fps，或降分辨率/档位。

## 十、参考

- https://docs.nvidia.com/maxine/vfx/1.3.0/Filters/VideoFrameGeneration.html （multiplier/timestep）
- https://github.com/Likely7/Veyra-NRVideo/blob/main/src/pipeline/VfgBackend.cpp （单 context 实现）
- `vs-dlssg/src/vfg_session.cpp:517-527, 636-722, 831-940`
- `docs/benchmark/vfg-perf-ceiling-2026-11-25.md` §4.3、§6.2、§7
