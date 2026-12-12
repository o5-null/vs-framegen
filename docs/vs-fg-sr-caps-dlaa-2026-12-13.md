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
