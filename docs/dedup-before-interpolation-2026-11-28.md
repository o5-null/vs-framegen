# 补帧前的"去重"：vsfg 现状、为什么现在的实现不够、三条可选路线（2026-11-28）

用户提出（原文）：「现在 vsfg 好像没有这种去重逻辑，联网搜索帮助」，并附一段说明：
光流/`AI` 补帧依赖相邻两帧位移，源含重复帧（`A-A-B`）时算法认为 `A→A` 静止、`A→B` 剧烈位移，
补帧出现"慢-快-慢"抽搐；删掉多余的 `A` 变成 `A-B` 后就能平滑生成过渡帧。

## 一、结论

1. **检测有，删帧没有。** `duplicate_threshold`（默认 0.005）已经在四个 DLL 里：命中即
   `copyFrameWithProps` 整组复制、跳过引擎（`fg_filter.cpp:328-346`，`_DLSSGFallback=4`、
   `_DLSSGDuplicate=1`）。它是"省 GPU + 保时长"，不是截图说的"去重"。
2. **截图描述的抽搐，当前实现并没有消除。** 重复对不生成任何中间帧，A→B 的全部位移被压进
   重复对**之后**的那半个窗口，节奏恒为"停 k−1 格、动 1 格"（k = 一拍几）。`multi` 只提高
   平滑度，不改变这个比例。量化见第三节。
3. **真正的去重必然改时间轴**：删掉重复帧后必须同时降 `fps`（或走 VFR），否则动作整体加速
   k 倍。`fg_create.cpp` 的输出帧数是 init 时定死的 `vi.numFrames * multi`
   （`fg_create.cpp:274`），所以"删帧"在本插件模型里无法表达；这不是漏做。
4. 业界同样分裂：SVP 的去重只支持"每隔一帧重复"这一最简单情形；SVFI 有 4 档去重但明确
   警告长番剧慎用；RIFE 的 `--skip` 是"剪短视频"，社区提的 `absorb` 方案至今未实现。

## 二、vsfg 现在到底做了什么

| 位置 | 行为 |
|---|---|
| `fg_filter.cpp:184-185` | `duplicate = blockMax < duplicate_threshold`（32px 块内亮度最大绝对差） |
| `fg_filter.cpp:328-346` | 命中：`makeHold()` → `copyFrameWithProps(a)`，**每个 slot 都复制 a**，不请求引擎 |
| `fg_props.cpp:17-45` | `applyTimelineProps` 逐 slot 写 `_DurationNum/_DurationDen`、`_AbsoluteTime` |
| `fg_props.cpp:69-79` | `markFrame()` 写 `_DLSSGFallback=4`、`_DLSSGDuplicate=1` |
| `vdlssg-plugin.md:7` | 设计口径写死为"重复帧整组复制" |

即：时长完全正确（重复帧该占多久就占多久），代价是那段时长内**一点运动都没有**，
而位移全堆在紧邻的下一对里。

## 三、一拍二的输出节奏（multi=6，24 fps 源，A A B B）

| 输出帧 | 来源 | 画面 |
|---|---|---|
| 0–5 | 对 (A,A) 判重复 | 6 张 A |
| 6–11 | 对 (A,B) | A、1/6、2/6、3/6、4/6、5/6 |
| 12–17 | 对 (B,B) 判重复 | 6 张 B |
| 18–23 | 对 (B,C) | B、1/6 … 5/6 |

4 张原画 / 6 fps 内容 → 每张原画的 83.3 ms 里，前 41.7 ms 完全静止，后 41.7 ms 走完 100% 位移。
观感就是"停一下、窜一下"。真正的 6 fps 内容在 48 fps 输出下应有 3 个等距中间帧
（25% / 50% / 75%），而这里只有一个 50%，且位置偏后。

## 四、业界对照

- **SVP**：官方论坛（`svp-team.com/forum/viewtopic.php?id=6598`，2022-04）开发者 Chainik 原话：
  duplicate frames removal "is only for the simplest case now, when every other frame is a duplicate"。
- **SVFI / Squirrel-RIFE**：4 档去重（on twos/threes、first-order、forward dedup、时空重采样），
  官方文档同时警告"长番剧建议用 TruMotion 或干脆别开去重"（`doc.svfi.group/en/pages/vfi-settings`）；
  阈值分档（动漫 0.8、实拍 0.1–0.01）出自第三方教程（CSDN `160764313`），不是官方口径。
- **RIFE issue #207**（`hzwer/ECCV2022-RIFE#207`）：`--skip` 的效果是"删掉重复帧后视频变短"；
  用户提的 `absorb`（保留时长、把插值帧塞进重复帧的位置）从未实现。这正好说明本插件的
  "整组复制"是社区默认行为，不是缺陷。
- **ffmpeg**：`mpdecimate` + `setpts=N/FRAME_RATE/TB`，同样要显式重算时间戳。

## 五、三条路线

### A. 上游去重 + 提高 `multi`（SVFI 路线，最干净）✅ 已落地为 `k7sfunc.DEDUP`
在 `k7sfunc` 加一级 `DEDUP`（判重删帧 + 按删帧比例改 `fps` / 写 `_Duration`），
12 fps 的番剧再用 `multi=4` 补到 48 fps。实现见第六节。
- 收益：位移铺满整个窗口，节奏真正均匀；参数与插件解耦，可以只对番剧开。
- 代价：帧数与 `_AbsoluteTime` 全部重写；切镜边界要跟着走；一拍二/一拍三混合的镜头
  只能整段取一个假设（自适应去重本身就是个研究题）。
- 成本：48 fps 输出下从 24 次评估/秒变 36 次/秒（+50%）。1080p `dlssg` 仍有余量，
  4K `dlssg` 会从 1.1× 余量掉到不够。

### B. 插件内 `absorb`（前视一对）
重复对 (A,A) 的 slot 改成生成 (A,B) 的 1/3、2/3 点，把运动铺开，帧数与时长都不变。
- 收益：不动管线，用户无感。
- 代价：要给 `getFrame` 加一次 `requestFrameFilter(srcA+2)`；DLSS-G / VFG 的
  "上一对"缓存按 `pairIndex` 顺序假设，送 (A,B) 的帧在时间上早于 A 会让时序平滑错位；
  输出会"提前看到"最多一个源帧。风险集中在缓存与引擎时序，需要 A/B 实测。

### C. 维持现状，只改默认值与文档
把"重复帧整组复制（保时长、不铺运动）"写进 README 的 `duplicate_threshold` 说明，
并注明它**不解决**一拍几的节奏问题、要解决请走 A。
- 收益：零风险。
- 代价：番剧用户的观感问题照旧。

## 六、已落地：k7sfunc 的 `DEDUP`（2026-11-29）

`k7sfunc/src/k7sfunc/mod_dedup.py`（新建，`__init__.py` 已导出）。定位是**离线路径**的去重，
补上"插件因为 mpv 桥不能删帧"这个缺口；播放时仍然只有插件的 `duplicate_threshold`。

签名：`DEDUP(input, threshold=0.005, mode=1, sample_step=4, log=False)`

| 项 | 行为 |
|---|---|
| 判据 | 与插件 `measureScene()` 的 `blockMax` 同口径：`sample_step=4` 点采样 → 缩到 1/4 → 灰度 → 逐帧最大绝对差 < `threshold` |
| 上游切镜 | 帧属性 `_SceneChangeNext=1` 的边界强制不算重复 |
| `mode=1` | 按保留比例缩放 fps（`24 × 4/8 = 12`），总时长不变；接补帧插件用这个 |
| `mode=2` | fps 不动，逐帧写 `_DurationNum/_DurationDen`（VFR）；只有读 `_Duration` 的下游才准 |
| mpv 链路 | `input.num_frames > 1e6`（mpv 报 `INT_MAX/16`）直接 `vs.Error`，不给错位的机会 |
| 整片静止 | 保留帧不足 2 张时原样返回，不把片子删成一张 |

**实测（1080p PNG 序列 40 帧，`.venv` R74 + 单线程 vspipe 路径）**

| 场景 | 结果 |
|---|---|
| 纯解码 | 1.28 s / 20 帧 = 63.9 ms/帧 |
| 解码 + 点采样缩小到 480×270 | 66.1 ms/帧（增量 +2.2 ms） |
| 纯 numpy 判重 | 0.076 ms/帧 |
| 判重自身占总开销 | **0.11%** |
| 一拍二还原（40 帧 → 复制成 120 帧 @48 fps 再 `DEDUP`） | 输出 **40 帧 @16 fps**，还原率 **100%** |

结论：**判重本身的开销可以忽略**，成本全在"为了判重必须完整解码一遍"。
插件的 `duplicate_threshold` 之所以免费，是因为它本来就要解码那两帧；
离线去重的代价是解码时间约翻倍（判重一遍 + 输出一遍），这也是把 `DEDUP`
放上游而不是塞进插件的唯一实质理由——与"减少一级滤镜"的直觉相反。

`mode=1` 下 fps 会按保留比例缩放：实测 120 帧 @48 fps 一拍二 → 40 帧 @**16 fps**
（`48 × 40/120`），即回到源内容本身的 16 fps 节奏；再接 `multi=3` 就是平滑的 48 fps。
一拍三同样精确（30 帧 @72 → 10 帧 @24，逐帧像素与原画完全一致），
所以"降帧率再补帧"这条路对一拍二/一拍三都能自动还原，不需要用户声明一拍几。

用例见 `test/suite/cases/test_80_k7.py` 的 `test_dedup_*` 四条（删帧、VFR、保切镜、拒流式输入）。

## 七、怎么验证（现成工具）

- `bench/src/verify_real_plugin.py`：跑真插件统计 `_DLSSGFallback` 密度，先量出一条番剧
  的重复帧占比，再判断值不值得走去重。
- `bench/src/verify_cut_detect.py`：合成片源（可拼 A-A-B / A-A-A-B 段）逐边界对照。
- `bench/src/mpv_smoke.py`：部署后 mpv 冒烟。
- 现有口径：`docs/scene-detect-hog-2026-11-27.md` 的分档（重复帧 0、近重复 0.0011、
  最静正常运动 0.027 以上）说明 0.005 的分离度充足，没必要再调阈值。
 


## 八、后续（2026-12-10）：检测移出插件；去重改为节奏检测，不删帧也不 hold

本文件第六节之前的 `DEDUP` 是离线删帧路线（会改时间轴）。插件内的 `duplicate_threshold`
一直是"整组复制、保时长"。这一轮按用户要求把检测整体移出 vsfg：

- **切镜**：`k7f.GPU_SCENE(clip, scene_threshold)` → `vsgpucopy.Scene`，在显存里测相邻两帧的
  方向直方图距离，写 `_SceneChangeNext`；插件只读属性，不再自己测。
- **节奏**：`k7f.GPU_CADENCE(clip, cadence_threshold)` → `vsgpucopy.Cadence`，标出
  `_CadenceStart`（组首）/`_CadenceRun`（组长度 1..3），即一拍二 / 一拍三。
  实际处理就是“去重 + 拉长插值 + 复制保帧率”：
  1. 组 `[g, g+k-1]` 内只保留 g，重复的 k-1 帧概念上删掉；
  2. 用 `g → g+k` 这个大区间按 `multi` 个位置切分，第 p 个位置 `t = p/multi`；
  3. 每个位置重复 k 次，所以输出帧数仍是 `N × multi`、时长和帧率都不变。

  对输出帧号 n：`j = n - g*multi`，`p = ⌊j/k⌋`；`p=0` 输出 g，否则输出第 p 个插值帧。
  例（源 `A A B B C C`，multi=2）：`A A i(.5) i(.5) B B j(.5) j(.5) C …`，
  不再是原来的 `A A A A B B`（停两格、动一格）。
- **去重/删帧不做**：不删帧（mpv 的 `vf=vapoursynth` 输入长度未知，删帧会错位），
  也不再让插件以 `duplicate_threshold` 整组复制；驻留模板传 `duplicate=0` 关闭它。
- 两个公用函数由 `.vpy` 显式调用，`FRAMEGEN_VPY` 不再隐式插入。
- 口径：与插件内建 HOG/blockMax 同一个核与同一份归约；vvfg 旧插件与新插件在合成源上
  10/10 帧字节相同。一拍二合成源上组 `[V,V]` 的 4 个输出由 V 逐步过渡到 H
  （8,224,224 → 54,101,197 → 77,71,149 → 86,43,111）。
- 限制：`k*multi > 8` 时退回逐对插值（引擎只有 8 个输出面）；`vdlssg` 暂未接节奏；
  CPU/非驻留路径仍用插件内建 `scene_threshold` / `duplicate_threshold`。
