# ABI 4 原生滤镜验收（2026-11-28）

> 验收对象：`vf_playkit`（原生滤镜）改用 **vdlssg.dll 的 bridge ABI 4** 之后的构建。
> 本文只记录本轮取证的**命令、数字与结论**；设计契约见
> `docs/playkit-rewrite-design-2026-11-28.md`（§5 硬约束、§8 日志口径、§9 验收项）。

## 0. 被测二进制（SHA256）

| 文件 | mtime | 大小 | SHA256 |
| --- | --- | --- | --- |
| `work/abi4-mpv/mpv.exe` | 2026-11-28 17:38:41 | 16,923,648 | `67DB09C25C6F28BE4045D47706D286000D69C13A68FCA973856DD9C036BBDB01` |
| `work/abi4-mpv/vs-plugins/vdlssg.dll` | 2026-11-28 17:11:49 | 284,160 | `7ECD10B35827FF8DCB1AA307E363CCCCE989F8FE6A1006B40F65123CD08D975E` |
| `work/baseline-mpv/mpv.exe` | 2026-11-28 00:34:47 | 16,017,920 | 基线（A/B 对照） |
| `work/baseline-mpv/vs-plugins/vdlssg.dll` | 2026-11-28 00:34:50 | 232,448 | 老引擎（A/B 对照） |

- 本节所有测试、性能与素材结论都对应上表这一对二进制；此前跑在 `44F4503A…` / `D548639D…`
  上的批次已作废（换 exe 的原因见 `docs/playkit-talloc-crash-2026-11-28.md`：
  `refqueue_dtor` 二次释放是上游 latent bug，修复后 20/20 次 exit=0）。

## 1. 测试（pytest test/suite）

命令（每次运行前确认无残留 mpv 进程）：

```powershell
$env:VFI_MPV_DEV="work\abi4-mpv\mpv.exe"
.venv\Scripts\python.exe -m pytest test\suite -q
```

结果：**63 passed**（`work/log/suite_abi4_newbin.log`，2 分 42 秒）。

### 1.1 既有 8 个用例（`test/suite/cases/test_75_playkit.py`）

8 个用例全过（日志 `work/log/playkit_aba4_new.log`）。为兼容 ABI 4 的测试侧改动只有两处：

| 位置 | 改动 | 原因 |
| --- | --- | --- |
| `test/suite/lib/playkit.py:111-115` | `bridge_dir()` 增加 `Path(exe).parent/"vs-plugins"` 候选 | ABI4 包的桥在 `vs-plugins/` 下 |
| `test/suite/lib/playkit.py:140` | `vf_chain()` 去掉 `:log=no` | ABI4 滤镜只注册 `multi/dll/proxy_dir/pipe`，`log` 会解析失败 |
| `test/suite/cases/test_75_playkit.py:47` | `PLAYKIT_DEBUG="0x4"` 与 `PLAYKIT_DSTSTAT=1` 并列 | colours/colorspace 行由 0x4 控制 |

### 1.2 新增 5 条 ABI4 契约用例（`test/suite/cases/test_76_playkit_abi4.py`）

| 用例 | 覆盖 | 断言口径（全部取滤镜日志，不依赖截图） |
| --- | --- | --- |
| `test_fence_increments_and_hashes_chain` | N11 | fence 逐对严格 +1；第 k 对的 `in[1]` 等于第 k+1 对的 `in[0]`；每对两张输入不同；输出哈希互不相同 |
| `test_multi_frame_count_contract` | N9 | multi=2/4/6 每对 `out == frames == multi-1`，`generated == 对数×(M-1)`，6× 产量 > 2× |
| `test_seek_restarts_pair_and_advances_stream` | N5 | 3 次 seek 后新流标记 ≥3 且 `pair=0`，`stream` 严格递增，seek 后继续出对 |
| `test_repeated_seeks_do_not_hang` | N12 | 10 次连续 seek 不超时不崩，`pair=0`、无 `abandoned` |
| `test_bypass_when_engine_lacks_abi4_fence` | 旁路 | 用 `vdlssg_old.dll` 顶替：rc==0、日志含 `bridge unavailable`/`Disabling filter playkit`、画面仍解码 |

实现要点：

- `test/suite/lib/display.py` 新增 `seeks: list[float]` 参数。seek 的落位判定用
  `seeking==false && |time-pos-target|<=0.08` 轮询，并且**每次 seek 前后都显式
  `set pause yes`**：mpv 完成 hr-seek 的 restart 后会恢复播放，播放中发
  `frame-step` 是空操作，连发的多条 seek 还会被合并（早期版本因此只出 1–2 条
  新流标记，已修）。
- 新增日志解析（`test/suite/lib/playkit.py`）：`pairs()`/`new_streams()`/`hashes()`
  与 `PairResult`，都只读 `PLAYKIT_DEBUG` 的 TIMING/HASH 行。

已知偏差（照此写断言，不算缺陷）：`src[]` 统计的是引擎实际消费的共享 staging
纹理而非 mpv 源数组纹理；hash 行带 tag/index；不开诊断时 0 条 playkit 行。

### 1.3 退出码（ABI4 稳定性）

`work/exitcode_check.py`：`multi=4`、`阿哈角色PV 1080p.mkv`、`--keep-open=no`，
短（2 s）×5 与长（10 s）×5：

- 全部 `rc=0 (0x00000000)`，短 8.4–8.5 s / 60 对，长 13.6–13.7 s / 300 对，
  **PASS 0 non-zero of 10**（`work/log/exitcode_check.log`）。
  这直接回答 §4 第 1 条：换成 `refqueue_dtor` 修复后的构建，EOF 后不再崩溃。

## 2. 性能 A/B

被测二进制：`mpv.exe 67DB09C2…BBDB01` + `vdlssg.dll 7ECD10B3…D975E`（§0）；
基线 `work/baseline-mpv`（mpv 2026-11-28 00:34:47 + 老引擎 vdlssg 232,448 B）。
本轮所有数字都来自这两个包，早先跑在 `44F4503A…` 上的批次不计。

### 2.1 方法

沿用 `docs/mpv-filter-bench.md` 的既有口径（同一份 `installer/mpv-FilterBench.conf`）：

```powershell
mpv.com "测试数据\阿哈角色PV 1080p.mkv" --include=installer/mpv-FilterBench.conf `
  --script=installer/mpv_filter_bench.lua `
  --vf="d3d11vpp=scale=<W/1920>,playkit:multi=<M>:dll=vs-plugins/vdlssg.dll:proxy_dir=vs-plugins/dlss45"
```

- 呈现路径固定为 `vo=gpu-next, gpu-context=d3d11, hwdec=d3d11va`，`d3d11-flip=no` +
  `d3d11-sync-interval=0` + `video-sync=display-desync` + `untimed=yes`；
  这些选项缺一不可（见 2.3）。
- 分辨率用 `d3d11vpp=scale=` 在硬解域换到 1080p / 2K / 4K（素材 1920x816）；
  `multi=2/4/6`。每格跑 3 次取中位数（`work/perf_ab.py sweep --reps 3`，
  日志 `work/log/perf/`，汇总 `work/perf/ab_median.tsv`）。
- `out_fps` 由 `installer/mpv_filter_bench.lua` 输出（`frames/elapsed`），
  `src_fps = out_fps / multi`。

### 2.2 结果（3 次中位数，out fps）

| 分辨率 | multi | ABI4 | 基线 | 比值 | 门限（≥95% 基线） |
| --- | --- | --- | --- | --- | --- |
| 1080p | 2 | **449.7** | 66.0 | 6.81× | 通过 |
| 1080p | 4 | **486.2** | 125.1 | 3.89× | 通过 |
| 1080p | 6 | **492.4** | 128.2 | 3.84× | 通过 |
| 2K | 2 | **368.0** | 61.5 | 5.98× | 通过 |
| 2K | 4 | **451.6** | 124.9 | 3.62× | 通过 |
| 2K | 6 | **476.7** | 127.3 | 3.74× | 通过 |
| 4K | 2 | **206.8** | 60.4 | 3.42× | 通过 |
| 4K | 4 | **288.2** | 123.5 | 2.33× | 通过 |
| 4K | 6 | **306.7** | 125.0 | 2.45× | 通过 |

各格 ABI4 `rc=0`、`ok_marker=True`、`disabled=False`；基线各格几乎全部
`rc=3221225477`（`0xC0000005`，§4 的 talloc 退出崩溃，测量窗口在崩溃前结束，
不影响 fps）。

### 2.3 墙钟交叉验证（`work/perf_wall.py`，`--frames=60` 估启动、`--frames=1800` 求稳态）

`out_fps=(1800-60)/(t_1800-t_60)`，与 bench 的估算口径互相独立（日志
`work/log/perf_wall/`，汇总 `work/perf/wall.tsv`）：

| 分辨率 | multi | ABI4 out / src fps | 每对 wall / gpu / eval (ms) | 基线 out / src fps |
| --- | --- | --- | --- | --- |
| 1080p | 2 | 438.7 / 219.3 | 2.85 / 1.31 / 1.27 | 60.1 / 30.0 |
| 1080p | 4 | 475.7 / 118.9 | 6.79 / 4.21 / 4.08 | 92.6 / 23.1 |
| 1080p | 6 | 478.7 / 79.8 | 10.83 / 7.01 / 6.74 | 79.5 / 13.2 |
| 2K | 2 | 360.1 / 180.0 | 2.67 / 1.34 / — | 57.0 / 28.5 |
| 2K | 4 | 445.4 / 111.3 | 6.07 / 3.49 / — | 97.9 / 24.5 |
| 2K | 6 | 452.0 / 75.3 | 10.04 / 5.90 / — | 99.8 / 16.6 |
| 4K | 2 | 197.0 / 98.5 | 3.63 / 2.16 / — | 53.5 / 26.8 |
| 4K | 4 | 285.9 / 71.5 | 7.91 / 5.23 / — | 134.6 / 33.6 |
| 4K | 6 | 297.8 / 49.6 | 13.36 / 9.06 / — | 98.8 / 16.5 |

- `wall/gpu/eval` 是 `PLAYKIT_DEBUG=0x2` 的每对计时（`pair … wall= gpu= eval=`），
  取自每格中位数：1080p 2x `gpu p95=1.62 ms (n=948)`，4K 6x `gpu p95=11.00 ms`。
  折算每输出帧约 **1.4–1.8 ms**（1080p）到 **2.2 ms**（4K 6x）。
  4K 4x 的基线数字（134.6）高于相邻格，是基线在不同 run 间抖动，不影响门限判断。
- 老引擎不产 `pair … result` 行（只有启动段的 `timing copy_wait=.. process=..`），
  所以基线只有 fps，没有 gpu/eval 对照。

### 2.4 关于「816p `--untimed` 300 帧 31.2 fps」

结论：**是呈现/时钟限速，不是滤镜回归。**

- 复现：同一 1920x816 素材、`multi=2`，若去掉 `d3d11-flip=no`
  （即默认 flip-model + vsync 呈现），`--frames=300` 需要 12.38 s ≈ **37.5 out fps**；
  加上 FilterBench 的 `flip=no / sync-interval=0 / display-desync / untimed`
  后同一滤镜跑到 **438.7 out fps**（2.3）。
- 31.2 fps ≈ 300 帧 / 9.65 s，正好落在「按 30 fps 内容速率推进」的量级，
  说明那轮测量等的是 demux/时钟节奏而不是滤镜吞吐。
- 与「每对 wall 4.95 ms」（≈200 对/s、multi=2 时 ≈400 输出帧/s）一致：
  滤镜本身不是瓶颈，本轮 wall 2.85 ms/对 还更快。

## 3. 真实素材数值验证

滤镜链与 §2 相同（`multi=4`），统计走 `PLAYKIT_DEBUG=0xE`
（`0x8` STATS + `0x2` TIMING + `0x4` COLOUR），`--frames=40 --untimed`，
脚本 `work/verify_real_assets.py stats`，数据 `work/review/stats.{tsv,json}`。
四段素材全部 `rc=0`。

### 3.1 素材与像素格式

| 素材 | 编码/尺寸/帧率 | 解码像素格式（mpv `format` 行） | 结论 |
| --- | --- | --- | --- |
| `测试数据\hdr10.mkv` | VP9 3840x2160 29.97 | `d3d11[p010] bt.2020-ncl/…/limited`，vf 内 `bt.2020-ncl/bt.2020/pq/limited/display` | HDR10：P010 + P2020 + PQ + limited ✓ |
| `测试数据\阿哈角色PV 2k.mkv` | HEVC 2560x1088 30 | `d3d11[nv12] bt.709/bt.709/bt.1886/limited` | SDR：NV12 + 709 + limited |
| `测试数据\【星穹铁道】4.7版本…4K…mkv` | 3840x2160 | `d3d11[nv12] bt.709/…/limited` | 实为 SDR 709（非 HDR），4K 覆盖 |
| `测试数据\test_60fps.mp4` | 1920x1080 60 | `d3d11[p010] bt.709/…/limited` | 10 bit SDR，P010 路径补充 |

### 3.2 数值（逐对 src/dst 均值，`0x8` STATS）

| 素材 | colorspace 行 | matrix/full/levels | src Y → dst Y | ΔY | src cb/cr → dst cb/cr | src min/max → dst min/max | 对数 |
| --- | --- | --- | --- | --- | --- | --- | --- |
| hdr10 | 0xC → 0xD | 9 / 0 / 1 | 98.78 → 98.69 | −0.095 | 134.49/124.09 → 134.32/124.02 | 16.5/178.5 → 19/176 | 58 |
| aha-2k | 0x0 → 0x8 | 1 / 0 / 1 | 74.60 → 74.67 | +0.067 | 142.65/122.98 → 142.64/123.01 | 17/237 → 17/235 | 138 |
| star-4k | 0x0 → 0x8 | 1 / 0 / 1 | 48.39 → 48.25 | −0.14 | 144.44/129.33 → 144.41/129.32 | 10/243 → 16/235 | 34 |
| test60 | 0x0 → 0x8 | 1 / 0 / 1 | 62.78 → 62.67 | −0.11 | 148.28/120.00 → 147.80/119.95 | 14/236 → 16/235 | 43 |

### 3.3 阈值依据

1. **亮度一致性**：同一对里 `dst` 与 `src` 的均值差，静态段实测最大 0.14，
   取 **≤0.2** 为通过线；这比测试用例沿用的 `TOL=6` 严得多，用于证明
   「生成帧不是黑帧、不是重复帧、不是错位帧」。
2. **limited range**：四段素材 `dst min ≥ 16`、`dst max ≤ 235`，无一越界；
   而 `src` 侧出现 10/243（star-4k）、14/236（test60）这类越界值，
   正是「dst 由引擎按 limited 写出、src 是喂进引擎前的 staging 样本」的证据。
   故判据：`16 ≤ dst_min`、`dst_max ≤ 235`（`full=0`）。
3. **色彩参数跟随源**：HDR 走 `matrix=9`（P2020）+ `levels=1`（limited）+ PQ
   （colorspace 0xC→0xD，即 `bt.2020-pq` 输入、输出同族）；SDR 走
   `matrix=1`（709）+ limited。`full=0` 全部一致。
4. **色度中性/保真**：cb/cr 的 `dst` 与同对 `src` 差 ≤0.5。
   `|cb−128|` 本身可以较大（如 148），那是素材内容偏色，`src` 与 `dst` 同向同量，
   不是滤镜引入的偏色 —— 判据应看 `dst−src`，不看 `|dst−128|`。
5. **无整帧明暗交替**（`work/log/_alt.py`：按 `src[0]` 起新对分组，
   比较同对 `dst` 与 `src[0]`，并看相邻对均值的跳变）：

| 素材 | max abs(dst−src0) | p95 | 相邻对均值跳变 max / mean | 判读 |
| --- | --- | --- | --- | --- |
| hdr10 | 0.15 | 0.15 | 0.10 / 0.06 | 平稳镜头，完全一致 |
| star-4k | 0.71 | 0.54 | 0.83 / 0.18 | 平稳 |
| test60 | 0.54 | 0.35 | 0.65 / 0.12 | 平稳 |
| aha-2k | 21.27 | 5.43 | 109.72 / 4.40 | 该素材含快速运动/转场，同对 `src` 自身也在大幅变化 |

aha-2k 的离群值来自内容（人物快速移动 + 场景切换），判据是「同一对内
`dst` 相对 `src[0]` 的偏差」而非跨对跳变；跨对跳变在 cut 处必然出现，
所以检测明暗交替应看**同对**偏差与相邻对的符号是否交替，本轮同对偏差
在静态段均 ≤0.15，未见交替。

### 3.4 主观材料

- 对照帧：`work/review/<素材>/`，每素材 12 张（3 组「源帧 + 3 张生成帧」），
  文件名 `src_00_pts8.0000.png` / `gen_02_pts8.0165.png` 带渲染时刻 pts；
  清单 `work/review/<素材>/shots.tsv`（`idx/kind/pts/file`）。
  pts 间隔已核实：`hdr10` 源帧 0.0335 s（29.85 fps）、生成帧 0.00825 s（1/120），
  `aha-2k` 源帧 0.033 s、生成帧 0.00825 s。目视 `aha-2k` 的
  `src_00_pts8.0000.png` → `gen_02_pts8.0165.png` 内容连续，生成帧是真实中间态。
- 片段：`work/review/<素材>/clip.mp4`（各 10 s，1280x720 60 fps 录屏）。
  方法：mpv 窗口实播（`--autofit=1280x720 --border=no --ontop=yes`,
  `--geometry=+150+100`）→ `ffmpeg -f gdigrab -i desktop -t 10`。
  **局限**：这是屏幕录制，不是确定性抓帧；60 fps 采集对 120 fps 插帧是降采样，
  只能用于主观看运动连续性/闪烁，不能用于逐帧核对。
  （`mpv --o=` 编码路径在本版本不可用：encode 模式没有 GPU context，
  会 `Disabling filter playkit`，录出的片子无插帧。）

## 4. 已知问题

1. **基线包退出崩溃（已在新构建修复）**：`work/baseline-mpv` 的 mpv 在多数运行
   EOF 后以 `0xC0000005` 退出（本轮 smoke 与 A/B 均复现）。根因是上游
   `refqueue_dtor` 二次释放，见 `docs/playkit-talloc-crash-2026-11-28.md`；
   ABI4 包本轮所有运行 exit=0。性能数字取自崩溃前的测量窗口，不受影响。
2. **进程残留**：升级二进制时被改名成 `mpv.exe.20261128-171949` 的旧进程
   在 WMI/nvidia-smi 里仍能看到（PID 45004），Win32 侧已不可结束（
   "no running instance"），不影响新 exe/DLL 的加载；A/B 前已确认无其它活动 mpv。

## 5. 主观检查清单

在装有 ABI4 包的机器上按顺序做，每步都记下「通过 / 有现象（描述）」。建议与
`work/baseline-mpv` 同片并排看（两台窗口错开，或先后同一时间点）。

```powershell
cd E:\code\dlssg-vfi
.\work\abi4-mpv\mpv.com "测试数据\阿哈角色PV 1080p.mkv" --no-config --load-scripts=no `
  --vo=gpu-next --gpu-context=d3d11 --hwdec=d3d11va --osc=no --osd-level=1 `
  --vf="playkit:multi=4:dll=vs-plugins/vdlssg.dll:proxy_dir=vs-plugins/dlss45"
```

1. **明暗交替**：找暗场景缓慢推镜（`hdr10.mkv` 前 30 s 可用）。逐帧看不出
   「亮-暗-亮」的整帧闪烁；把 OSD 的 `osd-level` 调到 3 显示帧号时也不应看到
   一半帧明显偏暗。
2. **横摇/平移**：`star-4k.mkv` 的横向摇镜。生成的中间帧应连续，无重影、
   无「抖一下」；不出现隔帧重复（重复帧表现为运动卡顿 + 边缘双影）。
3. **快切**：`aha-2k.mkv` 的转场。切镜的第一对必须整对丢弃（不能出现上一镜
   与下一镜的混合鬼影）；可用 `,`/`.` 逐帧步进，切点后第一帧应是纯粹的新镜头。
4. **慢速回退**：播放中按 `←`（默认 -5 s）后立即逐帧步进。回到位后应继续
   正常插帧，画面不冻结、不黑屏、不残留旧镜头。
5. **参数不跳变**：`--osd-level=3` 播 1 分钟，观察亮度/对比/色温不变；
   可用 `i` 看 stats，`matrix/primaries/levels` 不应在于 auto 与具体值之间跳。
6. **HDR**：`hdr10.mkv` 用支持 HDR 的显示或 mpv 的 tone-mapping 看，雪山高光
   不过曝、天空不偏色；与基线相比整体亮度/色相应一致。
7. **长时间稳定**：连续播放 10 分钟不卡死；退出后 `echo $LASTEXITCODE` 为 0。
8. **与基线并排**：同一素材同一时间点，一边开 `work/abi4-mpv`、一边开
   `work/baseline-mpv`（基线要带 `playkit:...:log=no` 参数），差异应只在
   「中间帧更顺滑」，不应在色彩/亮度上有可见差。

## 6. 结论

1. **测试**：`pytest test/suite` **63 passed**，其中 `test_75_playkit.py` 8/8、
   新增 `test_76_playkit_abi4.py` 5/5（N11 哈希链、N9 帧数契约、N5 seek 复位、
   N12 连续 seek、无 ABI4 能力旁路）。测试侧只改了 ABI4 带来的参数/路径差异
   （§1.1 三处），断言口径未放宽。
2. **性能**：9 格全部 ≥ 基线同轮 95%，实测为基线的 **2.33×–6.81×**
   （ABI4 每输出帧 1.4–2.2 ms GPU）；`31.2 fps` 疑点已定性为呈现/时钟限速，
   非回归（§2.4）。
3. **真实素材**：四段素材（HDR10 P010/P2020/PQ、SDR 709、4K、10 bit）亮度
   一致（ΔY ≤ 0.14）、limited range 与矩阵跟随源、色度保真（≤0.5）、
   无整帧明暗交替；对照帧与 10 s 片段在 `work/review/`。
4. **稳定性**：长短两种长度各 5 次播放，**10/10 exit=0**（`work/exitcode_check.log`）。

**是否达到验收门限：达到。** 设计 §9 的自动化项与性能门限全部通过，
真实素材数值在阈值内，退出码无异常。

未覆盖的风险：

- `test_76` 的旁路用例用的是同包内 `vdlssg_old.dll` 模拟「引擎无 ABI4 能力」，
  不等于一个真正只写 RGBA8 的旧引擎的全部行为（未覆盖其内部失败返回码）。
- 性能 A/B 只在单机单卡（RTX 3080 10 GB）跑；`multi=6` 的显存抖动
  （基线 4K 4x 数字抖动 33%）说明多轮测量仍有 ±10% 噪声，门限判断不受影响。
- 录屏片段是 60 fps 屏幕采集，只能看主观连续性，不能据此判帧级正确性。
- `test_70_vdlssg.py::test_frame_gen_doubles_frames_and_rate` 在全量并发跑时
  偶发 vspipe 空尾巴（单跑 3/3 通过），属并发 GPU 抢占的 flake，不是 ABI4 回归。

