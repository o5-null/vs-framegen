# VFG 同 context 多 effect 并发：实测与结论（2026-12-02）

## 一、结论

- **SDK 允许同一 CUDA context 内多个 VideoFrameGeneration effect 并发**，每个 effect 的图像/帧状态相互隔离；7 张输出与单 effect 逐位相同，连续 6 轮（每轮换一对新帧）零差异。
- 并发能带来**有限**吞吐收益，且随档位不同：
  - 1080p **medium 8×：4 个 effect 约 1.26×**（B0 20.11 ms → 16.02 ms），7 个 effect 仍是 1.26×，已饱和。
  - 1080p **high 8×：4 个 effect 约 1.08×**（123.45 → 114.25 ms），基本被算力/带宽吃满。
  - medium 2/3/4/7 effect 分别约 1.09/1.16/1.26/1.26×。
- 代价是显存与加载时间：medium 每个额外 effect 约 **400 MiB**、加载约 **1.5–1.8 s**；high 每个约 **200 MiB**、约 **340 ms**。模型权重部分共享，但 `NvVFX_Load` 仍按 effect 各跑一次。
- **并发不改变 8× 的 SDK 硬上限**。更高倍率（如 16×）必须级联两次插值，生成成本约翻倍；1.26× 的并发只能把 16× 的每对成本从 2× 降到约 1.6×（相对 8×），吞吐仍低于 8×，不能"无损"提高到 16×。
- 共享一条 stream 时没有重叠（medium 4 effect 0.97×），证明上面的收益来自 effect 间的真实并行，而不是测量偏差。

## 二、方法

探针 `vs-dlssg/test/probe/vfgmultiefx.cpp`，直接复用 `vs-dlssg/src/vfg_session.cpp` 的 sm_89→sm_86 解锁、加载器和 `packRow`。

- 同一 CUDA context 内创建 **1 个 baseline effect（跑全部 7 个 FrameIndex）** 和 **N 个协作 effect**（`FrameIndex` 按 round-robin 切片：N=4 时 1/5、2/6、3/7、4）。
- 每个 effect 绑定同一对输入一次（`SrcImage0/1`、`ShotChange=0`、`FrameMultiplier=8`），之后只改 `DstImage0` 与 `FrameIndex`；每个 effect 一条独立的 `CU_STREAM_NON_BLOCKING`。
- 每轮使用一对**新的**合成帧（渐变 + 移动方块），避免 SDK 缓存同一对结果；提交后统一 `cuStreamSynchronize`。
- **同轮交错测量**：每轮先跑 baseline 再跑 multi，下一轮交换顺序，消除 GPU 时钟漂移与热漂移。稳态取 6 轮中后 4 轮的中位数。
- 每轮把 multi 每张输出与 baseline 的同 index 输出做 `memcmp`；6 轮全部零差异才判定一致。

## 三、结果（RTX 3080 10GB，1920×1080，8×，6 轮）

同轮交错，单位 ms（B0 = 单 effect 全部 7 张，M = N effect 并发）：

| 配置 | B0 稳态 | M 稳态 | 加速比 | 额外显存 |
|---|---|---|---|---|
| medium，2 effect | 19.46 | 17.81 | 1.09× | +872 MiB |
| medium，3 effect | 18.64 | 16.08 | 1.16× | +1264 MiB |
| medium，4 effect | 20.11 | 16.02 | **1.26×** | +1662 MiB |
| medium，7 effect | 20.22 | 16.01 | 1.26× | +2828 MiB |
| high，4 effect | 123.45 | 114.25 | **1.08×** | +842 MiB |

说明：

- 首轮是冷轮（内核首次使用），medium 4 effect 首轮 B0 114.45 ms、M 143.95 ms；7 effect 首轮 M 达 293.75 ms。稳态统计已剔除前两轮。
- 所有配置 7 张输出与 B0 **逐位相同**（hash 相同、PSNR 99.00 dB 哨兵、100% 像素相同），7 张彼此互异（最小平均差 0.2684 medium / 0.4542 high），排除 pass-through 与重复帧。
- 对照（分相位测量）：4 effect 独立 stream 1.36–1.40×、共享 stream 0.97×、block 切片 1.21×。分相位数字偏高，是因为 B0 与 M 相隔数秒，受时钟/热状态影响；**以同轮交错的 1.26× 为准**。

## 四、显存与加载

| 档位 | baseline free | 每个额外 effect | 每个 effect 加载 |
|---|---|---|---|
| medium 1080p | 8689 MiB | 约 400–450 MiB | 1.5–1.8 s |
| high 1080p | 8893 MiB | 约 200–240 MiB | 340 ms |

同 context 内权重部分共享，但每个 effect 的 `NvVFX_Load` 仍需独立执行，不能靠 context 复用省掉。

## 五、对"更高倍率稳定插帧"的含义

- 单对帧的 `FrameMultiplier` 上限是 **8**（官方文档），`FrameIndex=1..7`；要 16× 只能级联两次插值（8× 得到 7 张，再在相邻两张之间各插一张）。
- 级联的单对成本约 2×；即使叠加 4 effect 并发的 1.26×，16× 的每对成本约为 8× 的 1.6×，**吞吐仍低于 8×**，误差还会累积。
- 因此并发能提高吞吐，但不能把 8× 的硬上限"提升"到 16× 且保持同等吞吐；它更适合作为 medium 档的吞吐优化（约 1.26×），high 档收益很小（1.08×）。

### 5.1 为什么不是 N 倍

并发是在**同一对帧内部**把 7 个 `FrameIndex` 分给 N 个 effect，不是同时处理两对帧。每个 effect 内部的 Run 仍串行，所以一对帧的墙钟约为 `ceil(7/N) × 单次 Run 的实际耗时`；而单次 Run 的耗时会随并发数上升，因为所有 effect 共享同一颗 GPU 的 SM、张量单元和显存带宽。

| N | 理论波次 | 理论上限 | 实测 | 并行效率 | 每次 Run 耗时（实测/单跑） |
|---|---|---|---|---|---|
| 2 | 4 | 1.75× | 1.09× | 62% | 4.45 / 2.78 ms = 1.60× |
| 3 | 3 | 2.33× | 1.16× | 50% | 5.36 / 2.66 ms = 2.01× |
| 4 | 2 | 3.50× | 1.26× | 36% | 8.01 / 2.87 ms = 2.79× |
| 7 | 1 | 7.00× | 1.26× | 18% | 16.01 / 2.89 ms = 5.54× |

也就是说，单 effect 已经用掉了大部分有效吞吐；再加 effect 只是填掉一部分等待与流水气泡。7 个并发时每个 Run 慢 5.5 倍，总吞吐只提升 26%，已经饱和。

### 5.2 折算到播放

生成能力按"对/秒 × 倍率"折算为输出帧率（每对产生 `multi` 张输出）：

| 场景 | 对耗时 | 对/秒 | 输出 fps 能力 |
|---|---|---|---|
| medium 8×，单 effect | 20.11 ms | 49.7 | 398 |
| medium 8×，4 effect | 16.02 ms | 62.4 | 499 |
| high 8×，单 effect | 123.45 ms | 8.10 | 65 |
| high 8×，4 effect | 114.25 ms | 8.75 | 70 |
| medium 16× 级联，单 effect | 约 40.2 ms | 24.9 | 398 |
| medium 16× 级联，4 effect | 约 31.9 ms | 31.3 | 501 |

- 24 fps 源、8× 需要 192 fps：medium 单 effect 已有 2.1× 实时余量，4 effect 为 2.6×——并发买的是余量，不是"能播放"本身。
- 24 fps 源、16× 需要 384 fps：单 effect 约 1.04×（贴着实时，插件解包/上传开销一加就不稳），4 effect 约 1.30×，这才让 16× 级联有稳定余量。
- high 8× 只有约 65–70 fps，连 24 fps 源的 192 fps 都不到（0.34× 实时），并发救不了。
- 以上只算生成段；实际播放还受解包（约 2 ms/帧）、上传、VS 框架与显示刷新率限制。显示器 60/120/144 Hz 时，可见帧率还会被刷新率截断。

### 5.3 提前发送请求能不能缩短每对时间

不能超过上面的上限，而且探针**本来就是提前发送**的：

- `vfgmultiefx.cpp:245-257` 的 `submit()` 把一个 effect 的整段 `FrameIndex`
  连续 `NvVFX_Run` 完，才开始排 D2H；`compare()` 在 `:344-349` 先把 N 个
  effect 全部提交，最后才逐个 `finish()`。baseline（B0）也是 7 个 Run 一次排完
  再 sync。所以 20.11 ms / 123.45 ms 这些基线不是“发一个等一个”，1.26× 已经
  包含了最早发送时机的收益。
- “耗时固定”只在串行时成立：单跑 2.78 ms，2 effect 并发 4.45 ms（1.60×），
  4 effect 8.01 ms（2.79×），7 effect 16.01 ms（5.54×）。共享 SM / 带宽后
  单次 Run 会变慢；提前发送只改变排队位置，不改变总工作量。
- 串行引擎的数学：K 个请求总时间仍是 K·L，队列深度只影响首帧延迟和抖动，
  不影响稳态吞吐。并行引擎的收益上限则由 GPU 资源决定，实测 medium 8×
  1.26×、high 8× 1.08×。
- 同一 effect 跨对提前是另一回事：`SrcImage0/1` 是 effect 级绑定，Run 入队后
  若在它完成前重绑下一对，挂起中的 Run 读到新源还是旧源取决于 SDK 的实现
  （入队快照 vs 执行时读取）。探针每轮都是 `bindPair` → 提交 → `finish` 之后
  才换下一对，没有测过跨对在飞。要跨对并行，稳妥做法是两个 effect 各管一对，
  但收益上限仍是同一颗 GPU 的并行效率。

## 六、若要落到插件

可行路径：`vfg_session` 内以 4 个 effect（单 context、各自 stream）替代单 effect，`bindPair` 对每个 effect 各绑一次，`issue` 按 `FrameIndex` 分配到对应 effect，输出用每 effect 的 event 逐张同步后解包。

需要注意：

- 每对开始时要给 4 个 effect 都重绑输入（或至少保证 `FrameMultiplier` 不变）；`ShotChange` 也要同步设置。
- 解包与 GPU 的重叠仍在，但同步粒度变成"每 effect 的最后一个 index"，而不是每张一个 event。
- 显存 +1.2–1.7 GB（medium 1080p），4K 下按比例更大；10 GB 卡上 4K high 8× 加 4 effect 需要实测是否仍可行。
- 收益只有 medium 约 1.26×、high 约 1.08×，是否值得复杂度需要按实际片源与倍率决定。

## 七、复现

在 `vs-dlssg/test/probe`：

```bat
build_vfgmultiefx.bat
vfgmultiefx.exe 4
vfgmultiefx.exe 4 high
vfgmultiefx.exe 4 shared
vfgmultiefx.exe 4 block
```

`vfgmultiefx.exe <N> [high] [shared] [block] [--dump]`；默认加载 `E:\code\dlssg-vfi\vs-dlssg\bin\vfg`，`PROBE_VFG_DIR` 可覆盖。
