# 上游 FFmpeg / mpv 状态核对（2026-12-09）

分三部分：①我们所依赖的 PR 在上游的死活；②上游 master 里相关机制的原生状态
（哪些我们的改动是在补上游缺口）；③对我们的影响与建议。

## 1. 依赖的 PR 状态

| 项目 | 提交 | 是否在 master |
|---|---|---|
| FFmpeg PR #24316 | `d515cc357c` `01a237e971` `40b67f32b6` `022320ebd3` | **全部不在**（PR refs 仍在：`refs/pull/24316/head`=`022320ebd3`） |
| mpv PR #18300 | `72d912de0` `4d171211a` | 不在 |
| mpv PR #18301 | `01ffc5faf` `cdfa1a60a` `ce87c2ffa` | 不在（`ce87c2ffa` 是 head） |

顺带核对两个 mpv 提交号：`7b8915bc1`、`390ebe2ea` 在 master 里，但**不是我们 fork 的提交**
（fork 里没有它们），应该是我之前记错了哈希；我们 fork 相对 master 的提交以
`git log origin/master..HEAD` 为准（33 条）。

上游 tip 时间：FFmpeg `8f9c584491`（2026-11-21）、mpv `afd386480`（2026-11-29）。

## 2. 上游 master 的原生状态（决定"我们的改动是修 bug 还是补功能"）

### FFmpeg master

- **`vulkan_export_to_cuda()` 的 multiplane 限制仍在**（`hwcontext_vulkan.c:4250-4256`）：
  `nb_images != planes` 且半平面 `step/elem > 1` → `ENOSYS`，与 PR 分支一致。**不是 PR 引入的**，
  是上游既有设计。→ 我们"解码帧→CUDA 不可行"的结论与上游无关，换 master 也一样。
- **`ff_vk_frame_params()` 与 PR 分支基本一致**：仍是 `hwfc->format[0] = VK_FORMAT_UNDEFINED`
  再由格式表决定图像数，`disable_multiplane` 只影响选表项，**没有任何"解码帧池拆平面"的现成开关**。
- **master 没有 `av_hwdevice_ctx_create_derived(D3D11 ← Vulkan/CUDA)` 相关的传输**
  （`hwcontext_d3d11va.c` 里 grep `vulkan|cuda` 为空）。PR #24316 的四个提交在上游仍未合入，
  而 `d515cc357c`（d3d11va 设备派生）是我们链路"从 VO 派生 D3D11 设备"的前提。
- 结论：**我们这条链（nvdec → cuda→d3d11 → d3d11vpp → d3d11→cuda/vulkan）完全依赖一个未合入 PR**，
  上游没有替代实现。

### mpv master

- **`vf_vapoursynth` 只调 `getOutputNode()`**（master `vf_vapoursynth.c:883`），
  没有 `getOutputNodeEx(..., sgfAllowGPUResident)`，也没有 GPU 帧出图路径——
  我们的 `2e72ab7ab`/`229947492`/`018da3cf0`/GPU 导入导出整条线**全部是 fork 新增**。
- **`vf_d3d11vpp` 文件在 master 存在，但没有"从 VO 派生设备"**
  （master 里 grep `derive|mp_filter_get_named_param|hwdevice` 为空），即 PR #18300 的 `4d171211a` 未合入。
- `hwdec_vulkan.c` 的 `lock_frame`/`pl_vulkan_wrap`/`av_vkfmt_from_pixfmt(hwfc->sw_format)` 是上游原生，
  我们依赖的正是这部分（PR #18301 的 `229947492` 让 `f_autoconvert` 尽量保持 GPU 帧，属增强）。
- mpv master 会 `dlsym("getVSScriptAPILastError")`，但我们的 R82 `VSScript.dll` 没导出该符号
  （之前诊断过）——这解释了我们那边"Last error unknown"的次要现象。

## 3. 联网查到的 PR 页面状态（2026-12-09）

### FFmpeg #24316（code.ffmpeg.org，页面可读）

- **仍 Open、未合并**。作者 flowreen，首次贡献者；4 个提交、CI 全绿（含 `Fate (Full, Wine, win64)`），
  **最后 rebase 2026-09-13**（`9e35e99e4823..022320ebd3`），只测过 NVIDIA，未在当前 master 重测。
- 评审仍挂在 **Lynne、haasn** 两人身上（`/pulls/24316/reviews` 显示 pending，无提交的 review）。
- 讨论了 80+ 条，大部分是自动/LLM 评审（GPT-5.6/6-ASTRA、GLM 等），提出过的实质问题：
  - 未加检查的可选函数调用 → 可达的空函数指针解引用；D3D11 signal 未检查 → 可能变成无界等待（"major issues"，主张修好再合）；
  - `IDXGIResource1::CreateSharedHandle()` 每个共享资源只能调用一次，重试/复用必须走 `DuplicateHandle()`；
  - fence 延迟需要向 NVIDIA 报障（尚未提交，反复要求提供 standalone probe 与驱动版本）。
- 作者自述 **GitHub 账号被封约两周、无法推送**，只能通过邮件回复 → 这是 PR 从 9 月起停滞的直接原因。
- 关联问题：**#24451 已关闭**，确认是 NVIDIA 内部 bug；上游已有 workaround
  **`6789df8b4e` = avutil/hwcontext_vulkan: disable host image transfers for multi-plane images on NVIDIA**
  （2026-09-11）。我在本地 `origin/master` 上确认**该提交已在 master**——它正是昨天 RGB 回归
  "`No memory type found for flags 0x1`" 的上游修复，而我们构建的 PR 分支早于它，所以没吃到。
  `FFmpeg/nv-codec-headers#6` 提供缺失声明。

### mpv #18300 / #18301（GitHub）

- `https://github.com/mpv-player/mpv/pull/18300` 与 `/18301` **在 GitHub 上返回 404**（不是 "Not Found 页面"，
  是 API 也 404），而 `patch-diff.githubusercontent.com` 仍能取到 18300 的补丁：
  - 补丁头：`From e823f837be6e...`，作者 **flowreen**，日期 **2026-08-01**，标题
    `[PATCH 1/2] mp_image_pool: create shareable D3D11 textures`（"Shareable textures are cheap and allow
    libavutil to transfer frames directly to another device, for example d3d11 to vulkan. Every D3D11 pool
    mpv creates gets the flag."），共 2 个补丁。
- 结合作者 GitHub 账号被封的同一事件，最合理解释是 **PR 页面被连带删/隐藏**，而不是被正常关闭；
  但**无法从公开渠道确认**是"closed"还是"deleted"。
- 本地仓库仍保留 `refs/pull/18300/head`、`refs/pull/18301/head` 与我们自己的 `pr18300`/`pr18301` 分支，
  所以我们的构建不依赖页面是否可达。

### 搜索无法确认的部分

- mpv 两个 PR 的关闭原因、是否有维护者回复；GitHub 方面无索引、无快照可查。
- #24316 的 PR 帖子仍在更新（最新一条是回复评审的说明），但作者无法推送新版本。


```bash
cd work/vk-interop
bash 93-upstream-diff.sh      # PR 是否在 master、上游相关代码现状
bash 93-upstream-diff2.sh     # mpv 的 GPU 节点支持、PR refs
bash 93-upstream-diff3.sh     # fork 相对 master 的提交清单
```

## 4. 影响与建议

1. **升级上游不会自动解决任何已发现的问题**：master 上 CUDA 导出限制、解码帧池平面数、
   D3D11 派生全都是缺口。换 master 只会丢掉 PR #24316 的传输能力。
2. **两条未合入 PR 是我们整个链路的单点依赖**：
   - FFmpeg #24316（D3D11↔Vulkan/CUDA 传输 + d3d11va 派生）：2026-08-29 提交，至今未合入；
   - mpv #18300/#18301（d3d11vpp 派生、autoconvert 保 GPU）：同样未合入。
   若这两个 PR 被改或关闭，我们的构建方式（`git apply`/分支）需要重新对齐。
3. **值得跟进的唯一"上游能做"的事**：`vulkan_export_to_cuda()` 增加按 plane 导出
   （CUDA 侧需要支持 semi-planar 导入形式）。目前上游代码注释已承认这个限制，但没有计划。
   我们自己的 VS 路线不依赖它。
4. 我们的 33 条 fork 提交里，`834a0b963`（行尾 LF 归一）与 `94395ae70`/`6f...` 这类纯日志提交
   在上游化时会被丢弃；真正需要上游关注的是 GPU 导入/导出（`aa7725e73`、`7dfe32f10`、
   `5e2fa4596`、`be799eca7`）。

## 5. 复现
