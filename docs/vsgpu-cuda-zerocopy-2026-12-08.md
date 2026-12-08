# vf_vsgpu CUDA 零拷贝通道（2026-12-08）

## 目标

nvdec 解码出的 CUDA 帧不再经过 `GPU→CPU→GPU`（下载 + 重新上传），而是直接由 CUDA
写进可导出给 Vulkan 的图像，VO 直接从该图像采样。

## 实现

| 位置 | 作用 |
|---|---|
| `work/vk-interop/mpv-src/video/filter/vf_vsgpu.c` | 新增 `zero-copy` 选项；`ensure_cuda()` 从 hwdec 设备列表取 CUDA 设备与 VO 的 `VkDevice`，建通道；`zero-copy=1` 失败回退 CPU 下载，`=2` 严格模式（失败终止，用于验证无回退） |
| `work/vk-interop/mpv-src/video/filter/vf_vsgpu_cuda.c` | `create_plane_image`（`OPTIMAL` + `VkMemoryDedicatedAllocateInfo` + `VkExportMemoryAllocateInfo(OPAQUE_WIN32)`）、`cuImportExternalMemory` → `cuExternalMemoryGetMappedMipmappedArray` → `CUarray`、8 slot 轮转、`cuMemcpy2DAsync` + `cuSignalExternalSemaphoresAsync` |
| `work/vk-interop/mpv-src/video/filter/vf_vsgpu_cuda.h` | 参数与接口；`VF_CUDA_SLOTS 8` |
| `work/vk-interop/mpv-src/meson.build` | `cuda-hwaccel` 且 `vulkan` 时编译 `vf_vsgpu_cuda.c` |

同步契约：CUDA 在自建的导出时间线信号量上 signal，值写入 `AVVkFrame.sem_value[i]`；
mpv 的 `hwdec_vulkan` mapper 在 unmap 时对该信号量 +1，slot 复用时等 `last_value + 1`。

输出帧必须带 `AVHWFramesContext`（`format=VULKAN`、`sw_format=nv12/p010`），否则
`hwdec_vulkan` mapper 取不到布局，帧不会被消费（表现为 slot 回收超时）。

## 实测（RTX 3080，mpv 0.41.0-913-g2e72ab7ab，FFmpeg N-126537-g022320ebd3）

| 样本 | 结果 | 说明 |
|---|---|---|
| 1920x816 nv12（nvdec） | 截图 **MATCH**，严格模式无回退 | `CUDA 0.07–0.12 ms/帧`，下载 `0.00 ms/帧` |
| 1920x816 p010（nvdec） | 截图 **MATCH**，严格模式无回退 | 同上 |
| 3840x1632 nv12（nvdec） | 截图 **MATCH**，严格模式无回退 | `CUDA 0.07–0.11 ms/帧` |

对比 CPU 路径（同机历史数据）：1080p 下载 0.5 ms/帧上下，4K 下载 1.7–1.9 ms/帧 +
上传 3.4–3.7 ms/帧。零拷贝把这两段全部去掉，只剩 CUDA 提交本身（异步，计时是提交侧，
不含 GPU 完成时间）。

壁钟时间（`--untimed` 200 帧）约 6.1–6.8 ms/帧，主要是等 VO 消费（slot 回收），
不是滤镜自身开销。

## 复现

```bash
cd work/vk-interop
source ./env.sh
# 截图对比（严格模式，确保没有回退到 CPU 下载）
bash 66-zc-shot.sh nv12_bt709_tv
bash 66-zc-shot.sh p010_bt709_tv
bash 67-zc-shot4k.sh
# 计时
./mpv-src/build-main/mpv.exe matrix/fmt/nv12_bt709_tv.mkv --no-config \
  --vo=gpu-next --gpu-api=vulkan --hwdec=nvdec --frames=200 --untimed \
  --vf=vsgpu=zero-copy=2:verbose=2 --msg-level=all=warn,vsgpu=info
```

## 已知限制

- 只处理 `nvdec`（`IMGFMT_CUDA`）且平面为线性 CUDA 指针的情况；`cuarray` 输出未接。
- 每帧 `cuCtxSynchronize` 做粗同步；后续可以换成解码侧事件等待，减少串行化。
- slot 固定 8 个，VO 长时间不消费时会等待超时后回退（严格模式下直接终止）。
- 图像与信号量按原型阶段不主动释放（进程退出随设备回收）。
