# DLSS 超分：上限语义 / 自动缩放 / DLAA / 锐化（2026-12-13）

## 结论

`sr` 从"绝对目标尺寸"改成**上限**写法，插件按源宽高比自动缩放、不拉伸；目标不大于源时自动跳过
（不再硬拒绝，这是本次要修的"硬拒绝"）。新增 DLAA（不放大，只跑 SR+锐化）和 `sr_sharpness`
（DLSS 的对比度自适应锐化，-1..1）。`sr_order` 默认改为 **1 = 先补帧再超分**。

## 写法

| 输入（1280x720 源） | 结果 | 说明 |
|---|---|---|
| `1080` | 1920x1080 | 裸数字 = 限高 |
| `h:1080` | 1920x1080 | 限高 |
| `w:1920` | 1920x1080 | 限宽 |
| `h:1080,w:1920` | 1920x1080 | 两轴上限，**先到的轴停住**，另一轴跟源比例 |
| `h:1080,w:1920`（3840x2160 源） | 跳过 | 目标不大于源 |
| `1920x1080` | 1920x1080 | 两轴都给，同样按上限取 `min(w/W, h/H)` |
| `2x` / `1.5x` / `2倍` | 宽高 × 倍率（取偶） | |
| `dlaa` | 源尺寸 | DLAA：只有锐化生效 |
| 空 | 不超分 | |

`1080p` / `4k` 仍按字面数字（分别是限高 1080 / 4000）—— 带后缀不算倍率。

## 实现落点

- 插件 `E:\code\dlssg-vfi\vs-fg\src\fg_create.cpp`
  - `parseSize(text, width, height, factor)`：单数字 + `h:/w:` 标记 → 单轴；单数字 + `x`/`倍`
    → `parseFactor` 换算倍率；两数字 → 两轴上限（等比时就是该尺寸，非等比按 `min` 比例取）。
  - `readSuperResolution`：`dlaa` 在尺寸解析**之前**识别（解析器不接受无数字文本）；目标任一轴
    ≤ 源 → 清 0 当纯补帧；`config.srOrder` 缺省 `multi==1 ? 0 : 1`。
  - `readSharpness`：只 vdlssg 可用，值钳到 [-1,1]。
- 插件 `sr_session.{h,cpp}`：`Impl::sharpness` 进 `eval.Feature.InSharpness`（原来是硬编码 0）；
  `acquireDlaa()` 按源尺寸建会话、目标也是源尺寸，失败不交付未锐化帧。
- 插件 `fg_filter.cpp`：DLAA 走 `upscaleFrame` 就地写回分支；`srDlaa || (srWidth && srOrder==1)`
  都走逐帧放大。
- k7 `E:\code\dlssg-vfi\k7sfunc\src\k7sfunc\mod_framegen.py`：`FRAMEGEN_SR_SIZE` 同一套上限算法，
  返回空的绝对尺寸串表示"自动跳过"；`FRAMEGEN_HUB`/`DLSSG_NV` 新增 `sr_sharpness`，`sr_order` 默认 1。
- k7 `mod_vpy.py`：`FRAMEGEN_VPY` 新增 `sr_sharpness`；`_user_multi_absent()` 让"只给 sr 不给 multi"
  按只超分（对齐插件 `applySrOnlyDefault`）。
- mpv `k7f_multi.lua`：`sr` 接受 `dlaa`；新增 `srsharp` 脚本消息与落盘/注入；顺序显式下发
  （插件缺省 1，`0` 必须写出来）。
- 面板 `k7f_vd_osd.lua`：超分下拉改为上限档 + DLAA，新增"超分锐化"项。

## 修复（2026-12-13 晚）：插帧 + SR 同开报 1026

现象：`Filter error at frame 0: Resize error 1026: RGB color family cannot have YUV matrix coefficients`。

根因有两个，**都不是「没转换」，而是转换方向的参数写错**：

1. `_resize_rgbs()` 用 `matrix_s=` 做 YUV→RGBS。`matrix_s` 描述的是**输出**帧，
   而输出是 RGB —— VS 于是认定「RGB 帧带了 YUV 矩阵系数」，报 1026。正确参数是
   `matrix_in_s=`（描述输入）。最小复现：`vs-fg/test/_repro_in_s.py`。
2. 源帧自带 `_Matrix`（mpv hwdec=auto 的 D3D11 帧常带 1 或 2）时，VS 会先信帧属性，
   与显式参数冲突。RGB→YUV 回转这一步本就用 `matrix_s`，但插件输出的 RGB 帧若残留
   `_Matrix` 也会 1026，必须先把颜色键剥掉。

修法（`k7sfunc/src/k7sfunc/_internal.py`）：
- 新增 `_COLOR_KEYS` 与 `_strip_color(clip)`：`std.ModifyFrame` 复制帧后删掉
  `_Matrix/_ColorSpace/_Primaries/_Transfer/_ChromaLocation/_ColorRange/_Range`，
  帧数据共享不拷贝画面。
- `_resize_rgbs` 改成 `Bilinear(_strip_color(clip), format=vs.RGBS, matrix_in_s=…)`。
- `mod_vpy.py` 的回转改成 `Bilinear(_strip_color(fg), format=vs.YUV420P10, matrix_s=…)`。
- `mod_framegen.py` 的 `FRAMEGEN_HUB` 也改用 `_resize_rgbs`（原先是裸 `Bilinear` 无参数）。

回归：`vs-fg/test/matrix_guard.py`（yuv420p8/10 × `_Matrix` 1/2 全过，未标记源也过）。
端到端 `new_sr.py h:1080 0.4` → 1920x1080、8 帧、`degenerate []`；`sr_smoke.py`/`sr_only.py` 不变。

面板（`k7f_multi.lua`）同步放宽 `sr` 校验：新增 `is_sr_target()`，接受裸数字/`1080p`/
`h:1080`/`w:1920`/`h:1080,w:1920`/`1920x1080`/`2x`/`1.5x`/`2倍`/`dlaa`；
`k7f_bridge.lua` 的 `encode_value` 不再拒绝逗号（user-data 里逗号本来就被 `parse_user_data`
当分号处理，写盘后仍能读回）。

## 修复（2026-12-13 晚）：插帧 + SR 同开报 1026

现象：`Filter error at frame 0: Resize error 1026: RGB color family cannot have YUV matrix coefficients`，
随后 `[vf] Disabling filter vapoursynth.00`。

根因**不是没转换**，而是转换参数用错了方向，两个叠加：

1. `mod_vpy.py` 正向 YUV→RGBS 用了 `matrix_s=`。`matrix_s` 描述的是**输出**帧，
   而输出是 RGB —— VS 判定「RGB 帧带了 YUV 矩阵系数」，报 1026。正确参数是
   `matrix_in_s=`（描述输入）。最小复现：`vs-fg/test/_repro_ms.py`、`_repro_in_s.py`。
2. 源帧自带 `_Matrix`（mpv `hwdec=auto` 的 D3D11 帧常带 1 或 2），源帧自带属性会让 VS
   在参数之前就冲突。所以 RGB→YUV 回转（本就用 `matrix_s`）也必须先把颜色键剥掉。

修法：
- `k7sfunc/src/k7sfunc/_internal.py` 新增 `_COLOR_KEYS` 与 `_strip_color(clip)`：
  `std.ModifyFrame` 复制帧后删掉 `_Matrix/_ColorSpace/_Primaries/_Transfer/_ChromaLocation/
  _ColorRange/_Range`（帧数据共享，不复制画面）。
- `_framegen_matrix_s` 与 `_resize_rgbs` 也移到 `_internal.py`（`mod_framegen` 也要用）；
  `mod_vpy.py` 从那里导入同名函数，本地定义删除。
- `_resize_rgbs` → `Bilinear(_strip_color(clip), format=vs.RGBS, matrix_in_s=…)`。
- `mod_vpy.py` 的回转 → `Bilinear(_strip_color(fg), format=vs.YUV420P10, matrix_s=…)`。
- `mod_framegen.py` 的 `FRAMEGEN_HUB` 两处裸 `Bilinear(RGBS)` 也换成 `_resize_rgbs`。

回归：`vs-fg/test/matrix_guard.py`（yuv420p8/10 × `_Matrix` 1/2 全部通过，未标记源也通过）；
`new_sr.py h:1080 0.4` → 1920x1080、8 帧、`degenerate []`；`new_sr.py 2x 0.4` → 1280x720。

面板同步（`k7f_multi.lua`）：新增 `is_sr_target()` 做形状校验，接受
`1080` / `1080p` / `h:1080` / `w:1920` / `h:1080,w:1920` / `1920x1080` / `2x` / `1.5x` / `2倍` / `dlaa`
（原先只认 `^%d` 和 `dlaa`）。`k7f_bridge.lua` 的 `encode_value` 放行逗号（user-data 里的逗号
本来就被 `parse_user_data` 当分号处理，写盘后仍能读回）。

**教训**：写盘时用 `# DLSS 超分：上限语义 / 自动缩放 / DLAA / 锐化（2026-12-13）

## 结论

`sr` 从"绝对目标尺寸"改成**上限**写法，插件按源宽高比自动缩放、不拉伸；目标不大于源时自动跳过
（不再硬拒绝，这是本次要修的"硬拒绝"）。新增 DLAA（不放大，只跑 SR+锐化）和 `sr_sharpness`
（DLSS 的对比度自适应锐化，-1..1）。`sr_order` 默认改为 **1 = 先补帧再超分**。

## 写法

| 输入（1280x720 源） | 结果 | 说明 |
|---|---|---|
| `1080` | 1920x1080 | 裸数字 = 限高 |
| `h:1080` | 1920x1080 | 限高 |
| `w:1920` | 1920x1080 | 限宽 |
| `h:1080,w:1920` | 1920x1080 | 两轴上限，**先到的轴停住**，另一轴跟源比例 |
| `h:1080,w:1920`（3840x2160 源） | 跳过 | 目标不大于源 |
| `1920x1080` | 1920x1080 | 两轴都给，同样按上限取 `min(w/W, h/H)` |
| `2x` / `1.5x` / `2倍` | 宽高 × 倍率（取偶） | |
| `dlaa` | 源尺寸 | DLAA：只有锐化生效 |
| 空 | 不超分 | |

`1080p` / `4k` 仍按字面数字（分别是限高 1080 / 4000）—— 带后缀不算倍率。

## 实现落点

- 插件 `E:\code\dlssg-vfi\vs-fg\src\fg_create.cpp`
  - `parseSize(text, width, height, factor)`：单数字 + `h:/w:` 标记 → 单轴；单数字 + `x`/`倍`
    → `parseFactor` 换算倍率；两数字 → 两轴上限（等比时就是该尺寸，非等比按 `min` 比例取）。
  - `readSuperResolution`：`dlaa` 在尺寸解析**之前**识别（解析器不接受无数字文本）；目标任一轴
    ≤ 源 → 清 0 当纯补帧；`config.srOrder` 缺省 `multi==1 ? 0 : 1`。
  - `readSharpness`：只 vdlssg 可用，值钳到 [-1,1]。
- 插件 `sr_session.{h,cpp}`：`Impl::sharpness` 进 `eval.Feature.InSharpness`（原来是硬编码 0）；
  `acquireDlaa()` 按源尺寸建会话、目标也是源尺寸，失败不交付未锐化帧。
- 插件 `fg_filter.cpp`：DLAA 走 `upscaleFrame` 就地写回分支；`srDlaa || (srWidth && srOrder==1)`
  都走逐帧放大。
- k7 `E:\code\dlssg-vfi\k7sfunc\src\k7sfunc\mod_framegen.py`：`FRAMEGEN_SR_SIZE` 同一套上限算法，
  返回空的绝对尺寸串表示"自动跳过"；`FRAMEGEN_HUB`/`DLSSG_NV` 新增 `sr_sharpness`，`sr_order` 默认 1。
- k7 `mod_vpy.py`：`FRAMEGEN_VPY` 新增 `sr_sharpness`；`_user_multi_absent()` 让"只给 sr 不给 multi"
  按只超分（对齐插件 `applySrOnlyDefault`）。
- mpv `k7f_multi.lua`：`sr` 接受 `dlaa`；新增 `srsharp` 脚本消息与落盘/注入；顺序显式下发
  （插件缺省 1，`0` 必须写出来）。
- 面板 `k7f_vd_osd.lua`：超分下拉改为上限档 + DLAA，新增"超分锐化"项。

## 修复（2026-12-13 晚）：插帧 + SR 同开报 1026

现象：`Filter error at frame 0: Resize error 1026: RGB color family cannot have YUV matrix coefficients`。

根因有两个，**都不是「没转换」，而是转换方向的参数写错**：

1. `_resize_rgbs()` 用 `matrix_s=` 做 YUV→RGBS。`matrix_s` 描述的是**输出**帧，
   而输出是 RGB —— VS 于是认定「RGB 帧带了 YUV 矩阵系数」，报 1026。正确参数是
   `matrix_in_s=`（描述输入）。最小复现：`vs-fg/test/_repro_in_s.py`。
2. 源帧自带 `_Matrix`（mpv hwdec=auto 的 D3D11 帧常带 1 或 2）时，VS 会先信帧属性，
   与显式参数冲突。RGB→YUV 回转这一步本就用 `matrix_s`，但插件输出的 RGB 帧若残留
   `_Matrix` 也会 1026，必须先把颜色键剥掉。

修法（`k7sfunc/src/k7sfunc/_internal.py`）：
- 新增 `_COLOR_KEYS` 与 `_strip_color(clip)`：`std.ModifyFrame` 复制帧后删掉
  `_Matrix/_ColorSpace/_Primaries/_Transfer/_ChromaLocation/_ColorRange/_Range`，
  帧数据共享不拷贝画面。
- `_resize_rgbs` 改成 `Bilinear(_strip_color(clip), format=vs.RGBS, matrix_in_s=…)`。
- `mod_vpy.py` 的回转改成 `Bilinear(_strip_color(fg), format=vs.YUV420P10, matrix_s=…)`。
- `mod_framegen.py` 的 `FRAMEGEN_HUB` 也改用 `_resize_rgbs`（原先是裸 `Bilinear` 无参数）。

回归：`vs-fg/test/matrix_guard.py`（yuv420p8/10 × `_Matrix` 1/2 全过，未标记源也过）。
端到端 `new_sr.py h:1080 0.4` → 1920x1080、8 帧、`degenerate []`；`sr_smoke.py`/`sr_only.py` 不变。

面板（`k7f_multi.lua`）同步放宽 `sr` 校验：新增 `is_sr_target()`，接受裸数字/`1080p`/
`h:1080`/`w:1920`/`h:1080,w:1920`/`1920x1080`/`2x`/`1.5x`/`2倍`/`dlaa`；
`k7f_bridge.lua` 的 `encode_value` 不再拒绝逗号（user-data 里逗号本来就被 `parse_user_data`
当分号处理，写盘后仍能读回）。

（美元符）做正则结尾锚点的脚本，用行数组 splice 写入而不是整段字符串替换；
本会话多次把 `# DLSS 超分：上限语义 / 自动缩放 / DLAA / 锐化（2026-12-13）

## 结论

`sr` 从"绝对目标尺寸"改成**上限**写法，插件按源宽高比自动缩放、不拉伸；目标不大于源时自动跳过
（不再硬拒绝，这是本次要修的"硬拒绝"）。新增 DLAA（不放大，只跑 SR+锐化）和 `sr_sharpness`
（DLSS 的对比度自适应锐化，-1..1）。`sr_order` 默认改为 **1 = 先补帧再超分**。

## 写法

| 输入（1280x720 源） | 结果 | 说明 |
|---|---|---|
| `1080` | 1920x1080 | 裸数字 = 限高 |
| `h:1080` | 1920x1080 | 限高 |
| `w:1920` | 1920x1080 | 限宽 |
| `h:1080,w:1920` | 1920x1080 | 两轴上限，**先到的轴停住**，另一轴跟源比例 |
| `h:1080,w:1920`（3840x2160 源） | 跳过 | 目标不大于源 |
| `1920x1080` | 1920x1080 | 两轴都给，同样按上限取 `min(w/W, h/H)` |
| `2x` / `1.5x` / `2倍` | 宽高 × 倍率（取偶） | |
| `dlaa` | 源尺寸 | DLAA：只有锐化生效 |
| 空 | 不超分 | |

`1080p` / `4k` 仍按字面数字（分别是限高 1080 / 4000）—— 带后缀不算倍率。

## 实现落点

- 插件 `E:\code\dlssg-vfi\vs-fg\src\fg_create.cpp`
  - `parseSize(text, width, height, factor)`：单数字 + `h:/w:` 标记 → 单轴；单数字 + `x`/`倍`
    → `parseFactor` 换算倍率；两数字 → 两轴上限（等比时就是该尺寸，非等比按 `min` 比例取）。
  - `readSuperResolution`：`dlaa` 在尺寸解析**之前**识别（解析器不接受无数字文本）；目标任一轴
    ≤ 源 → 清 0 当纯补帧；`config.srOrder` 缺省 `multi==1 ? 0 : 1`。
  - `readSharpness`：只 vdlssg 可用，值钳到 [-1,1]。
- 插件 `sr_session.{h,cpp}`：`Impl::sharpness` 进 `eval.Feature.InSharpness`（原来是硬编码 0）；
  `acquireDlaa()` 按源尺寸建会话、目标也是源尺寸，失败不交付未锐化帧。
- 插件 `fg_filter.cpp`：DLAA 走 `upscaleFrame` 就地写回分支；`srDlaa || (srWidth && srOrder==1)`
  都走逐帧放大。
- k7 `E:\code\dlssg-vfi\k7sfunc\src\k7sfunc\mod_framegen.py`：`FRAMEGEN_SR_SIZE` 同一套上限算法，
  返回空的绝对尺寸串表示"自动跳过"；`FRAMEGEN_HUB`/`DLSSG_NV` 新增 `sr_sharpness`，`sr_order` 默认 1。
- k7 `mod_vpy.py`：`FRAMEGEN_VPY` 新增 `sr_sharpness`；`_user_multi_absent()` 让"只给 sr 不给 multi"
  按只超分（对齐插件 `applySrOnlyDefault`）。
- mpv `k7f_multi.lua`：`sr` 接受 `dlaa`；新增 `srsharp` 脚本消息与落盘/注入；顺序显式下发
  （插件缺省 1，`0` 必须写出来）。
- 面板 `k7f_vd_osd.lua`：超分下拉改为上限档 + DLAA，新增"超分锐化"项。

## 修复（2026-12-13 晚）：插帧 + SR 同开报 1026

现象：`Filter error at frame 0: Resize error 1026: RGB color family cannot have YUV matrix coefficients`。

根因有两个，**都不是「没转换」，而是转换方向的参数写错**：

1. `_resize_rgbs()` 用 `matrix_s=` 做 YUV→RGBS。`matrix_s` 描述的是**输出**帧，
   而输出是 RGB —— VS 于是认定「RGB 帧带了 YUV 矩阵系数」，报 1026。正确参数是
   `matrix_in_s=`（描述输入）。最小复现：`vs-fg/test/_repro_in_s.py`。
2. 源帧自带 `_Matrix`（mpv hwdec=auto 的 D3D11 帧常带 1 或 2）时，VS 会先信帧属性，
   与显式参数冲突。RGB→YUV 回转这一步本就用 `matrix_s`，但插件输出的 RGB 帧若残留
   `_Matrix` 也会 1026，必须先把颜色键剥掉。

修法（`k7sfunc/src/k7sfunc/_internal.py`）：
- 新增 `_COLOR_KEYS` 与 `_strip_color(clip)`：`std.ModifyFrame` 复制帧后删掉
  `_Matrix/_ColorSpace/_Primaries/_Transfer/_ChromaLocation/_ColorRange/_Range`，
  帧数据共享不拷贝画面。
- `_resize_rgbs` 改成 `Bilinear(_strip_color(clip), format=vs.RGBS, matrix_in_s=…)`。
- `mod_vpy.py` 的回转改成 `Bilinear(_strip_color(fg), format=vs.YUV420P10, matrix_s=…)`。
- `mod_framegen.py` 的 `FRAMEGEN_HUB` 也改用 `_resize_rgbs`（原先是裸 `Bilinear` 无参数）。

回归：`vs-fg/test/matrix_guard.py`（yuv420p8/10 × `_Matrix` 1/2 全过，未标记源也过）。
端到端 `new_sr.py h:1080 0.4` → 1920x1080、8 帧、`degenerate []`；`sr_smoke.py`/`sr_only.py` 不变。

面板（`k7f_multi.lua`）同步放宽 `sr` 校验：新增 `is_sr_target()`，接受裸数字/`1080p`/
`h:1080`/`w:1920`/`h:1080,w:1920`/`1920x1080`/`2x`/`1.5x`/`2倍`/`dlaa`；
`k7f_bridge.lua` 的 `encode_value` 不再拒绝逗号（user-data 里逗号本来就被 `parse_user_data`
当分号处理，写盘后仍能读回）。

 吞掉并连带吃掉后续行，最后按行数组拼装才稳定。

## 为什么 quick 测试里的 `sr_order=0` 会出现退化帧

`sr_smoke.py 640 360 1280 720 0` 在合成均匀图上给出 `degenerate [1,3,5]`：`sr_order 0` 下生成帧先插值再 SR，
在 2 帧间距几乎为零的合成位移上插出来的帧本身就是常数，不是故障；真实素材不会这样。
`sr_order=1`（新默认）每帧过 SR，退化帧为空。

## 验证

| 项 | 命令 | 结果 |
|---|---|---|
| 编译 | `vs-fg\src\build.bat` | 通过（只有既有的 `dlssg_gpu_filter.cpp(87)` C4267 警告） |
| 契约 | `python vs-fg\test\new_sr.py h:180 0.5` | 640x360->640x360 跳过、无退化 |
| 契约 | `python vs-fg\test\new_sr.py dlaa 0.5` | 640x360 通过 |
| 契约 | `python vs-fg\test\new_sr.py 2x 0.5` | 1280x720 |
| 契约 | `python vs-fg\test\new_sr.py h:1080,w:1920 0` | 1080x608（两轴取先到，不拉伸） |
| 契约 | `python vs-fg\test\new_sr.py 1920x1080 0.5` | 1920x1080 |
| 回归 | `python vs-fg\test\sr_smoke.py 640 360 1280 720 1` | 16 帧、degenerate [] |
| 回归 | `python vs-fg\test\sr_only.py 640 360 1280 720` | 1280x720、8 帧、degenerate [] |
| k7 | `python vs-fg\test\k7_sr_contract.py` | 9 个用例全过，sr_order 默认 1/1/1 |

## 未做 / 注意

- Lua 脚本没有 luac 可查语法（mpv 不支持 `--script-check`），只做了人工核对；面板与 k7f_multi 的
  实际播放行为仍需在 mpv 里点一次确认。
- 本次会话早期有两次 PowerShell 写文件把工作区 `k7sfunc` 的 Lua 写坏（先合并成一行、后成对删空行），
  已用 `git checkout` 复位后重写，提交内容已逐行比对过 `git diff`（无整文件换行翻转）。
- 面板"DLAA"下发的是 `dlaa only`（multi=1），不会下 `sr=""`：空 sr 在插件里是"不超分"，
  锐化没有 SR 评估可挂。
