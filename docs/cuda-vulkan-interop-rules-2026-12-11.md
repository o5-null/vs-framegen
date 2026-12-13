# 播放器显存操作规范摘要（2026-12-11）

本文件是联网拉取的官方文档里与我们 vk-interop 路径直接相关的条款，原文见
`docs/cuda-driver-api.txt`（本地已有副本）与末尾的 URL。用于判定“我们这套导出/导入写法
是否合规”，以及解释现象（例如 `vkFreeMemory` 全都成功，显存却不回来）。

## 1. CUDA 外部内存（`cuImportExternalMemory` 一族）

`cuExternalMemoryGetMappedBuffer(devPtr, extMem, bufferDesc)`

- 语义：把外部内存对象的某个区间映射进来，返回上下文里的一个设备指针。
- **`devPtr` 必须由 `cuMemFree` 显式释放，而且要在 `cuDestroyExternalMemory` 之前**。
  官方原文：“Any existing buffers ... mapped onto this object must no longer be used and
  must be explicitly freed using cuMemFree ... respectively.”
- 反过来说：只 `cuDestroyExternalMemory` 不 `cuMemFree`，映射仍然钉住导出侧的分配——
  导出侧 `vkFreeMemory` 执行成功，但物理显存不归还给驱动。这正是我们最早测到的
  “每 seek 漏一个 128 MiB 块”的原因。

`CUDA_EXTERNAL_MEMORY_BUFFER_DESC { offset, size, flags }`

- `offset`：在该内存对象中的起始偏移；`size`：该 buffer 的字节数；`flags` 必须为 0。
- 没有要求 `offset/size` 与导出侧完全相等，只要求落在对象范围内。

`CUDA_EXTERNAL_MEMORY_HANDLE_DESC::handle::win32`（`OPAQUE_WIN32`）

- **句柄所有权不转移**给 CUDA：导入成功后应用必须自己 `CloseHandle`。
  （`OPAQUE_FD` 相反：导入成功即被驱动消费掉，之后再用该 fd 是未定义行为。）

`CUDA_EXTERNAL_SEMAPHORE_HANDLE_TYPE_TIMELINE_SEMAPHORE_WIN32`（=10，我们用的就是它）

- 值语义：`cuWaitExternalSemaphoresAsync` 等到的值是“时间线达到该值”；配合
  `CUDA_EXTERNAL_SEMAPHORE_WAIT_PARAMS.params.fence.value` 使用。
- 复位后果：**GPU 复位会把所有时间线强行推到所有等待值之上**，所以等待会“立刻成功”，
  但内存内容是旧的。判定“是否真的完成”必须看驱动的 device-lost 标志，不能只看等待是否返回。

## 2. Vulkan 外部内存（VS 的 `exportGPUPlane`）

来自 `vk-interop/vs-src/include/VSVulkan4.h`（VS 自己写的契约，比 Khronos 手册更贴合我们）：

- `VSVulkanExportedMemory`（§401-444）：
  - `memoryId` 在分配生命周期内稳定、**永不复用**；**每次导出都返回新句柄**。
  - 因此缓存导入必须用 `memoryId` 作键，**多余句柄要关掉**。
- 导出平面的同步（§414-415）：**同步是 host 侧的**——“call `waitGPUFrame` before reading
  through an import（a bare producer pair wait is not enough）”。
  理由（§1014-1021）：仅等 producer pair 只保证设备内可见，**跨设备可见性在规范上只通过
  external semaphore 或 availability chain 建立**，跳过就是依赖驱动行为。
- `getExportableFrameFilter`（§1023-1052）：take 回来的帧，平面所有权**永久交给外部 API**；
  返回/缓存含该平面的帧会报错。用完后要么继续持有，要么 `setGPUPlaneProducer` 发布
  读完成，core 才会复用这块内存。
- `setGPUPlaneProducer`（§626-643）要求：**发布的值必须是“信号已在路上”的值**——信号量
  已到达，或“已提交给某个队列/流、由它自己发信号”的值；**绝不能是还要主机线程自己去
  signal 的值**。原因：等这个 pair 的线程可能正握着 core 的内部锁（`freeFrame` 会等
  producer，cache 淘汰也会），一个需要主机线程才到的信号会和它互相等死。
- `exportGPUSemaphore`（§1011-1012）：core 自建的 timeline 首次导出后，每次返回**同一个
  句柄的副本**；自建 semaphore 每个只能导出一次 NT 句柄，需要多个副本就 `DuplicateHandle`。
- `gpuTimelineWaitValue` / `gpuExecWaitValue`（§661-679、§855-871）：复位会强推时间线，
  返回 `gdDeviceLost`；必须和普通失败**分开处理**，否则“一次复位会让滤镜的 buffer 和
  pool 卡死到进程结束”。

## 3. 合规写法（我们这套导出/导入边的 Checklist）

1. 导入：`cuImportExternalMemory(OPAQUE_WIN32)` → `cuExternalMemoryGetMappedBuffer`
   → 用 `devPtr + e.offset` 当平面基址。
2. 用完：`cuMemFree(devPtr)`（**在同步之后**）→ `cuDestroyExternalMemory(mem)`
   → `CloseHandle` 导出句柄。顺序不能反。
3. 同步：take 帧的读完成必须 `waitGPUFrame`（host 侧），或发布“已在路上的”producer pair；
   不能发布需要主机补 submit 的值。
4. 归还要等落地：`freeFrame` 之前先让产出/读取的那条流排空，否则核心会把平面交给下一帧。
5. 句柄：每帧每个导出句柄恰好关一次；导出侧 `DuplicateHandle` 出的副本由持有者关。
6. 复位：`CUDA_ERROR_ILLEGAL_ADDRESS` 很可能是**读到已复位内存**的次生错误；先在复位
   路径上判 device-lost，再决定是否继续用（VS 是 `VSVulkanDevice::deviceLost()`）。

## 4. 本机实测对应的坑

| 现象 | 对应条款 |
|---|---|
| 每 seek 漏 128 MiB，`vkFreeMemory` 全 rc=0 | §1：只 `cuDestroyExternalMemory` 没 `cuMemFree` |
| `Vsx WARN: take frame not confirmed` 卡死 | §2 `setGPUPlaneProducer`：发布了要主机 signal 的值 |
| 导出帧 `cuMemcpy2DAsync: CUDA_ERROR_UNKNOWN` | §2 §3：take 帧在产出提交落地前被 `freeFrame` |
| 复位后“等待立刻成功但内容是旧的” | §1 时间线复位语义 |
| nvidia-smi 显示空闲，Windows 计数器却在涨 | 句柄/映射仍钉住分配（§1） |

## 参考

- CUDA Driver API · External Resource Interoperability：
  https://docs.nvidia.com/cuda/cuda-driver-api/group__CUDA__EXTRES__INTEROP.html
- `CUDA_EXTERNAL_MEMORY_BUFFER_DESC_v1`：
  https://docs.nvidia.com/cuda/cuda-driver-api/structCUDA__EXTERNAL__MEMORY__BUFFER__DESC__v1.html
- 本地：`vk-interop/vs-src/include/VSVulkan4.h`（VS 外部内存/时间线契约正文）
