# VapourSynth 导入外部 GPU 帧（输入侧零拷贝）实现记录

日期：2026-12-08
补丁：`docs/patches/0001-vs-import-gpu-frame.patch`（纯新增，371 行，0 删除）
源码树：`work/vk-interop/vs-src`（R82 + 补丁，非 git 仓库，故以补丁入档）

## 1. 为什么需要改 VS 核心

R82 的 GPU 侧 API 只有「导出」没有「导入」：

- `newGPUVideoFrame` 自己分配显存（`src/core/vsapi.cpp:1287`）
- `getGPUPlane` 拿到的是 `VSVulkanPlane{ VSVulkanBuffer buffer; stride; width; height }`，即线性 VkBuffer（`src/core/vsvulkanframe.h:47`）
- `exportGPUPlane` / `exportGPUSemaphore` / `waitGPUFrame` 全部是 VS → 外部方向（`src/core/vsapi.cpp:1443`）

所以 mpv 的解码帧（GPU 内）无法直接成为 VS 的输入帧，现状只能 `av_hwframe_transfer_data` 下载到内存、再由 VS 上传回显存。要消除这一次往返，必须在核心加一个「外部内存 → VS GPU 帧」的入口。

## 2. API 设计

```c
typedef struct VSVulkanImportedMemory {
    intptr_t handle;                 /* 外部 VkDeviceMemory 的 OPAQUE_WIN32 句柄 */
    int handleType;
    VkDeviceSize allocationSize;     /* 导出侧整块分配大小 */
    VkDeviceSize offset;             /* 平面在块内的起点 */
    VkDeviceSize size;               /* stride * height */
    ptrdiff_t stride;
    int memoryTypeIndex;             /* 导出侧内存类型，-1 交给驱动 */
    intptr_t readySemaphoreHandle;   /* 0 表示主机已写好 */
    int readySemaphoreHandleType;
    uint64_t readyValue;             /* 时间线信号量值 */
} VSVulkanImportedMemory;

VSFrame *newGPUImportedFrame(const VSVideoFormat *format, int width, int height,
    const VSVulkanImportedMemory *planes, int numPlanes, const VSFrame *propSrc, VSCore *core);
```

语义：

- 每平面一个 `VkDeviceMemory` 导入 + 在其 offset 上绑一个线性 buffer（usage 与核心自有平面一致：transfer src/dst + storage + device address，compute/transfer 家族 concurrent 共享，永不需要队列族转移）。
- 句柄成功导入后由核心 `CloseHandle`（fd 由驱动消费）。
- `readyValue != 0` 时，核心把该时间线信号量导入成 `VSVulkanTimeline` 并登记为平面的 producer pair，后续提交在 GPU 侧等待，主机不 stall。
- 帧生命周期结束时 `destroyBuffer` 对导入内存执行 `vkFreeMemory`，VS 拥有这次导入。
- 关键实现事实：**Vulkan 没有 `vkImportMemoryWin32HandleKHR` 函数**，导入就是 `vkAllocateMemory` 的 pNext 挂 `VkImportMemoryWin32HandleInfoKHR`；信号量才有 `vkImportSemaphoreWin32HandleKHR`。

## 3. 改动清单

| 文件 | 内容 |
| --- | --- |
| `include/VSVulkan4.h` | `VSVulkanImportedMemory` 结构；`VSVULKANAPI` 末尾 `newGPUImportedFrame` |
| `src/core/vsvulkan.h/.cpp` | `createBufferImported`、`importTimelineSemaphore`、`VSVulkanTimeline::createFromImport` |
| `src/core/vsvulkanframe.h/.cpp` | `createGPUPlaneImported`（校验 stride/size/offset） |
| `src/core/vscore.h/.cpp` | `VSFrame` 外部平面构造：接管平面所有权、登记 producer pair |
| `src/core/vsapi.cpp` | `vkNewGPUImportedFrame` 实现 + API 表注册 |

## 4. 验证

独立测试 `work/vk-interop/test/vs_import_test.c`（`60-vs-import-test.sh`）：

1. 自建 Vulkan 设备，创建 OPAQUE_WIN32 可导出 buffer（640x360，stride 640）+ 时间线信号量，写入灰阶图案并 signal value 1；
2. 句柄交给 `newGPUImportedFrame`，源滤镜 `ffGPUOutput` 产出 GPU 帧；
3. `std.GPUDownload` 取回 CPU 帧，逐字节比对。

结果：

```
imported plane: buffer=00000213815E39D0 size=230400 sem=0000021380069950 value=1
byte mismatches: 0 of 230400
RESULT: PASS   (rc=0)
```

即外部显存被 VS 在 GPU 上直接读取，一次 CPU 往返都没有。

## 5. 踩坑记录

- `VS_USE_LATEST_API` 必须定义，否则 `VSAPI` 里没有 `getVulkanAPI`。
- 链接 `-lvapoursynth` 会命中 MSYS2 旧 dll，`getVapourSynthAPI` 返回 NULL；测试改为 `LoadLibrary` + `GetProcAddress` 指向 `site-packages/vapoursynth/libvapoursynth.dll`。
- 自建 C 滤镜返回 GPU 帧必须用 `createVideoFilterEx2(..., ffGPUOutput, ...)`，否则 fatal。
- 自动插入 `GPUDownload` 只对声明了插件签名的滤镜生效（`src/core/vscore.cpp:2017`），C 滤镜要显式 `invoke(std, "GPUDownload", ...)`。
- 旧的 `libvapoursynth.dll` 被自己遗留的 mpv 进程占用，替换前需先结束。

## 6. 下一步

mpv 侧输入通道：解码帧（`AVVkFrame` 的平面）复制/映射成线性可导出 buffer，导出句柄 + 时间线信号量，交给 `newGPUImportedFrame`，替代 `vf_vapoursynth.c` 里的 `mp_to_vs` CPU 上传。
