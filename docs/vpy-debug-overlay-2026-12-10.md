# vpy 调试叠加：帧类型 / 切镜 / 节奏（2026-12-10）

## 目标

给当前 vk k7 增加一个独立调试函数，在 GPU 全驻留（`Resident=2`）链路里不打断驻留，
直接在帧右上角显示：

- 当前帧是原始帧、真正插出来的帧、hold，还是旧内建去重的复制帧；
- 切镜累计 `CUT{n}`（`n` 是上次 seek 后切镜点数量）；
- 节奏组长度 `RUN1/2/3`（`1` 不在组内，`2/3` 一拍二 / 一拍三）。

去重已经全部并入节奏组，不再作为独立阶段；`DUP` 只是旧内建去重路径的帧类型。

## 用法

`k7sfunc/src/k7sfunc/mod_vpy.py` 新增公开函数：

```python
VPY_DEBUG_OVERLAY(input, *, scale=None, alignment=9, colors=None, gpu=None)
```

`MEMC_VFG_NV.vpy` / `MEMC_DLSSG_NV.vpy` 里新增开关，默认关闭：

```python
Debug = False
DebugColors = None
...
out = core.std.GPUDownload(out) if Resident == 1 else out
out = k7f.VPY_DEBUG_OVERLAY(
    out, colors=DebugColors, gpu=bool(Resident == 2),
) if Debug else out
out.set_output()
```

调试时把 `Debug` 改 `True`。放在链尾回读之后：

- `Resident=1`：已经是 CPU 帧，叠加不会重复上传；
- `Resident=2`：仍是 GPU 帧，直接画，不触发 `GPUDownload`。

当前 resident `MEMC_VFG_NV.vpy` 已被改成调试叠加**常开**（没有 `Debug` 这一行），
本会话保留了这个改动；不需要时把调用改回 `if Debug else out` 或注释掉。

## 标签

第一行是帧类型：

| 标签 | 含义 | 属性 |
| --- | --- | --- |
| `SRC` | 原始源帧 | `_DLSSGGenerated=0` |
| `GEN` | 真正由引擎插出来的帧 | `_DLSSGGenerated=1` 且 `_DLSSGFallback=0` |
| `HOLD` | 切镜 / 末帧 / 抑制的复制帧 | `_DLSSGGenerated=1` 且 `_DLSSGFallback` 为 1/2/3 |
| `DUP` | 旧内建去重的复制帧（仅非驻留） | `_DLSSGGenerated=1` 且 `_DLSSGFallback=4` |
| `???` | 帧上没有这些属性 | — |

第二行：

- `CUT0/1` 读 `_DLSSGSceneCut`；
- `RUN1/2/3` 读 `_CadenceRun`，`1` = 不在节奏组，`2/3` = 一拍二 / 一拍三；
- 属性缺失显示 `?`。

驻留时 `GPU_CADENCE` 已经打上 `_CadenceStart/_CadenceRun`，`DUP` 不会出现，直接看
`RUN2/3`；`DUP` 只在 `Resident=0` 的旧内建去重路径出现。

## 实现

- 状态只有 `4 × 2 × 3 = 24` 种，预先建 24 个固定文字的 `core.text.Text` 节点，再用
  `core.std.FrameEval(input, _pick, prop_src=[input])` 按当前帧属性选一个。
  不在回调里逐帧新建节点，避免节点缓存增长。
- `_pick(n, f)` 的参数名必须是 `f`：`FrameEval` 用关键字 `f=` 调用，写成 `frame`
  会 `TypeError`。
- `_debug_kind` 用 `_debug_int` 读 `_DLSSGFallback`（不能用 `_debug_flag`，否则 4 会被
  归一成 1，`DUP` 永远不出现）。
- `core.text.Text` 在 R82 注册为 `vnode:all`，接受显存帧、输出仍是 GPU 帧；
  实测 1080p 约 1.0–1.4 ms/帧。
- `scale=None` 按帧高自动选：`max(2, min(6, round(height / 360)))`，1080p → 3，2160p → 6。
- `alignment=9` 是右上角（VapourSynth 九宫格 1..9）。
- 标签只用 ASCII：`std.Text` 的内置字体只有 Latin-1，中文会按 UTF-8 字节画成乱码。
  要中文得换带字体渲染的 text/subtitle 插件。

## 去重 → 节奏

驻留链路不再把 `Dup` 当成「重复帧阈值」直接塞给插件，而是：

```python
clip = k7f.GPU_CADENCE(clip, cadence_threshold=Dup, script_file=__file__) if Resident else clip
out = k7f.FRAMEGEN_VPY(..., duplicate=0, cadence=Dup)
```

- `Dup` 现在是节奏阈值，驻留时传给 `GPU_CADENCE`，由它在显存上标 `_CadenceStart/_CadenceRun`；
- `duplicate=0` 关掉插件旧的重复帧测量；
- 非驻留时同一个 `Dup` 由插件内建的 cadence 检测使用，`duplicate_threshold` 只是旧名。

## 验证

1. 合成 1920×1080 YUV420P10，逐帧写不同的 `_DLSSG*` / `_CadenceRun` 属性：
   - CPU 与 GPU 叠加结果逐像素 `diff 0`；
   - GPU 输出 `gpu_resident=True`，属性保留；
   - 缺属性不抛错，显示 `??? / CUT? RUN?`；
   - 1080p 约 1.30 ms/帧（CPU）、1.13 ms/帧（GPU）。
2. 状态映射与直接 `text.Text` 逐像素一致：
   - `generated=0, run=1` → `SRC / CUT0 RUN1`；
   - `generated=1, fallback=0, run=2` → `GEN / CUT0 RUN2`；
   - `generated=1, fallback=1, cut=1, run=1` → `HOLD / CUT1 RUN1`；
   - `generated=1, fallback=4, run=1` → `DUP / CUT0 RUN1`；
   - `generated=1, fallback=3, run=3` → `HOLD / CUT0 RUN3`。
3. kind / run / cut 分别联动与组合共 5 组用例，CPU 叠加、GPU 叠加、直接 `text.Text`
   三者逐像素 `diff 0`。
4. `Resident=2` 的 vpy 端到端（resident Python + VFG）：
   - 输出 640×360 @48fps，GPU 帧 `True`；
   - `Debug=True` 右上角文字区域 584 个亮像素；`Debug=False` 为 0；
   - `Dup=0.02` 时日志显示 `cadence=0.02`，确认阈值已接到 `GPU_CADENCE`。
5. 真实 mpv interop（`ah_1080p10.mkv`，12 帧，`vo=gpu-next` + Vulkan）：
   - 日志出现 `GPU path enabled: 1920x816 10-bit, VO Vulkan device, planes exported by vsxexport`；
   - 无 VFG 报错，`vsxexport` 持续导出平面。

## 顺带修正

所有活动模板里的 `GPU_SCENE(clip, scene=Scene, ...)` 参数名写错（函数签名是
`scene_threshold`），已统一改为：

```python
clip = k7f.GPU_SCENE(clip, scene_threshold=Scene, script_file=__file__)
```

涉及模板：

- `vk-interop/dev/mpv-playkit-resident/portable_config/vs/`（`Resident=2`）
- `dev/mpv/portable_config/vs/`
- `k7sfunc/mpv/portable_config/vs/`
- `vk-interop/playkit-vs82/portable_config/vs/`

## 文件

- `k7sfunc/src/k7sfunc/mod_vpy.py`：`VPY_DEBUG_OVERLAY`、`_debug_flag`、`_debug_int`、
  `_debug_label`、`_debug_kind`、`__all__`；24 个 text 变体，第二行 `CUT/RUN`。
- 上述 4 组模板：`Debug` 开关、链尾调用、`GPU_SCENE` 参数名修正、
  `GPU_CADENCE(cadence_threshold=Dup)`、`Dup` 注释改为节奏阈值。
- `k7sfunc-wiki/4_FrameGen_GPU驻留.md`：第 8/8.1/9 节去重 → 节奏组、`CUT/RUN` 标签。
- `k7sfunc-wiki/4_FrameGen.md`：`Dup`/`cadence_threshold` 与属性说明。
- `k7sfunc-wiki/3_K7sfunc.md`：`duplicate`/`cadence` 参数表。
- 安装副本同步：`vk-interop/dev/mpv-playkit-resident/Lib/site-packages/k7sfunc/mod_vpy.py`、
  `dev/mpv/Lib/site-packages/k7sfunc/mod_vpy.py`。

## 提交

- `k7sfunc`：`674aca4 feat(resident): 驻留不发检测阈值，新增 cadence 参数`（并行节奏提交，
  含本次 `mod_vpy.py` 的 `CUT/RUN`/`DUP` 改动）；`05181ce fix(vpy): Dup 作为节奏阈值传给
  GPU_CADENCE，调试叠加标签改为 CUT/RUN`。
- 主仓库：`1d984b0 fix(vpy): 节奏阈值传给 GPU_CADENCE，调试叠加改为 CUT/RUN`；
  `2e8b054 docs: 调试叠加改为 CUT/RUN，去重并入节奏组`。
- `k7sfunc-wiki`：`6088b9d docs: 去重改为节奏组，调试叠加显示 RUN`；
  `9456d8e docs: 补 cadence 参数与节奏措辞`。
- 未 push GitHub，全部为本地提交。

## 已知限制

- 只认 `_DLSSG*` / `_CadenceRun` 属性；其他引擎（如 AJI）没有这些属性时显示 `???`。
- 中文标签不支持；需要中文得另装字体渲染插件。
- 调试用，默认关闭；打开后每帧约 +1 ms（1080p）。
- `DUP` 在驻留路径不会出现；要看旧内建去重，把 `Resident` 设为 `0`。

## 追加：CUT 累计与背景色（同日）

### 显示

- `CUT{n}`：`n` 是**上次 seek 后**切镜点的累计数量。逐帧正常输出时递增；输出帧号不连续（seek/跳帧）或后退时清零；同一帧号重复请求不重复累加。`CUT0` 表示当前段还没有切镜。
- `RUN1/2/3`：仍来自 `_CadenceRun`，`1` 不在节奏组，`2/3` 一拍二 / 一拍三。
- 背景色：`default` 绿、`cut` 黄、`run1` 绿、`run2` 黄、`run3` 橙；文字始终白色；同一帧多状态优先级 `cut > run3 > run2 > run1 > default`。每个状态只改自己的背景色。

### 用法

```python
DebugColors = None   # 或 {"default":(0,255,0), "cut":(255,255,0), "run1":(0,255,0), "run2":(255,255,0), "run3":(255,165,0)}
...
out = k7f.VPY_DEBUG_OVERLAY(
    out, colors=DebugColors, gpu=bool(Resident == 2),
) if Debug else out
```

- `VPY_DEBUG_OVERLAY(input, *, scale=None, alignment=9, colors=None, gpu=None)`。
- `gpu=None` 自动读第一帧 `gpu_resident`；vpy 里显式传 `bool(Resident == 2)`，避免构图阶段先求值第一帧。
- `colors` 键 `default/cut/run1/run2/run3`，值 RGB 0..255；未知键/非 3 元组 warning 后忽略。
- 当前 resident `MEMC_VFG_NV.vpy` 的调试叠加是常开（该文件没有 `Debug` 开关）；其余 7 个模板是 `Debug = False` + 条件调用。

### 实现

- 黑底 `text.Text` 画彩色盒 + 白字；GRAY 底再画一份做 mask；`Lut` 生成背景/文字 mask 与目标色；两次 `MaskedMerge`（先盒、后文字）。GRAY mask 让 YUV 的 U/V 也按同一形状合并，避免只染 Y。
- 节点按 `(类型, CUT 计数, RUN)` 缓存；每出现新的切镜计数新建一组节点。非整数/未知帧数/无 `GPUUpload` 时退化为只画文字。
- 360 高自动 `scale=2`、1080 高 `scale=3`；测试里统一显式 `scale=3` 对齐参考。

### 验证

- `test_overlay_colors.py`：标签/textdiff 全 0；CUT 跨帧递增，跳到 n20 后从 `CUT1` 重置；绿/黄/橙与自定义蓝/红正确；CPU/GPU 三平面差 ≤1 LSB。
- `test_overlay_formats.py`：RGB24、GRAY10 的 CPU/GPU 逐像素差 0。
- `test_overlay_fallback.py`：缺属性显示 `???` + 默认绿；RGBS 浮点退化为只画文字，不报错。
- `Resident=2` vpy 端到端（vvfg）：输出 16 帧、GPU 帧 `True`、`cadence=0.005`、`_CadenceRun=3`，右上角 ink 3264；RUN3 盒子为橙色。
- 1080p 调试开销：GPU 约 4–10 ms/帧、CPU 约 10–30 ms/帧（随机器负载波动；仅调试用）。640×360 约 1.2 ms/帧。

### 提交

- `k7sfunc`：`0ee8eaa feat(resident): 调试叠加支持 CUT 累计与背景色`
- 主仓库：`21bf991 docs: 调试叠加改为 CUT 累计与背景色`（resident 模板 + 会话文档）
- `k7sfunc-wiki`：`b220c95 docs: 调试叠加 CUT 累计与背景色配置`
- 安装副本已同步：`vk-interop/dev/mpv-playkit-resident/Lib/site-packages/k7sfunc/mod_vpy.py`、`dev/mpv/Lib/site-packages/k7sfunc/mod_vpy.py`，与源文件 hash `AD180F18…` 一致。
- 未 push GitHub；全部本地提交。
