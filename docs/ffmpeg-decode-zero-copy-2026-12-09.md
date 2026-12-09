# Vulkan 解码帧 → CUDA 零拷贝：可行性实测（2026-12-09）

结论先行：**在这份 FFmpeg（PR #24316，tip `022320ebd3`）上，Vulkan 硬件解码帧无法直接进入 CUDA，
无论格式、无论是否放开 `disable_multiplane`；唯一可用的 GPU 零拷贝去向是 D3D11，其次是我们自己的
VS 平面导入通道。**

## 1. 实验目的

回答待办里的问题：哪些解码可以零拷贝、哪些必须一次 CPU 软解 + 上传。

## 2. 做法

1. 在 `libavcodec/vulkan_decode.c` 的 `ff_vk_frame_params()` 里加环境开关（非上游代码，实验后已还原）：

   ```c
   if (getenv("FF_VK_DECODE_PERPLANE"))
       hwfc->flags |= AV_VK_FRAME_FLAG_DISABLE_MULTIPLANE;
   ```

2. 增量重建并安装（`95-build-ffmpeg-perplane.sh`，`make -j24` + `make install`，约 30 s）。
3. 用两种方式验证：`test/xfer_matrix.exe`（解码帧 → CUDA / D3D11 / D3D11→CUDA）
   与 `ffmpeg -hwaccel vulkan -vf hwmap=derive_device=cuda`。

## 3. 结果与证据

开关确实生效（`ffmpeg -v debug`）：

```
[hevc] [xFF] perplane: flag set on decode frames ctx
[AVHWFramesContext] [xFF] frames_init: disable_multiplane=1 flags=0x4 usage=0x540d
```

但图像仍是 1 张（`usage=0x540d` 含 `VIDEO_DECODE_DST/DPB`），随后依旧失败：

```
[Parsed_hwmap_0] Failed to create frame context for reverse mapping: -40
```

`xfer_matrix` 对照（同一文件、同一帧）：

| 格式 | vkdec | →D3D11 | →CUDA | →D3D11→CUDA |
|---|---|---|---|---|
| nv12 | ok | **ok diff=0** | FAIL(-40) | **ok diff=0** 0.47 ms |
| p010 | ok | **ok diff=0** | FAIL(-40) | **ok diff=0** 0.47 ms |
| yuv444p10 | ok | 不支持该格式 | FAIL(-40) | — |
| yuv444p | ok | 不支持该格式 | FAIL(-40) | — |

`ffmpeg` CLI 对四种格式（nv12/p010/yuv444p10/yuv444p）全部 `hwmap=derive_device=cuda` 失败，
说明这不是"某个格式没覆盖"，而是导出通道整体不可用。

## 4. 根因（按代码定位）

1. `vulkan_frames_init()` 只把 `disable_multiplane` 用于**选择格式表条目**
   （`vkfmt_from_pixfmt2()`），实际图像创建走 `create_frame()`，其图像数由 `sw_format`
   对应的格式表条目决定；视频解码帧还带 `create_pnext` 的 profile 链，420 保持 multiplane。
2. `vulkan_export_to_cuda()` 在 `nb_images != planes` 时对**半平面（step/elem > 1）**直接返回
   `AVERROR(ENOSYS)`，注释写明 CUDA 虽定义了 semi-planar 数组格式，但**不支持导入的 Vulkan 图像**：

   ```
   Cannot map a multiplane Vulkan image (1 image(s) for 2 plane(s)) to CUDA; create the
   Vulkan device with the disable_multiplane=1 option (one image per plane) for CUDA interop.
   ```

   也就是说，即使把 420 拆成两张平面图，NV12 的半平面布局仍在 CUDA 侧没有对应导入形式。
3. Vulkan 视频解码本身要求 420 使用多平面格式（DPB 用 plane aspect 视图），拆平面不是可选项。

## 5. 可用的零拷贝去向

| 去向 | 420 8bit | 420 10bit | 444/422 10bit | 说明 |
|---|---|---|---|---|
| → D3D11 | ✅ 0.65 ms | ✅ 0.65 ms | ❌ 格式不支持 | PR #24316 的双平面传输 |
| → CUDA | ❌ | ❌ | ❌ | 见上 |
| → D3D11→CUDA | ✅ 0.47 ms | ✅ 0.47 ms | — | 两级中转仍比 CPU 往返快 |
| → VapourSynth（`gpu-in`） | ✅ | ✅ | ✅（444/422P10） | VS 直接按平面读，不需要"导出" |
| → CPU | 参考路径 | | | 每帧约 1.7–1.9 ms 下载 |

## 6. 复现

```bash
cd /e/code/dlssg-vfi/work/vk-interop && source ./env.sh
# 解码帧 → CUDA（预期 ENOSYS）
ffmpeg -v debug -hwaccel vulkan -i results/xfer/media/nv12_hevc_nvenc.mkv \
       -frames:v 2 -vf 'hwmap=derive_device=cuda' -f null -
# 解码帧 → D3D11 → CUDA（预期 ok）
./test/xfer_matrix.exe --fmt nv12 --file results/xfer/media/nv12_hevc_nvenc.mkv --idx 5 --no-synth
```

## 7. 踩坑

- `ffmpeg-src` 里有**未提交**的补丁（`patches/0001-vulkan-video-cap-check.patch`，放宽
  `vulkan_decode.c` 的能力检查，否则硬解直接 `Operation not permitted`）。
  `git checkout --` 会把它一起清掉，重建后表现为"解码突然不可用"。改动 ffmpeg 前后都要确认
  `git -C ffmpeg-src status`，必要时 `git apply ../patches/0001-vulkan-video-cap-check.patch` 再重建。
- 实验开关默认关闭、实验后已还原，当前 `prefix` 里的 ffmpeg 是"PR #24316 + cap-check 补丁"的基线。

## 8. 结论与下一步建议

- "解码帧直入 CUDA"这条在当前上游实现下不可行，**不要**再花时间调 `disable_multiplane`；
- CUDA 侧消费硬解帧的现实路径是 **D3D11 中转**（0.47 ms/帧，可流水线隐藏）；
- 若要真正做到 CUDA 零拷贝，需要上游在 `vulkan_export_to_cuda()` 里实现按 plane 导出
  （CUDA 侧需支持 semi-planar 导入形式），或让解码器输出 RGB/BGRA 这类打包格式（本机 Vulkan 解码不提供）；
- VS 路线不受影响：`vs-plugin`/`mpv vf_vapoursynth` 用 `getGPUPlane` 按平面读取，multiplane 反而是最省的形式。
