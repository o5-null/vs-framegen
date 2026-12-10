# vpy 调试叠加：帧类型 / 切镜 / 去重（2026-12-10）

## 目标

给当前 vk k7 增加一个独立调试函数，在 GPU 全驻留（`Resident=2`）链路里不打断驻留，
直接在帧右上角显示：

- 当前帧是原始帧、真正插出来的帧，还是 hold（切镜/重复/末帧的复制）；
- 切镜状态 `CUT0/1`；
- 去重状态 `DUP0/1`。

## 用法

`k7sfunc/src/k7sfunc/mod_vpy.py` 新增公开函数：

```python
VPY_DEBUG_OVERLAY(input, *, scale=None, alignment=9)
```

`MEMC_VFG_NV.vpy` / `MEMC_DLSSG_NV.vpy` 里新增开关，默认关闭：

```python
Debug = False
...
out = core.std.GPUDownload(out) if Resident == 1 else out
out = k7f.VPY_DEBUG_OVERLAY(out) if Debug else out
out.set_output()
```

调试时把 `Debug` 改 `True` 即可。放在链尾回读之后：

- `Resident=1`：已经是 CPU 帧，叠加不会重复上传；
- `Resident=2`：仍是 GPU 帧，`text.Text` 直接画，不触发 `GPUDownload`。

## 标签

第一行：

| 标签 | 含义 | 属性 |
| --- | --- | --- |
| `SRC` | 原始源帧 | `_DLSSGGenerated=0` |
| `GEN` | 真正由引擎插出来的帧 | `_DLSSGGenerated=1` 且 `_DLSSGFallback=0` |
| `HOLD` | 复制/保持帧（切镜、重复、末帧、抑制） | `_DLSSGGenerated=1` 且 `_DLSSGFallback≠0` |
| `???` | 帧上没有这些属性 | — |

第二行 `CUT0/1` 读 `_DLSSGSceneCut`，`DUP0/1` 读 `_DLSSGDuplicate`；属性缺失显示 `?`。

## 实现

- 状态只有 `3 × 2 × 2 = 12` 种，预先建 12 个固定文字的 `core.text.Text` 节点，再用
  `core.std.FrameEval(input, pick, prop_src=[input])` 按当前帧属性选一个。
  不在回调里逐帧新建节点，避免节点缓存增长。
- `core.text.Text` 在 R82 注册为 `vnode:all`，接受显存帧、输出仍是显存帧，输出仍是 GPU 帧。
  实测 1080p 约 1.0–1.4 ms/帧。
- `scale=None` 按帧高自动选：`max(2, min(6, round(height / 360)))`，1080p → 3，2160p → 6。
- `alignment=9` 是右上角（VapourSynth 九宫格 1..9）。
- 标签只用 ASCII：`std.Text` 的内置字体只有 Latin-1，中文会按 UTF-8 字节画成乱码。
  要中文得换带字体渲染的 text/subtitle 插件。

## 验证

1. 合成 1920×1080 YUV420P10，逐帧写不同的 `_DLSSG*` 属性：
   - CPU 与 GPU 叠加结果逐像素 `diff 0`；
   - GPU 输出 `gpu_resident=True`，属性保留；
   - 缺属性不抛错，显示 `???`；
   - 1080p 约 1.30 ms/帧（CPU）、1.13 ms/帧（GPU）。
2. 状态映射与直接 `text.Text` 逐像素一致：
   - `fallback=4, dup=1` → `HOLD / CUT0 DUP1`；
   - `fallback=1, cut=1` → `HOLD / CUT1 DUP0`；
   - `fallback=0` → `GEN / CUT0 DUP0`。
3. `Resident=2` 的 vpy 端到端（resident Python + VFG）：
   - 输出 640×360 @48fps，GPU 帧 `True`；
   - `Debug=True` 右上角文字区域 596 个亮像素；`Debug=False` 为 0。
4. 真实 mpv interop（`ah_1080p10.mkv`，12 帧，`vo=gpu-next` + Vulkan）：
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

- `k7sfunc/src/k7sfunc/mod_vpy.py`：新增 `VPY_DEBUG_OVERLAY`、`_debug_flag`、
  `_debug_label`、`_debug_kind`，并加入 `__all__`。
- 上述 4 组模板：新增 `Debug` 开关、链尾调用、`scene_threshold` 修正。
- `k7sfunc-wiki/4_FrameGen_GPU驻留.md`：新增第 9 节「调试叠加」。
- `k7sfunc-wiki/3_K7sfunc.md`：函数表补 `VPY_DEBUG_OVERLAY`。
- 安装副本同步：`vk-interop/dev/mpv-playkit-resident/Lib/site-packages/k7sfunc/mod_vpy.py`、
  `dev/mpv/Lib/site-packages/k7sfunc/mod_vpy.py`。

## 提交

- `k7sfunc`：`9adec79 feat(resident): 新增 VPY_DEBUG_OVERLAY，模板可开帧右上角调试叠加`
- 主仓库 / wiki 的模板与文档改动已随 17:22 的节奏检测提交进入
  `050f1a1` / `af81fa2`（同一工作树，非本会话单独提交）。

## 已知限制

- 只认 `_DLSSG*` 属性；其他引擎（如 AJI）没有这些属性时显示 `???`。
- 中文标签不支持；需要中文得另装字体渲染插件。
- 调试用，默认关闭；打开后每帧约 +1 ms（1080p）。
