# GPU 帧通道：已验证事实与实施方案（2026-12-08）

目标：在 mpv fork 内让 VapourSynth（VS R82）输出的 GPU 帧不经 CPU 回读直接进 VO(Vulkan)。

## 一、已实测结论（可复现脚本在 work/vk-interop/test/）

| 验证 | 程序 | 结果 |
|---|---|---|
| VS GPU 帧可被 CUDA 导入 | `vs_export_probe.c` | `cuImportExternalMemory(OPAQUE_WIN32)`=0，mapped ptr 有效 |
| VS plane ↔ D3D12 堆双向拷贝 | `vs_d3d12_clean.cpp` | H2D/D2D/D2H 全 0，双向字节一致，零 CPU |
| VS plane 可导入另一个 VkDevice | `vs_vk_import.cpp` | `vkAllocateMemory` 成功，`vkBindBufferMemory` 成功，`vkCmdCopyBufferToImage` 后回读 `ALL 0x5a` |
| 附加拷贝成本 | 同上 | 1920x1080 Y plane：fill+buffer→image→buffer 往返 0.42–0.56 ms（20 次平均，含 queue idle） |

关键参数（运行时实测）：
- `VSVulkanPlaneInfo.buffer` 是 **线性 pitched VkBuffer**（stride*height），不是 VkImage；
- `exportGPUPlane` 返回 `memorySize=134217728`（128 MiB slab）、`memoryTypeIndex=1`、`handleType=0x2`（VS 自报，按本机 `vulkan_core.h:5580` 的编号即 `VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_BIT`）；
- `vkGetMemoryWin32HandlePropertiesKHR(0x2)` 返回 `VK_ERROR_INITIALIZATION_FAILED`，但以 **0x20 (D3D12_HEAP)** 查询返回 0 且 `memTypeBits=0x2`；两种类型都能导入成功并字节校验通过。实现里以“先用 0x20 查询、再用导出时给的类型导入，失败则回退 0x20”为稳妥策略；
- 导入必须用导出的 `memoryTypeIndex` + 完整 `memorySize`；
- 空 device（未提交过工作的核心）`getGPUPlane.readySemaphore == NULL`，真实管线里会有时间线信号量，需要 `exportGPUSemaphore` + `VkImportSemaphoreWin32HandleInfoKHR`（**尚未实测**）；
- ~~`CU_EXTERNAL_MEMORY_HANDLE_TYPE_D3D12_RESOURCE` 不可用（返回 1），D3D12 侧只能吃 heap；~~
  **2026-12-09 更正**：可用。此前探针取值错误——导入 D3D12 resource 句柄必须
  `flags = CU_EXTERNAL_MEMORY_DEDICATED`、`size = 真实分配字节数`，否则返回 1。
  vdlssg 驻留路径就是靠这条（`vs-dlssg/docs/vdlssg-gpu-resident.md`）；
- CUDA 主上下文在本机不可用（`cuMemAlloc` 返回 201），必须 `cuCtxCreate_v2`，且**不要**在过程中创建第二个上下文（早期堆叠多个探测上下文导致后续 memcpy 全部返回 201）。

## 二、实施结构（方向 A：VS→VO）

1. vf 侧：`getOutputNodeEx(n, sgfAllowGPUResident)` 取帧 → `getFrameResidency()==1` 视为 GPU 帧；
2. 导入 VS plane 到 VO 的 VkDevice（`ra_vk_ctx_get` 拿 `VkDevice`/`VkPhysicalDevice`/queue）；
3. 一次 `vkCmdCopyBufferToImage` 到自建 tiled `VkImage`（顺带做 stride/行对齐处理，平面格式映射）；
4. 包成 `AVVkFrame` → `AVFrame(pix_fmt=AV_PIX_FMT_VULKAN)`，交给 VO 走既有 `hwdec_vulkan` mapper（`video/out/hwdec/hwdec_vulkan.c:239` 起）；
5. 同步：等待 VS `readySemaphore/readyValue`（导入时间线，设备侧 wait）；VSFrame 必须保持存活到本端提交完成（GPU 完成后才 `freeFrame`）；
6. 回退：任何一步失败都退回现有 CPU 下载路径并打日志，保证不炸播放。

风险与未解项：
- vf 拿不到 `ra_ctx` 的路径尚未确认（已派 explorer 调研注入点）；
- `AVVkFrame` 合法字段与 `AVHWFramesContext` 来源需确认（同上）；
- 时间线信号量跨设备导入未实测；
- 多平面（YUV420 三平面）各自是独立 memoryId，需要 3 次导入 + 3 次拷贝（或每帧合成一张多层 image）。

## 三、验收标准

- `mpv --vo=gpu-next --gpu-api=vulkan --hwdec=nvdec --vf=vapoursynth=gpu` 播放 1080p HEVC，日志中 **无** `HW-downloading from vulkan`；
- 输出画面与 CPU 路径逐帧一致（`--screenshot` 对比或 PSNR）；
- 单帧 vf 耗时 < CPU 路径（基线：R82 1080p 回读 + 处理约 12–13 ms）。

## 四、下一步

1. explorer 结论回来后确定注入点（vf vs hwdec mapper）；
2. 先在 `vs_vk_import.cpp` 上补时间线信号量等待测试；
3. 再改 mpv，先做单平面灰度直通（只验证不崩、有画面），再加 YUV 三平面与格式映射。
