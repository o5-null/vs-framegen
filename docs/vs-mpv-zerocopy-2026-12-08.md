# VS → mpv GPU 零拷贝输出（2026-12-08）

## 目标

VapourSynth 在 GPU 上算完的帧直接交给 mpv 的 VO，不再经过 CPU 回读；
`.vpy` 脚本写法保持不变（是否留在 GPU 由脚本自己决定，例如 `core.std.GPUUpload`）。

## 实现

| 位置 | 作用 |
|---|---|
| `mpv-src/video/filter/vf_vapoursynth.c` | 检测输出节点驻留（`getNodeResidency` == `nrGPU`），改用 `getOutputNodeEx(..., sgfAllowGPUResident)` 取节点；GPU 帧走新分支，不再读 `_MP_IMAGE` 属性 |
| `mpv-src/video/filter/vf_vapoursynth_gpu.{c,h}` | 消费者：从环形队列取帧 → 导入共享内存（按 `memoryId` 缓存）→ 拷进 VO 设备的 `AVVkFrame` → 用时间线信号量同步 → 返回 `IMGFMT_VULKAN` 的 `mp_image` |
| `mpv-src/video/filter/vsx_ring.h` | 队列结构副本（与插件端 `vs-plugin/vsx_ring.h` 一致） |
| `mpv-src/meson.build` | vapoursynth 段追加 `vf_vapoursynth_gpu.c` |
| `vs-plugin/vsxexport.c` | VS 侧 Export 滤镜：每帧把平面（线性 VkBuffer）以 NT 句柄导出并压入环形队列；句柄每帧 `DuplicateHandle`，`done` 信号量同样处理 |

关键点：

- GPU 帧没有 `_MP_IMAGE` 属性；`mapGetData` 会失败，必须全程走 `vfgpu_frame()`。
- `getOutputNode()` 会套一层 CPU 包装，`getNodeResidency` 恒为 0，必须用 `getOutputNodeEx`。
- 每帧 `vkQueueWaitIdle` 会把 GPU 与 VS 线程串行化，已去掉；完成性由时间线信号量表达，VO 消费前 wait。
- 信号量不能跨帧复用：消费者 import 后 `CloseHandle`，插件必须每帧重新 `DuplicateHandle`。
- `VkImportSemaphoreWin32HandleInfoKHR.flags` 用 0，不用 `VK_SEMAPHORE_IMPORT_TEMPORARY_BIT`。
- ffmpeg 的 Vulkan 帧是多平面单图像：`img[1] == NULL`，每个平面用 `VK_IMAGE_ASPECT_PLANE_n_BIT` 拷贝。

## 验证

| 用例 | 结果 |
|---|---|
| 320×240 合成（`74-mpv-gpu.sh`） | `GPU path enabled: 320x240 8-bit`，播放 `success (reason 0)` |
| 像素检查（读回 AVVkFrame） | Y=168 / U=128 / V=128，与脚本期望一致 |
| 1080p 8-bit nvdec（`77-mpv-gpu-real.sh`） | `GPU path enabled: 1920x816 8-bit`，`rc=0`，播放成功 |
| 1080p 10-bit nvdec（p010） | `GPU path enabled: 1920x816 10-bit`，`rc=0` |
| d3d11va 输入 + 10-bit | `rc=0` |

吞吐（`--untimed`，同一文件/解码器，300 帧）：

| 场景 | GPU 零拷贝 | GPU 处理 + 显式回读 |
|---|---|---|
| 1080p nvdec | 11.17 ms/帧 | 10.43 ms/帧 |
| 1920×1080 合成 | 46.5 ms/帧 | 86.4 ms/帧（`BlankClip` 无回读对照） |
| 3840×2160 合成 | 67.9 ms/帧 | 84.5 ms/帧 |

说明：真实视频两组差异在噪声范围内（瓶颈在解码与 VS 图本身）；合成用例因为省掉了整帧回读，
差距明显。收益主要随帧尺寸增大而增大。

## 待办

- 输入侧仍是 CPU 边界：`vf_vapoursynth` 把解码帧交给 VS 前会 `hw_download`（`input: fmt=yuv420p hwctx=NULL`）。
  要继续零拷贝，需要 VS 侧支持导入外部 GPU 帧（当前 VSVulkan API 只有导出，没有导入）。
- mpv 未编译 lua，截图验证改用 IPC/无头方式；目前用 C 读回验证代替截图比对。
- Vulkan 硬解补丁（子代理产出 `patches/0001-vulkan-video-cap-check.patch`）尚未应用，需重编 ffmpeg。
- 未做 `--vo=gpu-next` 之外 VO 的兼容性验证。

## 相关脚本

`70-build-vsxexport.sh`（插件）、`71-vsx-m1.sh`、`74-mpv-gpu.sh`（冒烟）、
`77-mpv-gpu-real.sh`（真实视频，`CLIP=`/`HW=`/`OUT=`）、`78-real-video-bench.sh`（吞吐）、
`76-mpv-gpu-bench.sh`（合成 1080p/4K）。
