# 本地补丁

- `0001-vf_d3d11vpp-warn-only-on-fallback.patch` — mpv fork 提交 `2e72ab7ab`：warning 只在真正退到 standalone 设备时打印。
- `debug-derive-log.patch` — 临时诊断（已从源码还原，仅留档）。
- `0001-vulkan-video-cap-check.patch` — **应用在 `ffmpeg-src` 工作区，未提交**：放宽 Vulkan 视频解码的能力检查，否则硬解直接 `Operation not permitted`。
- `0001-vs-import-gpu-frame.patch` — VS 核心（`vs-src`）的 GPU 帧导入 API，见 `docs/vs-gpu-import-2026-12-08.md`。

> ⚠️ `git checkout --` / `git reset --hard` 会清掉 ffmpeg 那个未提交补丁，表现是硬解突然
> `Operation not permitted`。恢复：
>
> ```bash
> cd work/vk-interop/ffmpeg-src
> git apply ../patches/0001-vulkan-video-cap-check.patch
> cd .. && bash 95-build-ffmpeg-perplane.sh
> ```


基线链路（已决策采用）：nvdec → cuda→d3d11 → d3d11vpp → d3d11→cuda（或 d3d11→vulkan）→ Vulkan VO。

- `0001-vs-import-gpu-frame.patch` — **已落到 `o5-null/vapoursynth-interop` 的 `vk` 分支**（提交 52ec4bb，`newGPUImportedFrame`，9 个文件 373 行新增）；本文件由该提交 `git format-patch` 导出，与 `vs-src/` 现树一致。
