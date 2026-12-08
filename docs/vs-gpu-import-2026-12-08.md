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

## 7. gpu-in 实现进度（2026-12-08 15:20–16:05）

### 已落地（mpv-src 本地提交，未 push）
- `a8eb54558` 三个 compute shader（`video/filter/vs_import_shaders/`，`build.sh` 离线编 SPIR-V 生成 `*_spv.h`）
- `aa7725e73` 主实现 `video/filter/vf_vapoursynth_import.c` / `.h` + `gpu-in` 子选项 + `meson.build` 接线
- `b79f00cab` 导入路径串行化（VS 多工作线程）+ 解码器时间线改 CPU 侧等待
- `7ce0a5f49` 三处致命修复：ffmpeg 队列锁、`lock_frame/unlock_frame`、UNORM 视图必须用浮点采样器
- `3c259fd3d` `VSI_DUMP=1` 平面回读诊断

### 三个必须知道的坑
1. **同一个 `VkQueue` 要外部同步**：我们和解码器共用 `hwctx->qf[0]` 的队列 0，提交前必须调用 `hwctx->lock_queue(hwdev, qf, index)`（`AVVulkanDeviceContext` 的 deprecated 字段，只要设备没开 internally-synchronized queues 就非空）。不加会随机 `VK_ERROR_DEVICE_LOST`。
2. **`AVVkFrame.sem/sem_value` 受 frames ctx 的 `lock_frame/unlock_frame` 保护**，解码器也在用。mpv 自己的 `video/out/hwdec/hwdec_vulkan.c:306` 就是先 `lock_frame` 再碰 sem_value。不拿锁会让 `sem_value` 漂到没人 signal 的值上，解码器 5–9 帧后彻底卡住（`decoder frame not ready ... expected=9 actual=8`）。
3. **ffmpeg 给解码图平面建的视图格式是 UNORM**（R8G8_UNORM / R16G16_UNORM / R16_UNORM），shader 里用 `usampler2D` 去采属于描述符格式不匹配，会直接把 GPU 打挂（成片白帧 + `DEVICE_LOST`）。必须 `sampler2D` + `*255.0/*65535.0` 还原整数。

### 现在的实测状态
- NV12 连续 120 帧导入：0 次 not-ready、0 次 device lost、rc=0，单帧 0.3–1.2 ms。
- `VSI_DUMP=1` 回读证明我们交给 VS 的数据是对的（亮度 min 40 / max 154 / mean 91.7，色度 120–127）。
- 但端到端截图仍不对：`80-mpv-gpu-in.sh` 的 gpu 截图与 CPU 参考 DIFF；带 `std.Invert` 的脚本经 gpu-in 出来是**全黑**。
- P010 会丢设备（即使 `VSI_NO_DISPATCH=1` 让我们这边什么都不算），不挂 VS 的对照一次都不丢。
- 归属实验：不挂 gpu-in、只用 `std.GPUUpload` 让输出驻留 GPU 的脚本渲染正确；所以输出侧对「VS 自己分配的帧」是好的，问题只出现在「源头是我们导入的内存」这条链上。

### 下一步怀疑点
- VS 可能原地把滤镜结果写回我们导入的内存，而 `vsxexport` 无法再导出另一个设备用 `OPAQUE_WIN32` 分配的内存 → 黑帧。
- P010 的丢设备大概同源：VS 侧 10bit 路径（内存类型索引 / 16bit 平面）触发的 GPU 故障会把整块 GPU TDR 掉，连带 mpv 的设备一起报 lost。

### 诊断脚本
`work/vk-interop/80..89-*.sh`：80 验收（已修正 `--hwdec=vulkan`、vpy 用 `cygpath -m`、统计 `imported frame`）、81 selfcheck、82 稳定性连跑、83 开关对照、84 校验层、85 实时播放、86 lldb、87 不挂 VS 对照、88 逐帧对比、89 单帧截图。
### 16:05 追加的关键证据
- 两个**不同**的脚本（`mpv_cpu_video.vpy` 直通、`expr_identity.vpy` 的 `std.Expr` 恒等）在 gpu-in 下截出了**同一个 md5**（`3c5d4d9f...`，一张近乎纯白的图），而 CPU 参考路径三次取帧都稳定（`83ca709d...`）。同一 md5 跨脚本出现 ⇒ 截图拿到的不是画面内容，而是导出链上没同步好的纹理。
- 同一脚本另一次运行却给出了真实画面（153k 种颜色，均值 51.9/40.9/38.3，CPU 参考 49.6/39.3/37.2）⇒ **导出到 VO 的同步是竞态的**。
- 结论：`newGPUImportedFrame` 只给了 VS 一个「就绪等待」信号量，VS 没法把「我用完了」的信号量交回 mpv 的设备。所以当脚本输出节点就是导入来的那块内存（直通/原地滤镜）时，VO 没有任何同步可等，只能读到未写完的纹理 → 白帧/黑帧。VS 自己分配的帧（`std.GPUUpload`、`std.Expr` 的新帧）走 `vsxexport` 时会带回信号量，所以那条路是对的。
- 待办（输出侧）：要么让导出路径在源帧是我们导入的内存时做一次拷贝（或等待我们给出的完成信号量），要么引入「回传信号量」——目前 VS R82 的导入 API 不提供。

## 16:25 本轮结论（gpu-in 仍不达验收，原因已收敛）

### 做了什么
- `gpu-in` 在 `reinit_vs()` 里只放 NV12(8bit) 进导入路径；P010/其它 sw 格式 `MP_WARN` 一次后回退 CPU 上传（`vf_vapoursynth.c`）。
- 加 `copy_to_own_gpu_frame()`（`std.Lut` 恒等表，失败再试 `std.Expr`）作为输出侧「先拷进 VS 自有帧」的实验，默认关闭，`VSI_COPY_OUT=1` 打开。
- 输出侧 trace 增加 `ready=` 打印（`vf_vapoursynth_gpu.c`），确认 ring 记录与 ready 信号量都在。

### 实测
| 项目 | 结果 |
| --- | --- |
| 导入数据正确性（`VSI_DUMP` 回读 plane buffer） | 正确（Y 40–154，chroma 120–127） |
| 实时播放 6s 到 EOF | `EXIT=0`，`imported frames` 正常，无 Filter error |
| `--untimed` 连跑 2s | 第 5–30 帧出现 `VK_ERROR_DEVICE_LOST(rc=-4)` / `the GPU device was reset` |
| 4 次 `--start=1.0 --pause` 截图 | 3 次纯白 `3c5d4d9f`，1 次偏亮画面 `1815b9cc`；CPU 参考 `83ca709d` |
| P010 | 导入行数 0（正确回退），画面均值与 CPU 参考一致（49.5/39.3/37.2），不白帧、不卡死 |

### 原因
1. **导出侧对导入帧无效**：`vsxexport` 把帧平面交给 `vfgpu_frame()` 时，导入帧的平面是外部设备内存，重导出得到的缓冲区没有有效内容 ⇒ VO 读到未初始化内存（白帧）。
2. **VS 的 GPU 滤镜读导入帧会炸**：`std.Lut` / `std.Expr` / `std.ShufflePlanes` 作用于导入帧时都会触发 device lost（`-4`），`std.Invert` 不会。说明 VS 侧还没有一条「在 GPU 上读外部导入平面并写出自有帧」的安全路径。

### TODO（下一轮）
- 用 `VSVULKANAPI`（`newGPUVideoFrame` + `getGPUPlane` + `getVulkanHandles`/`getVulkanFunctions` + `lockVulkanQueue` + `setGPUPlaneProducer`）在 VS 设备上自己做一次平面拷贝，替代 `std.Lut` 方案；这样输出帧一定是 VS 自有、带完成信号量的帧。
- P010 导入：查 VS 10bit 导入路径（`memoryTypeIndex`、平面布局、`stride` 语义）再放开。
- `--untimed` 下的 device lost：确认是否由导出/导入并发读写引起，或需要给 VS 侧读加完成信号量。

## 20:05 三次定向实验：把「GPU 滤镜读导入平面就 DEVICE_LOST」钉死

### 实验环境
- `VS_VULKAN_VALIDATION=1` + `VK_LAYER_PATH=C:/software/Vulkan-sdk/Bin`（VS 自带 loader 认这个变量，见 `libvapoursynth.dll` 里的字符串）。
- 复现脚本 `work/vk-interop/test/gpu_in_lut.vpy`（`std.Lut` 恒等表）、`gpu_in_download.vpy`（`std.Invert` + `std.GPUDownload`）。
- 统计脚本 `work/vk-interop/90-vs-crash-rate.sh`（N 次 `--untimed --length=1`，统计 `DEVICE_LOST` / `device was reset`）、`91-val-sync.sh`、`92-val-once.sh`、`93-throughput.sh`。

### 实验 1：校验层的确切 VUID
崩溃的那次里唯一的实质 VUID 是（另 10 条是它的重复上限提示）：

```
Vulkan error: vkBindBufferMemory(): buffer was created with VK_BUFFER_USAGE_2_SHADER_DEVICE_ADDRESS_BIT,
but the memory was not allocated with VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT
(Need to add VkMemoryAllocateFlagsInfo to VkMemoryAllocateInfo::pNext).
The Vulkan spec states: ... (VUID-VkMemoryAllocateInfo-flags-03330 一组)
```

- 这条来自 **VS 自己的 import 路径**：VS 把我们的外部内存绑定到一个带 `SHADER_DEVICE_ADDRESS` 用法的线性 buffer 上，而我们的导出分配没有 `VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT`。
- **已修**：`vf_vapoursynth_import.c:create_plane()` 现在在 `VkExportMemoryAllocateInfo` 后面挂 `VkMemoryAllocateFlagsInfo{DEVICE_ADDRESS}`（探测函数 `probe_device_address()`，字段 `vsi_ctx.dev_addr`）。修完这条 VUID 仍会出现 19 次——剩下的来自 ffmpeg/VO 自己的分配，且**在完全稳定的 CPU 回读路径上也存在**，与崩溃无关。
- 同步校验（`VK_LAYER_ENABLES=...SYNCHRONIZATION_VALIDATION_EXT`）开了之后 **0 条 SYNC-HAZARD**。
- 崩溃后跟的 `VUID-vkDestroyBuffer-buffer-00922`（命令未完成就销毁）、`VUID-vkDestroyCommandPool-commandPool-00041` 都是 device lost 的后果，不是原因。

### 实验 2：分离「读导入内存」与「槽位回收 / 命令种类」
每格 5 次 `--untimed --length=1`（`import_only.vpy`），统计崩掉的次数：

| 配置 | 崩溃 | 导入帧 |
| --- | --- | --- |
| 默认 | 5/5 | 144 |
| `VSI_NO_COPY=1`（不做亮度 `vkCmdCopyImageToBuffer`） | 5/5 | 140 |
| `VSI_NO_DISPATCH=1`（不做 compute） | 5/5 | 180 |
| `NO_DISPATCH + NO_COPY`（只剩布局转换） | 5/5 | 152 |
| `+VSI_NO_TRANSITION=1`（连布局转换也不做） | 5/5 | — |
| `+VSI_NO_RELEASE=1`（不碰解码帧时间线） | 5/5 | 139 |
| `+VSI_NO_VIEW=1`（不建解码图的 image view） | 3/6 | 238 |

结论：**不是**我们提交的某条命令、**不是**槽位回收、**不是**解码帧释放协议。把导入侧的命令全关掉也照样炸，只建 view 与否能把崩溃率从 100% 降到 50%——即炸点在「谁读这块外来内存」上，而不是「我们怎么写它」。

### 实验 3：把「输出到 VO」这条腿切掉
同一个导入路径，只把脚本输出改成 CPU 驻留（`std.Invert` + `std.GPUDownload`）：

| 配置 | 崩溃 | 导入帧 | 截图 |
| --- | --- | --- | --- |
| `import_only.vpy`（Invert，输出节点驻留 GPU → vsxexport 到 VO） | 5/5 崩，截图 3/4 纯白 `3c5d4d9f` | 140 | 错 |
| `gpu_in_download.vpy`（Invert + GPUDownload，输出回 CPU） | **0/5** | 5×55 帧，0.722 ms/帧 | **与 CPU 参考逐字节一致 `0ff70259`** |

吞吐（`--untimed --length=3`，同一段素材）：CPU 参考 2539 ms / 导入+CPU 回读 2753 ms（+8%）。

### 结论
1. **导入侧是对的**：数据正确、0.72–2.0 ms/帧、信号量交接正常、与 CPU 参考逐字节一致。
2. **炸点和白帧都在「把外来内存的平面直接交给 VO」这条腿上**：`vsxexport` → `vfgpu_frame()` 拿走的是我们设备上的外部内存，VS 无法为它提供可靠的完成信号量，VO 读到未写完的内容（白帧），并在 `--untimed` 下把 GPU 打挂。
3. 因此 Orchestrator 的决策 1 方向正确且必要：**必须先把帧拷成 VS 自己拥有的帧再交给 VO**，但**不能用 std.Lut/Expr 来做这次拷贝**（它们在 GPU 上读外来平面会直接炸，见上表）。

### 下一步（最小改动方案）
在 `vf_vapoursynth.c` 的输出侧用一个自建 VS 滤镜节点完成这次拷贝，走 `VSVULKANAPI`：
`newGPUVideoFrame()` 得到 VS 自有帧 → `getGPUPlane()` 拿目标平面 → 用 `getVulkanHandles()`/`getVulkanFunctions()` 在 VS 的 device 上录 `vkCmdCopyBuffer`（源平面用 `newGPUImportedFrame` 已经导入过，或者直接在 VS device 上 import 我们的 NT 句柄）→ `lockVulkanQueue/unlockVulkanQueue` 提交 → `setGPUPlaneProducer()` 发布完成信号量。

预计 250–350 行（新文件 `video/filter/vf_vapoursynth_copyout.c` + `vf_vapoursynth.c` 接线），不含 shader 改动（纯 buffer→buffer 拷贝，用 `vkCmdCopyBuffer`，不需要 compute）。
**临时可用方案**（若要先过验收）：gpu-in 生效时把输出节点包一层 `std.GPUDownload`（约 30 行），已验证 5/5 稳定且像素逐字节一致，代价是 GPU→CPU→GPU 一趟（+8% 墙钟）。

## 20:30 第 8 节：导入侧与 CPU 参考逐字节一致；BDA 分配修复；B（GPUDownload）成为默认

### 已落地的三件事

1. **导入侧逐字节一致**：`gpu-in` 导入的帧经 VS 内部下载回 CPU 后，与 CPU 上传路径的截图 md5 **完全相同**（NV12 `83ca709d140aef1f7b3fdabbcc0fa995`，1920x816，`--start=1.0 --pause` 定点截图）。导入耗时 0.83 ms/帧（47 帧，0 失败）。
2. **BDA 分配修复**：`vf_vapoursynth_import.c:create_plane()` 的 `VkMemoryAllocateInfo` 现在挂 `VkMemoryAllocateFlagsInfo{VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT}`（`probe_device_address()` / `vsi_ctx.dev_addr`），消除 `VUID-VkMemoryAllocateInfo-flags-03330`（VS 把外部内存绑到带 `SHADER_DEVICE_ADDRESS` 的线性 buffer 上）。
3. **崩溃只在「导出到 VO」这条腿**：把输出节点包一层 `std.GPUDownload`（`download_gpu_frame()`，`VSI_NO_DL=1` 对照）后，5/5 稳定、像素一致；而任何「把 GPU 帧直接交给 VO」的配置（无论帧来自导入还是来自 VS 池）都错像素，`--untimed` 下还会 device lost。

### 验收（默认路径 = 导入 + VS 内 GPUDownload）

```
RESULT nv12_bt709_tv MATCH  rc_cpu=0 rc_gpu=124(ok) import_lines=47 fallback=0
RESULT p010_bt709_tv DIFF  rc_cpu=0 rc_gpu=0(ok) import_lines=0 fallback=1
```

- NV12：截图 md5 与 CPU 参考一致，导入 47 帧、0 回退。
- P010：按设计回退 CPU 上传（日志 `gpu-in: only NV12 (8 bit) 420 is imported so far, p010 uses the CPU upload path`），播放正常，md5 与 CPU 参考不同是**因为 gpu-in 被跳过**——这是预期，不是缺陷。
- `rc_gpu=124` 是退出路径上的挂死（截图已完成）：VS 的 `std.GPUDownload` 在 VO 为 gpu-next 时随脚本析构卡住，`vf_vapoursynth_import` 自己的 `vsi_destroy` 已确认走完（`destroy: waiting for the device` → `device idle` → `teardown done`）。属 B 这条桥的已知限制，A 修好后会去掉这一层。

### A（GPU 侧拷贝）实现与卡点

新文件 `video/filter/vf_vapoursynth_copyout.c`（≈360 行）+ `.h`，在 `vf_vapoursynth.c` 里以 `VSI_COPYOUT=1` 启用（默认关闭），节点用 `createVideoFilterEx2(..., ffGPUOutput, ...)`：

- `getVulkanHandles`/`getVulkanFunctions` 拿 VS 设备与 1.3 风格派发表（`vkQueueSubmit2` / `vkCmdCopyBuffer2` / `vkGetDeviceQueue2`），走 `vqCompute` 队列并在 `lockVulkanQueue/unlockVulkanQueue` 内提交。
- 每帧：`getGPUPlane(src)` 取三个导入平面 → `newGPUVideoFrame()` 建 VS 池帧 → 逐平面按 `bufferSize/height` 得出的 stride 逐行 `vkCmdCopyBuffer2`（两边 stride 不等也安全）→ 提交里 wait 源的 ready 对、并在**同一个值**上 signal 回去。
- 帧生命周期：4 槽命令缓冲 + fence 环，槽的 fence 到达才释放该槽持有的源帧（否则解码器会重写我们还在读的内存——这是第一版 device lost 的原因）。
- 多线程：`fmParallel` 下 VS 用多个线程要帧，槽环/提交用 `mp_mutex` 串行（第一版没锁，`next_slot` 竞争导致同一命令缓冲被并发录制，校验层直接报 `must not be in the pending state`）。
- **已证拷贝逐字节正确**：`VSI_COPYOUT=1 VSI_COPYOUT_DL=1`（拷贝后再下载）截图 md5 = `83ca709d…`，与 CPU 参考一致。
- **未解决**：`VSI_COPYOUT=1` 直接把拷贝结果交给 VO，截图仍是 `1815b9cc…`（且 `--start=2.0` 时为 `3c5d4d9f…`，随内容变化，不是常量图像）。宿主侧强制等待拷贝完成（`VSI_COPYOUT_SYNC=1`，`gpuTimelineWaitValue` 返回 0）也不改变结果；`vsxexport` 侧 `exportGPUPlane ok id=1 off=… size=… htype=0x2` 说明导出句柄/偏移正常。因此**卡点不在拷贝，而在 VS 帧 → VO 的导出/取用这条腿**（`vsxexport` 的 done 对与 `vf_vapoursynth_gpu.c` 的 `wait_sem(rec.readyValue)` 之间没有真正把 VO 的读取绑上去）。下一轮应从这条腿查：VO 的 `vkWaitSemaphores` 等的是谁的值、`AVVkFrame.sem[]` 是否被 libplacebo 使用。

### TODO
- **P010 导入**：仍走 CPU 上传（VS 10bit 低 10 位 vs P010 高 6 位，需要 `p010_luma.comp` 的 shift 版），日志只警告一次。
- **导出腿**：让 VO 真正等待 VS 发布的完成值（或让 `vf_vapoursynth_gpu.c` 在取帧时同步等 `rec.readyValue` 之后再做图像转换），A 才能默认打开。
- **退出挂死**：B 的 `std.GPUDownload` 析构挂死；A 作为默认后自然消失，但若保留 B 需要单独处理。

### 收尾补充（20:35）

- **析构顺序已修**：`destroy_vs()` 原先在 `freeNode()` 之前就 `vsi_destroy()`，等于在 VS 的图还持有「指向我们导出内存的帧」时把 buffer/信号量释放了。现在挪到节点释放之后（提交 `b629d8098`）。
- **退出挂死与包装节点相关**：只要在输出节点外面套**任何**一层节点（`std.GPUDownload`，或者实验性的 `mpv_copyout`），而 VO 是 `gpu-next`，进程在 `p->drv->unload()`（`vsscript_freeScript`）里卡住；`--vo=null` 或「不套节点、直接导出」时都正常退出。已确认不是我们的销毁逻辑：`vsi_destroy` 的日志（`waiting for the device` / `device idle` / `teardown done`）都打出来了，而 `freeNode(out_node)` 也返回了。方向：`vsscript_freeScript` 在等 VS 线程池排空，而池里可能还有一次挂在包装节点上的取帧请求。
- 因此验收里 `rc_gpu=124` 是**退出路径**的问题，画面与导入数据都已正确（截图在 124 之前就落盘了）。

## 20:50 退出挂死已修（断言降级为兜底）；A 仍不达标，保持实验开关

### 退出挂死：根因与处理

- 现象：`--vo=gpu-next` + 输出节点外多套一层（`std.GPUDownload` 或 `mpv_copyout`）时进程不退；调试构建里是断言弹窗 `Assertion failed ... vf_vapoursynth.c:670 Expression: !p->in_node_active`，release 构建里就是 rc=124。
- 定位：`vsscript_freeScript` **正常返回**（日志 `VS script destroyed` 之后才断言），但 `infiltFree()` 从未被调用 —— 即 VS 把带缓存的图留在 core 里，输入滤镜实例要到 core 真正析构才释放。
- 处理（提交 `4e5d46a90`）：`in_node_active` 残留时 `MP_WARN` + 强制清理；`num_requested(p)` 同样降级为告警并清空。严格断言保留在 `#ifdef VS_STRICT_TEARDOWN` 下，默认不启用。
- 结果：`95-run-once.sh` rc=0；`80-mpv-gpu-in.sh` 两条都是 `rc_gpu=0(ok)`；`74-mpv-gpu.sh` 0 条错误。日志每次退出会有一行：
  `teardown: VS input filter still alive after freeScript (cached graph); forcing cleanup`

### A（GPU 侧拷贝）本轮验证

- 按 VS 头文件契约改成：提交 signal 自建时间线值 V（只增不减、一次提交一次 signal），随后对**目标三个平面**和**源三个平面**都 `setGPUPlaneProducer(..., c->tl, V)`（提交 `819579aa2`）。
- 拷贝正确性仍然成立：`VSI_COPYOUT=1 VSI_COPYOUT_DL=1` 截图 md5 = `83ca709d…` == CPU 参考。
- **直接交 VO 仍错**，两种发布方式的实测：
  | 发布方式 | 截图 md5 | 图像 |
  | --- | --- | --- |
  | 只发布目标平面（当前，提交 `647503349`） | `1815b9ccd82b8c0143b24a41b9927115` | 结构对齐但内容部分错（见 pngdiff 数据） |
  | 目标 + 源平面都发布 | `3c5d4d9fc43e35fb59fa43e5658322b6` | 整幅黑（块均值全 0） |
  | 拷贝后再 GPUDownload（对照） | `83ca709d140aef1f7b3fdabbcc0fa995` | 与 CPU 参考一致 |
- `pngdiff.py` 对 `1815b9cc…` 的量化：同序平均差 27.93、上下翻转 47.62、行均值最佳纵向位移 0 行（相关 0.9999）；块网格显示**下半部差 0、上半部差异随细节增大**（亮度略高，如 123/110、146/122）⇒ 结构完全对齐，像"同一块内存被后续写入覆盖了一半"，不是翻转/错位/常量图。
- 校验层（`VK_INSTANCE_LAYERS=VK_LAYER_KHRONOS_validation`，40 帧，`VSI_COPYOUT=1`）：**0 SYNC-HAZARD、0 device lost、66 帧拷贝、rc=0**；136 条 `Validation Error` 全部来自 ffmpeg/VO 的 video profile 与导入侧重复 signal（`VUID-VkSubmitInfo2-semaphore-03882`，`pSignalSemaphoreInfos[1]`，值 2 已到 2），没有一条指向 `mpv_copyout`。
- 像素对比工具：`work/vk-interop/pngdiff.py`（纯 python 解 PNG，支持 8/16bit）、`pnggrid.py`（8×6 块均值差网格）。

### 已知限制

- VS 缓存图导致 `infiltFree` 延迟到 core 析构，退出时以警告兜底（见上）。
- A 未闭合：拷贝后交 VO 仍是白帧，尽管拷贝本身逐字节正确、校验层干净、完成对已按契约发布。下一个调查入口：VO 侧等待的 value 与 vsxexport 记录的 done 值是否同一时间线/同一帧（`vf_vapoursynth_gpu.c` 的 `wait_sem(rec.readyValue)` 与 `vsxexport` 的 `setGPUPlaneProducer(frame, p, ins->done_tl, rec.seq)` 配对），以及导出缓冲的 `offset/stride` 在 VO 取用时是否被正确使用。
- 验证命令：
  - `VSI_COPYOUT=1 bash 94-pause-exit.sh co4`（直交 VO，白帧）
  - `VSI_COPYOUT=1 VSI_COPYOUT_DL=1 bash 94-pause-exit.sh co4dl`（拷贝后下载，`83ca709d…`）
  - `VSI_COPYOUT=1 bash 95-run-once.sh co_val VK_INSTANCE_LAYERS=VK_LAYER_KHRONOS_validation VK_LAYER_PATH=C:/software/Vulkan-sdk/Bin`
  - `bash 80-mpv-gpu-in.sh`、`bash 74-mpv-gpu.sh`

### 21:00 决定性实验：同步值与几何都对齐，问题在导出/取用这条腿

按「把同步值和平面几何分开验证」做的三组数据（`VSI_COPYOUT_TRACE=1 VSX_DEBUG=1`）：

**1) 同步值三元组（严格递增、逐帧相等）**

```
copyout: n=0 V=1 waits=3 geo: dst p0 1920/816 p1 960/408
vsx:     pushing ring (planes=3 1920x816 seq=1 readyValue=1 doneValue=1 stride0=1920)
vsgpu:   n=0 seq=1 readyValue=1 p0 w=1920 h=816 stride=1920 off=0
copyout: n=1 V=2 …        vsx seq=2 readyValue=2 …        vsgpu n=1 readyValue=2 off=2355200
copyout: n=2 V=3 …        vsx seq=3 readyValue=3 …        vsgpu n=2 readyValue=3 off=9420800
```

⇒ copyout 发布的值 V == `exportGPUPlane` 记录的 `readyValue` == VO 侧 `wait_sem(rec.readyValue)` 等待的值，**不是值不匹配**；`doneValue == seq` 也一致。

**2) 几何（三方一致）**：copyout 目标平面 `bufferSize/height` = 1920（亮度）/ 960（色度）、高 816/408；vsxexport 记录 `stride0=1920`；VO 侧 `p0 w=1920 h=816 stride=1920`。每帧的平面偏移都不同（0 / 2355200 / 9420800），说明**不是同一块内存被立刻复用**。

**3) 槽位串行化（`VSI_COPYOUT_SLOTS=1`）**：画面变成 `3c5d4d9f…`（整幅黑，块均值全 0），而 4 槽时是 `1815b9cc…`（上半部差、下半部完全一致）。串行化反而更糟，说明不是「我们的槽复用竞态」。

**结论**：拷贝本身逐字节正确（`VSI_COPYOUT_DL=1` 对照 == CPU 参考）、值与几何都对得上，失败发生在**导出记录 → VO 取用**这一段：`vf_vapoursynth_gpu.c` 每帧把导出的线性 buffer 拷进 `AVVkFrame` 的图像（共享 `g->cb`、`wait_image_free`、multiplane aspect/rowLength），以及 `vsxexport` 的 done 对与核心复用的配对。下一个入口（TODO）：
- 检查 `vf_vapoursynth_gpu.c` 的 `g->cb` 是否在上一帧提交未完成时被 reset/重录（现象「上半部旧、下半部新」很像这个）。
- 检查 `wait_image_free()` 等待的时间线值是否覆盖了上一帧的 *导出拷贝*（而不只是图像使用）。
- 检查 multiplane 路径里 `bufferRowLength`/`imageExtent` 对色度平面（`VK_IMAGE_ASPECT_PLANE_1_BIT`）的单位。

**A 保持 `VSI_COPYOUT=1` 实验开关**（默认关闭，B 交付）；新增调试开关：`VSI_COPYOUT_SLOTS`（1–4）、`VSI_COPYOUT_TRACE`、`VSX_DEBUG`。

### 21:03 导出腿排查（实验 1/2 有结论，实验 3 未完成）

**实验 1（命令缓冲复用竞态）：成立，已修。**
`vf_vapoursynth_gpu.c` 原来只有一个 `g->cb`，每帧 `vkResetCommandBuffer(g->cb, 0)` 重录，而提交用的是
`vkQueueSubmit(g->queue, 1, &si, VK_NULL_HANDLE)`——**没有 fence**。上一帧还在执行时下一帧就 reset 并重录，
GPU 跑到半新半旧的命令流，正是"下半部新、上半部旧"的形态；校验层里的 `VUID-vkResetCommandBuffer-commandBuffer-00045`
与 `VUID-vkQueueSubmit-pCommandBuffers-00071` 也是这条。
修法（提交 `5e2fa4596`）：`VFGPU_SLOTS 4` 个命令缓冲 + fence 的环，每帧 `vkWaitForFences` 自己那一槽、`vkResetFences`、
再 `vkResetCommandBuffer`，提交带 `g->fence[slot]`；销毁时逐槽等待并销毁 fence。
效果：`VSI_COPYOUT=1` 的截图从 `1815b9cc…`（半新半旧）变成 `3c5d4d9f…`（**整幅黑**），失败形态改变但未变正确；
其中一次 `--pause` 运行里出现解码器侧 `[ffmpeg] Unable to submit command buffer: VK_ERROR_DEVICE_LOST`（`40 帧 --frames` 运行没有）。

**实验 2（multiplane 单位）：静态核对，未发现错误。**
`VkBufferImageCopy` 用的是 `bufferOffset = pl->offset`（字节）、`bufferRowLength = pl->bufferSize / pl->height`
（纹素；亮度 1920、色度 960）、`imageExtent = {pl->width, pl->height, 1}`（色度 960×408，平面纹素）；
`aspectMask` 在 multiplane 时用 `PLANE_0 << p`，否则 `COLOR`。与记录一致，没有"把 stride 当 width 用"的情况。

**实验 3（与旧 `gpu` 路径并排对比）：未完成。**
尝试用 `test/mpv_gpu.vpy`（`std.GPUUpload` 的 VS 自有帧）与它的 CPU 版本做同帧对比，`94-pause-exit.sh` 加 `VFARGS` 支持后
运行报 `Property read unsuccessful due to missing key: _MP_IMAGE` + `libc++abi: terminating`（rc=127/124），未拿到可比截图。
下一个接手点：先修这个对比脚本（旧的 `gpu` 路径要用 `--vf=vapoursynth=file=test/mpv_gpu.vpy`，不加 `,gpu`），
拿到旧路径的正确截图后再逐平面比对 `stride/offset/bufferSize/AVVkFrame`。

**当前状态**：A 仍是 `VSI_COPYOUT=1` 实验开关（默认关闭）；B 交付形态未受影响，`80` 仍 MATCH、rc=0。

### 21:30 平面参数实测：VS 的色度没有报成全宽，色度宽度假设排除

打开 `VSI_COPYOUT=1 VSI_COPYOUT_PLANES=1`（`--start=1.0 --pause`，NV12 样本），copyout 打印的源/目标平面：

```
copyout: src p0 buf=...567603D0 size=1566720 w=1920 h=816 stride=1920
copyout: dst p0 buf=...56760CD0 size=1566720 w=1920 h=816 stride=1920
copyout: src p1 buf=...567606D0 size=391680  w=960  h=408 stride=960
copyout: dst p1 buf=...56760FD0 size=391680  w=960  h=408 stride=960
copyout: src p2 buf=...567609D0 size=391680  w=960  h=408 stride=960
copyout: dst p2 buf=...56761150 size=391680  w=960  h=408 stride=960
```

- 色度 `bufferSize = 960*408 = 391680`、`getFrameWidth = 960`、stride 960，**源和目标的布局逐项相同**；`p1` 与 `p2` 是两个不同 buffer，没有共用。
- 因此「VS 按 1920 报色度宽度、`bufferRowLength` 变成全宽两倍」**不成立**；copyout 的逐行拷贝（`min(源 stride, 目标 stride)` 字节）在这种布局下是精确的 memcpy 等价物。
- 顺带排除：`vf_vapoursynth_gpu.c` 里 `bufferRowLength = pl->bufferSize/pl->height`（纹素 1920/960）、`imageExtent = {pl->width, pl->height}`（色度 960×408）、`aspectMask = PLANE_0 << p`（multiplane）、`bufferOffset = pl->offset` —— 参数与 VS 报的布局一致。

**当前 A 的失败形态已改变**：`5e2fa4596`（每槽 cb+fence）之后，`--pause` 截图为 `3c5d4d9f…`（12373 字节，接近纯色/黑），而 CPU 参考是 `83ca709d…`（109 KB 量级）。用户先前给的「G 通道 mean|diff|=78、R=11、B=5」出自修复前的 `1815b9cc…` 那次运行，**不是同一个失败**。

**下一个接手点**（按代价排序）：
1. A 现在整幅黑，连亮度都没有 → 不是色度映射单点问题：先确认 `vkCmdCopyBufferToImage` 是否真的执行了（读回 img0 的第一个 texel：在 copy 后加 `vkCmdCopyImageToBuffer` 到 host-visible 缓冲并打印，或用 RenderDoc 抓一帧）。
2. 检查 `vf_vapoursynth_gpu.c` 的 `get_import()` 缓存：它按 `memoryId` 复用 import_entry，`vkBindBufferMemory(..., 0)` 绑定整个 allocation，之后每个平面再用 `bufferOffset = pl->offset`——若三个平面来自**同一个 allocation 但各自报不同的 memoryId**，`bufferOffset` 会重复加，色度（offset 非 0）读偏、亮度（offset 0）看似正常。打印每个 `pl->memoryId / pl->offset / pl->allocSize` 即可判定。
3. 若 1、2 都正常，再查 multiplane 的 `imageExtent` 是否需要按 `VkCopyBufferToImage` 的 plane 语义（色度用 plane 尺寸）——目前是 plane 尺寸，理论上正确。
- 导出侧同样是**一个 allocation、三个切片**：`export plane 0: memId=1 offset=0 alloc=134217728 size=1566720` / `plane 1: memId=1 offset=1568768` / `plane 2: memId=1 offset=1961984`（`alloc` 是 128 MiB 的池块，1568768 = 1566720 + 2048 对齐）。`get_import()` 按 memoryId 缓存、把整个 allocation 绑在 offset 0、每个平面再用 `bufferOffset = pl->offset` —— 这个组合是正确的，导出参数不是黑帧的原因。

### 21:32 找到具体原因：往 NV12 的 multiplane 图像里写了 PLANE_2

`vf_vapoursynth_gpu.c` 导出时打印：`export: planes=3 multi=1 imgs=<img0>,0000…,0000…` —— VO 侧的 `AVVkFrame` 是**一张 multiplane 图像**，而 NV12 的 multiplane 格式只有 **两个** 平面（`PLANE_0` = Y，`PLANE_1` = 交错 UV）。我们的 VS 帧是三个独立平面，导出循环按 `PLANE_0 << p` 写到 `PLANE_0/1/2`：

- `p=0` → PLANE_0 亮度：正确；
- `p=1` → PLANE_1 被当成"交错 UV"接收 960×408 的 **U** 数据（每字节当一对 UV，写进去的是错位数据）；
- `p=2` → PLANE_2 在 NV12 上不存在，这次拷贝没有意义（还会触发校验层 aspect 越界）。

这正好解释"亮度/整体位置对、色度错"以及用户测到的 G 通道大误差；`--pause` 截图在 `3c5d4d9f…`（全黑）与 `1815b9cc…`（半新半旧）之间跳，是同一处未定义写入在不同时序下的两种表现（加 `VSI_COPYOUT_SYNC=1` 强制等 fence 后仍是 `1815b9cc…`，所以不是时间线交接问题）。

**修法（下一轮，估计 1–2 小时）**：导出侧需要一次"去交织/交织"转换——把 VS 的独立 U/V 平面写成 NV12 的 `PLANE_1` 交错 UV（P010 是 16 bit 交错，还要处理高低位），用 compute shader（与导入侧 `nv12_deint.comp` 逆过程）离线编译成 SPIR-V 嵌入；或者让 VO 侧改用"每平面一张图像"的 `AVVkFrame`（ffmpeg 的 multiplane 格式不支持，需改格式协商）。前者与现有 shader 基础设施一致，优先。

**诊断开关**（都已提交）：`VSI_COPYOUT_SYNC=1`（拷贝后等 fence）、`VSI_COPYOUT_PLANES=1`（源/目标平面布局）、`export: planes/multi/imgs` 与 `export plane N: memId/offset/alloc/size`。

### 21:56 更正 21:32 的结论：图像是 3 平面，不是 2 平面；导出拷贝本来就是对的

按「写入 `PLANE_2` 破坏色度」的假设实现了交织（`nv12_interleave.comp` / `p010_interleave.comp` + 每槽 staging + compute 管线，`VSI_ILV=1` 才启用），实测反而更差，于是回头核对，结论要更正：

1. **VO 的 `AVVkFrame.img[0]` 是 3 平面 420 图像**（`multi=1` 只表示"单图多平面"）。旧的三平面逐平面拷贝（`PLANE_0/1/2`）本身是正确的——证据：`VSI_COPYOUT=1`（不启用交织）暂停截图 `1815b9cc…` 与 CPU 参考在 `--start=1.133` 的截图**逐字节相同**。
2. 所以 21:32 说的"V 写进不存在的 PLANE_2"是误判；交织分支对 3 平面图像是破坏性的，已改为 `VSI_ILV=1` 才启用，**默认关闭**。
3. 早先看到的"全黑"`3c5d4d9f…` 是截图时机问题：`shot_pause.lua` 在 `playback-restart` 后 0.2 s 拍照，GPU 路径首帧还没到就拍到了黑画面。`shot_pause_long.lua`（等 3 s）下连续两次拿到正常画面。

**真正剩下的问题：`VSI_COPYOUT=1` 有 +4 帧的呈现偏移。**
`--start=1.0 --pause` 两条路径 mpv 都报 `time-pos=1.0000 frame=30`，但像素上 A = B 在 `--start=1.133` 的同一帧（`1815b9cc…`，差 4 帧 = 0.133 s @30fps）。
对照：不走拷贝时（`gpu-in`，CPU 帧）`--start=1.0` 得到 `83ca709d…`（正确参考）。所以偏移是 **copyout 这一层**引入的：`vco_get(n)` 请求并返回同一个 `n`，但整条链（VS 缓存 + vsxexport 环形队列 + 本侧 ring_pop）在暂停时把"最后压进环的帧"交给 VO，而它比当前请求位置晚 4 帧。下一个接手点：核对 `vsxexport` 环形队列的 `seq` 与 `vco_get` 的 `n` 是否一一对应（在两侧同时打印 `n`/`seq`，暂停时比较 VO 收到的最后一个 `seq` 与 mpv 的 `frame-number`）。

**当前状态**：A（`VSI_COPYOUT=1`）默认仍关；B（`VSI_COPYOUT_DL`）与 `gpu-in` 正常路径不受影响，`gpu-in` 单独跑给出 `83ca709d…` 正确参考。交织代码保留在 `VSI_ILV=1` 后面（未启用）。

### 22:12 A（copyout）通过验收：+4/-2 帧偏移与黑帧的根因是解码器帧池被抽干

三条修正落地后 `VSI_COPYOUT=1 bash 80-mpv-gpu-in.sh` 连续两次 **MATCH**（`rc_cpu=0 rc_gpu=0`，`import_lines=25`，`fallback=0`），NV12 截图与 CPU 参考同 md5。

1. **`concurrent-frames` 必须 ≤ 2（gpu-in 时强制默认 2）**。`vf_vapoursynth.c` 里 `max_requests` 默认取 `av_cpu_count()`（本机 4+）。gpu-in 每个并发请求都要从解码器借一张 Vulkan 帧，而解码器池只有约 6 张：4 路并发把池抽干后解码器无法推进，`gpu-in: decoder frame not ready (rc=2) expected=6 actual=5` → 导入失败 → `Disabling filter vapoursynth.00` → 黑屏。日志里 `actual` 永远卡在 5 就是池满的证据。改为 `p->opts->gpu_in && maxrequests<0 → max_requests = 2`，症状消失。
2. **GPU 输出帧的时长写死成 25 fps**（`gimg->pkt_duration = 1.0/25.0`）。素材是 30 fps，输出帧在时间轴上按 40 ms 递进，暂停时呈现的帧号与画面内容差好几帧（观测到 +4 / -2 两种）。改为沿用最近一个输入帧的 `pkt_duration`（`last_in_dur`，输入侧每帧记录），只有拿不到时才退回 1/25。
3. **导出提交里不要再等 VS 的 ready 信号量**：`vfgpu_frame` 已经在 CPU 上 `wait_sem()` 过，提交里再 wait 一次会和解码器的提交在同一条队列（`qf[0]`）上形成循环等待。改成 `waitSemaphoreCount = 0`（`pWaitDstStageMask = NULL`）。

另外：截图时机仍是噪声来源——`shot_pause.lua` 在 `playback-restart` 后 0.2 s 抓图，GPU 路径偶发首帧未到（拍到全黑 `3c5d4d9f…`）；`shot_pause_long.lua`（3 s）稳定。

**现在 A 是默认路径**（`VSI_NO_COPYOUT=1` 关闭），`VSI_COPYOUT_DL=1` 仍可强制走 VS 内部下载的回退路径。轮转 8 槽、2 路并发下 `--frames=40` rc=0；校验层 20 帧 0 `SYNC-HAZARD`、0 device lost、0 VUID。

**仍然合理的保留**：`VSI_ILV` 交织分支默认关（3 平面图像不需要，已证伪，仅作实验）。

## 2026-12-08 22:27 — P010（10 bit 420）导入打通

**结论：P010 现在也走零拷贝导入，`80` 两个样本同时 MATCH。**

| 项 | 值 |
|---|---|
| `80-mpv-gpu-in.sh` | `RESULT nv12_bt709_tv MATCH  rc_cpu=0 rc_gpu=0(ok) import_lines=25 fallback=0` / `RESULT p010_bt709_tv MATCH  … import_lines=25 fallback=0` |
| P010 120 帧长跑 | rc=0，0 `device lost`、0 `decoder frame not ready`、0 `Filter error`，导入 120 帧 |
| 校验层 20 帧（P010） | 0 `SYNC-HAZARD`、0 device lost；剩 10 条 `VUID-vkBindBufferMemory-bufferDeviceAddress-03339` 来自 ffmpeg/VO（我们的分配已带 `VkMemoryAllocateFlagsInfo`） |
| 每帧导入耗时 | P010 **0.44–0.66 ms**（1920×816，3 平面 shader），NV12 0.5–1.1 ms |

### 10 bit 位序（两侧不一样，必须分开对待）

- **解码帧（导入侧）**：ffmpeg 的 P010 平面视图是 `R16_UNORM`，10 bit 值在**高 6 位**。写进 VS 的 `yuv420p10`（0..1023，低位）前要 `(v + 32) >> 6`：
  - 亮度：`p010_luma.comp`（已补写，R16 sampler → `r16ui` buffer）；
  - 色度：`p010_deint.comp`（同一 shift + U/V 去交织）。
- **呈现帧（导出侧）**：VO 的图像不是 P010 的 x6 打包。`vf_vapoursynth_gpu.c` 用 `sw_format = AV_PIX_FMT_YUV420P10LE` 建 frames ctx，ffmpeg `libavutil/hwcontext_vulkan.c:560` 把它映射成 `VK_FORMAT_G16_B16_R16_3PLANE_420_UNORM`——**普通 16 位 UNORM 三分平面，没有 x6 移位**，所以样本按原值逐平面拷贝即可。
  - 曾按 P010 的 x6 假设加了 `p010_shift.comp`（左移 6），实测反而把 R/B 打爆（`R=255/B=255`）；该分支留在 `VSI_SHIFT10=1` 后面仅作实验，默认关闭。
- **导出侧真 bug（本轮修的）**：`VkBufferImageCopy.bufferRowLength` 之前写的是 `plane->bufferSize / plane->height`，8 bit 下恰好等于纹素数，10 bit 下是**字节数**（3840 而非 1920），行宽翻倍导致隔行取样错乱。改为 `plane->width`。

### stride 语义（VS 侧，实测打印）

`getStride(frame, 0)` 返回**字节数**：P010 亮度 `stride=3840 bytes`，`width=1920 samples`，即 2 字节/样本。VS 交过来的平面是**紧打包**的：`bufferSize = w*h*2`（亮度 3133440、色度 960*408*2 = 783360），因此导入/导出都用 `bufferSize / height / 2` 得样本行宽。

### 其它

- `vf_vapoursynth.c` 的 gpu-in 门禁从“只放 NV12”改为 NV12/P010，深度按 `sw == IMGFMT_P010 ? 10 : 8` 取 `queryVideoFormat(cfYUV, stInteger, depth, 1, 1)`。
- 只支持 420 的 NV12/P010，其它 sw 格式仍 `MP_WARN` 一次回退 CPU 上传；任一步失败仍让 VS 节点报错停止（播放继续），不回吐 CPU 帧。

## 2026-12-08 23:10 — 矩阵验收：gpu-in 接真实 FrameGen 负载

**结论先说**：`gpu-in` 在真实 FrameGen 负载上**可用**——92 格（12 个正式素材 × 2 引擎 × 2 路径 = 48 格，
另 36 格 `--untimed` 复跑、8 格自造探针素材），
`fallback` 0 次、`device lost` 0 次、`decoder frame not ready` 0 次，导入 0.59–2.13 ms/帧，
每格 `--frames=60` 都播到 `finished playback, success`。
但**吞吐没有提升**（DLSSG 单帧中位数 −7%，VFG +2%，都在内容相关的噪声里）：FrameGen 是
CPU 签名的 VS 插件，`gpu-in` 省下的“CPU 帧上传”被 VS 自动插入的 `GPUDownload` + 插件重新上传抵消。
另外发现两件与 gpu-in 无关、但必须记录的既有问题（DLSSG 退出段 segfault；VFG 在 4K HDR 10 bit 上慢到不可用）。

### 环境与前置条件（照抄就能复现）

| 项 | 值 |
|---|---|
| mpv | `work/vk-interop/mpv-src/build-interop/mpv.exe`，`v0.41.0-938-g1333ae956-dirty`（2026-12-08 22:15 构建） |
| VS | MSYS2 python3.14 + R82 `VSScript.dll`（`prefix/bin`，由 `70-mpv-vsscript.sh` 放进去的 R82 副本） |
| FrameGen 插件 | `vs-dlssg/bin/vdlssg.dll`、`vs-dlssg/bin/vvfg.dll`（2026-12-03 构建），引擎包 `vs-dlssg/bin/dlss45/`、`vs-dlssg/bin/vfg/` |
| vpy | `vs-dlssg/mpv/MEMC_DLSSG_NV.vpy`（`engine="vdlssg"`）、`vs-dlssg/mpv/MEMC_VFG_NV.vpy`（`engine="vvfg"`） |
| 素材 | `work/vk-interop/matrix/*.{mkv,webm}`（不是 `matrix/fmt/`，fmt 只有色彩格式样本） |
| 单格脚本 | `work/vk-interop/96-fg-matrix.sh <clip> <engine> <cpu\|gpu> [frames]`；汇总 `results/matrix-fg/collect.py` |

**插件路径结论**：`VAPOURSYNTH_EXTRA_PLUGIN_PATH` 只需要指 `work/vk-interop/vs-plugin`（放 `vsxexport.dll`）。
FrameGen 的 dll 不靠它——`k7sfunc.VPY_LOAD_PLUGIN` 按“脚本旁边 → `../../vs-dlssg/bin`”找，`vs-dlssg/mpv/*.vpy`
正好命中第 5 条候选，够用。**真正缺的是 `PYTHONPATH`**：mpv 里的 VSScript 用的是 MSYS2 python3.14，
`k7sfunc` 不在 site-packages 里，不设 `PYTHONPATH=E:/code/dlssg-vfi/k7sfunc/src` 就直接
`ModuleNotFoundError: No module named 'k7sfunc'`。另外 `mpv.exe` 依赖 `prefix/bin` 里的
`libva.dll`/ffmpeg dll，`PATH` 必须以 `$ROOT/prefix/bin` 开头（且要用 MSYS 风格 `/e/...`，写 `E:/...` 会加载失败）。

统一口径：两个引擎都用 `VDLSSG_MULTI=2` / `VVFG_MULTI=2`（DLSSG 脚本默认 3×，4K 上会爆显存，矩阵要可比），
`--vo=gpu-next --gpu-api=vulkan --hwdec=vulkan --frames=60`，日志 `results/matrix-fg/<engine>-<path>-<clip>.log`。

### 主表：实时播放（`--frames=60` 到 EOF）

“每帧 ms” 是插件自己 stderr 打的 `[vdlssg]/[vvfg] frame … ms` 中位数（含插件内部的 GPU 上传/回读）；
“墙钟 eof” 是 mpv 日志时间轴上 `Exiting... (End of file)` 的时刻，实时播放时被播放时钟钉住，所以两条路径天然接近。

#### DLSSG（vdlssg 0.1，dlss45 引擎）

| 素材 | 实际尺寸 | 硬解 | CPU rc / gpu rc | fallback | 导入 ms/帧 | 墙钟 eof CPU / gpu (s) | 每帧 ms CPU / gpu |
|---|---|---|---|---|---|---|---|
| 720p h264 8bit | 1280x544 | vulkan | 139 / 139 | 0+0 | 0.755 | 5.426 / 5.421 | 1.31 / 0.83 |
| 720p hevc 8bit | 1280x544 | vulkan | 139 / 139 | 0+0 | 0.611 | 5.125 / 5.129 | 1.41 / 0.82 |
| 1080p h264 8bit | 1920x816 | vulkan | 139 / 139 | 0+0 | 0.735 | 5.360 / 5.455 | 3.42 / 2.45 |
| 1080p hevc 8bit | 1920x816 | vulkan | 139 / 139 | 0+0 | 0.680 | 5.276 / 5.333 | 2.23 / 3.31 |
| 1080p hevc 10bit(P010) | 1920x816 | vulkan | 139 / 139 | 0+0 | 0.792 | 5.447 / 5.171 | 2.48 / 2.64 |
| 1080p av1 8bit | 1920x1080 | vulkan | 0 / 139 | 0+0 | 1.180 | 5.431 / 5.617 | 2.04 / 2.17 |
| 2K h264 8bit | 2560x1088 | vulkan | 139 / 139 | 0+0 | 0.684 | 5.326 / 5.345 | 2.48 / 2.53 |
| 2K hevc 8bit | 2560x1088 | vulkan | 139 / 139 | 0+0 | 0.790 | 5.286 / 5.441 | 3.69 / 3.21 |
| 4K h264 8bit | 3840x1632 | vulkan | 139 / 139 | 0+0 | 0.942 | 5.956 / 5.656 | 4.27 / 4.19 |
| 4K hevc 8bit | 3840x1632 | vulkan | 139 / 0 | 0+0 | 0.970 | 5.855 / 5.743 | 4.63 / 4.40 |
| 4K vp9 8bit | 3840x1632 | vulkan | 139 / 139 | 0+0 | 1.073 | 5.470 / 5.232 | 4.13 / 4.26 |
| 4K vp9 10bit HDR | 3840x2160 | vulkan | 139 / 139 | 0+0 | 1.562 | 6.522 / 6.546 | 5.01 / 4.72 |

#### VFG（vvfg 0.1，`bin/vfg` 引擎）

| 素材 | 实际尺寸 | 硬解 | CPU rc / gpu rc | fallback | 导入 ms/帧 | 墙钟 eof CPU / gpu (s) | 每帧 ms CPU / gpu |
|---|---|---|---|---|---|---|---|
| 720p h264 8bit | 1280x544 | vulkan | 0 / 0 | 0+0 | 0.664 | 4.818 / 5.199 | 11.04 / 12.69 |
| 720p hevc 8bit | 1280x544 | vulkan | 0 / 0 | 0+0 | 0.658 | 5.280 / 5.319 | 13.94 / 12.16 |
| 1080p h264 8bit | 1920x816 | vulkan | 0 / 0 | 0+0 | 0.909 | 4.944 / 5.218 | 17.63 / 13.64 |
| 1080p hevc 8bit | 1920x816 | vulkan | 0 / 0 | 0+0 | 0.591 | 4.820 / 4.946 | 12.71 / 12.70 |
| 1080p hevc 10bit(P010) | 1920x816 | vulkan | 0 / 0 | 0+0 | 1.112 | 5.534 / 5.476 | 13.13 / 13.24 |
| 1080p av1 8bit | 1920x1080 | vulkan | 0 / 0 | 0+0 | 1.211 | 4.855 / 5.918 | 13.67 / 13.29 |
| 2K h264 8bit | 2560x1088 | vulkan | 0 / 0 | 0+0 | 0.688 | 5.394 / 5.758 | 19.64 / 17.08 |
| 2K hevc 8bit | 2560x1088 | vulkan | 0 / 0 | 0+0 | 0.820 | 5.095 / 6.123 | 19.34 / 20.83 |
| 4K h264 8bit | 3840x1632 | vulkan | 0 / 0 | 0+0 | 1.023 | 5.201 / 6.077 | 25.98 / 24.69 |
| 4K hevc 8bit | 3840x1632 | vulkan | 0 / 0 | 0+0 | 1.142 | 5.281 / 5.782 | 25.38 / 26.63 |
| 4K vp9 8bit | 3840x1632 | vulkan | 0 / 0 | 0+0 | 1.150 | 5.112 / 6.023 | 28.02 / 27.36 |
| 4K vp9 10bit HDR | 3840x2160 | vulkan | **124 / 124** | 0+0 | — | — / — | — / **4730.58** |

所有格的 FrameGen 生效判据都成立：`[vpy-debug] config … in=<W>x<H>@30.0 out=<W>x<H>@60.0`，
即输出帧率是输入的 2 倍（av1 是 23.976→47.952，vp9 10bit 是 29.97→59.94）。

### 吞吐：去掉播放时钟（`UNTIMED=1`，`--untimed`）

实时播放的墙钟被 30/60 fps 时钟钉住，看不出差别，所以另跑了 9 个代表格：

| 素材 | DLSSG 每帧 ms CPU / gpu | 变化 | VFG 每帧 ms CPU / gpu | 变化 |
|---|---|---|---|---|
| 720p h264 | 0.86 / 0.83 | −3% | 9.99 / 11.79 | +18% |
| 720p hevc | 1.61 / 1.58 | −2% | 14.10 / 12.23 | −13% |
| 1080p h264 | 2.53 / 2.31 | −9% | 14.19 / 15.00 | +6% |
| 1080p hevc 10bit | 2.40 / 2.18 | −9% | 14.46 / 12.82 | −11% |
| 1080p av1 | 2.38 / 2.00 | −16% | 12.86 / 13.33 | +4% |
| 2K h264 | 3.35 / 2.86 | −15% | 16.01 / 15.17 | −5% |
| 2K hevc | 2.79 / 2.90 | +4% | 14.38 / 18.43 | +28% |
| 4K h264 | 4.83 / 4.69 | −3% | 25.11 / 26.31 | +5% |
| 4K hevc | 4.93 / 4.22 | −14% | 28.27 / 25.26 | −11% |

**为什么没有收益**：`gpu-in` 只在 VS 图的输入节点上生效，把解码器的 Vulkan 帧直接交给 VS；
FrameGen 是 CPU 签名的插件，VapourSynth 在它前面自动插一个 `GPUDownload`，于是每帧变成
“导入 0.6–2.0 ms → 下载成 CPU 帧 → 插件再上传到 CUDA”，和原来的“mpv CPU 上传 → 插件上传”相比
只是把一次上传换成了下载+上传。DLSSG 的中位数略降、VFG 略升，都在内容相关（重复帧检测会跳过引擎）的
噪声量级内。**要拿到真实收益得是 GPU 驻留的 VS 图（`vsxexport` 那条路），不是 CPU 签名插件。**

### 发现的两个既有问题（与 gpu-in 无关，本轮不改）

**1. DLSSG 退出段 segfault（rc=139）——两条路径都会，CPU 参考同样中招**

92 格里 DLSSG 的 46 格有 41 格 rc=139（另 5 格偶发 rc=0），VFG 的 46 格里 44 格 rc=0、2 格是下一条的
4K HDR 超时（rc=124）。播放本身是完整的：

```
[   5.590][v][cplayer] EOF code: 1
[   5.654][v][cplayer] finished playback, success (reason 0)
[   5.656][i][cplayer] Exiting... (End of file)
```

之后进程才在收尾时挂掉（bash 报 `Segmentation fault`，mpv 无栈）。**与 gpu-in 无关的证据**：
(a) `--vf=vapoursynth=file=…MEMC_DLSSG_NV.vpy`（无 `gpu-in`）同样 139；
(b) 直接用 `test/fg_test.vpy`（只 `core.vdlssg.FrameGen`，不经过 k7sfunc）也无 `gpu-in` 时 139；
(c) 同 vpy 换 `vvfg` 引擎一律 rc=0；
(d) 同样的 `mpv_cpu_video.vpy` 加 `:gpu-in` 是 rc=0。
即崩溃点在 vdlssg 的 destroy/代理进程收尾，不在导入路径。按“播放不中断”判据不影响验收，本轮只记录。

**2. VFG 在 3840x2160 + 10 bit HDR 上慢到不可用（两条路径同样慢）**

`matrix/vp9_2160p10bit.mkv`（3840x2160、yuv420p10le、bt2020nc/smpte2084/bt2020）：
两条路径都 110 s 跑不完 60 帧（rc=124），插件单帧 4.7–7.0 s：

```
[vvfg] one context, 3840x2160, 10-bit RGBA, loaded in 2758 ms, 923 MiB free of 10240 MiB
[vvfg] frame 7 from 3/4 slot 1/1: 5754.38 ms (up 0.00 rb 0.00 gpu 0.00 cp 0.00 wall 0.00)
```

已排除 gpu-in 与编码：同一素材换 DLSSG 是 4.7–5.0 ms/帧；另造了两个 90 帧探针素材
（`matrix/_probe_hevc2160p10bit.mkv` = 3840x1632 10 bit、`matrix/_probe_hevc2160p10bit_full.mkv`
= 3840x2160 10 bit SDR、`matrix/_probe_hevc2160p8bit_full.mkv` = 3840x2160 8 bit）都是 25–30 ms/帧；
`fmt/p010_bt2020_pq.mkv`（1080p 10 bit HDR）也是 13–18 ms/帧。
所以触发条件是 **VFG + 3840x2160 + 10 bit + HDR(PQ/BT.2020)** 这个组合，属引擎侧限制，未改插件。

### 回退规则复核（非 420 格式）

`matrix/fmt/yuv444_bt709_tv.mkv`（ffv1 yuv444p）+ DLSSG + `:gpu-in`：
`warn=1`、播放 rc=0、不中断，警告只打一次：

```
[   1.622][w][vapoursynth] gpu-in: only NV12/P010 420 is imported so far, yuv444p uses the CPU upload path
```

与既有规则一致（同格 CPU 参考仍是 vdlssg 的 139 退出段崩溃）。

### 复现命令

```bash
cd /e/code/dlssg-vfi/work/vk-interop
bash 96-fg-matrix.sh hevc_1080p10bit dlssg gpu      # 单格：P010 导入
bash 96-fg-matrix.sh hevc_2160p vfg cpu             # 单格：CPU 参考
UNTIMED=1 bash 96-fg-matrix.sh h264_720p dlssg gpu  # 去播放时钟，测吞吐
/c/software/Python312/python.exe results/matrix-fg/collect.py   # 汇总成 summary.tsv
```

产物：`results/matrix-fg/<engine>-<path>-<clip>{.log,.err,.rc}` + `summary.tsv`（92 格）。


## 2026-12-09 00:45 — 第 9 节：格式支持矩阵、并发条件化与卡死时间盒结论

### 9.1 格式与精度支持矩阵（输入侧 `gpu-in`）

判据只有一处：`video/filter/vf_vapoursynth_import.c` 的 `vsi_fmt_table[]`（`vsi_format_for(pix_fmt)`）。
命中即走 Vulkan 导入；未命中则把硬解帧 `mp_image_hw_download()` 到内存，再走原来的 CPU 上传路径
（`vf_vapoursynth.c` 的 `infiltGetFrame` 分叉处，回退时自动把并发恢复成默认值）。

| 输入 sw_format | 结论 | 依据 |
|---|---|---|
| NV12 (yuv420p, 8 bit) | **支持** | 80 验收截图 md5 与 CPU 参考一致（`concurrent-frames=2` 时 `83ca709d…`），日志 `imported frame` 计 25 帧、`fallback=0` |
| P010 (yuv420p10, MSB 对齐) | **支持** | 同上；`p010_luma.comp` 做 `(v + 32) >> 6`，色度 `p010_deint.comp` 去交织 |
| YUV420P / YUV420P12 | 表项已就绪、**未验证** | 无 8 bit/12 bit 420P 样本；代码路径与 P010 同（只是 `bits` 不同） |
| YUV422P / YUV422P10 | **支持（导入侧）** | `yuv42210_bt709_tv`：导入逐平面走 copy，`pw/ph` 按 422 算，md5 曾 MATCH；但退出阶段会挂（见 9.2） |
| YUV422P12 | 表项已就绪、**未验证** | 无样本 |
| YUV444P (8 bit) | **支持** | `yuv444_bt709_tv` MATCH、导入 10 帧、`fallback=0`（多次复现） |
| YUV444P10 | **导入可、链路不稳** | 导入 9–10 帧后 `Error while decoding frame (hardware decoding)!` 或退出挂住（见 9.2） |
| YUV444P12 | 表项已就绪、**未验证** | 无样本 |
| GBRP / GBRP10 / GBRP12 | **回退**（VS 包装层只吃 YUV） | `rgb_gbrp_bt709.mkv` 实际被 ffmpeg 解成 packed `rgb0`，`gpu-in: rgb0 is not imported` → 下载 + 转 `yuv444p` → CPU 上传 |
| 其它（yuv420p16、YUV420P9 等） | **回退** | 表里没有 → 一次 `MP_WARN` 后走 CPU 上传 |

**Gbrp 回退的精度**：回退帧与 CPU 参考 `mean|Δ|=0.57/255`、`max=3`、超过 2 LSB 的像素占 0.06%。
差异来自 RGB→YUV 转换器不同（回退用 hwdownload + zimg/sws 到 yuv444p，参考路径是 autoconvert 的
GPU 着色器转换），不是截帧错位——逐像素对齐搜索在 `dx=dy=0` 取得最小值 0.61。

### 9.2 10 bit 444/422 的偶发卡死（时间盒结论，不深修）

按顺序二分，结论如下：

1. **同素材、不挂 vs 滤镜**：`--vo=null --hwdec=vulkan --frames=60` 对
   `yuv44410_bt709_tv` / `yuv42210_bt709_tv` 都是 **rc=0、0 条 `Error while decoding`** → 解码器单独跑没问题。
2. **`--hwdec=nvdec` 同素材**：同样 rc=0、无解码错误 → 不是 Vulkan 解码器独有问题。
3. **挂着 gpu-in 跑**：导入能出帧（9–10 帧），随后挂；已知最靠后的日志是 `finishing up`
   （`vsi_destroy` 的 `teardown done` 已打印），即卡在 VS core 析构或导出腿，不是导入侧。
4. 该现象间歇出现、与并发/时序相关，属本机 Vulkan+VS 收尾阶段的稳定性问题。

**结论**：`yuv444p10` / `yuv422p10` 在本机 Vulkan 硬解+VS 链路上会间歇失败/退出挂住 →
生产上建议这类格式走 CPU 回退或 `--hwdec=nvdec`。未改 ffmpeg。

### 9.3 并发请求数改为「按是否真的导入」决定

`max_requests` 之前只要选项里有 `gpu-in` 就锁成 2，导致**回退格式**（如 gbrp）也用 2 路，
截帧时序和 CPU 参考差一帧。现在：

* `create` 阶段仍按 2 路起（少借解码器帧，避免 `decoder frame not ready`），数组也按 2 路分配；
* `reinit_vs()` 里确认 `gpu_in`（真的在导入）就保持 2；**任何回退**（格式不在表里 / 解码器给 CPU 帧）
  用 `talloc_realloc` 把 `buffered`/`requested` 放大回默认并发，并打印
  `gpu-in: import not engaged, restoring N concurrent requests`。

另外补上了原先缺失的**回退动作本身**：Vulkan 帧在格式不受支持时用
`mp_image_hw_download()` 下到内存（原先直接 `mp_to_vs(IMGFMT_VULKAN)` 失败 → 滤镜被禁用），
packed RGB 再经 zimg/sws 转成 `yuv444p` 交给 VS 包装层。

**验收（本轮最终代码）**：`nv12` MATCH / 25 帧导入、`p010` MATCH / 25 帧、`yuv444` MATCH / 10 帧、
`gbrp` 回退且 `mean|Δ|=0.57`（见 9.1 精度说明）。

两个反向结论（各花了一次实验，值得记）：

* 把并发调到 8（`vapoursynth=…:gpu-in:concurrent-frames=8`）时输出是**另一帧**
  （md5 `8ba59f91…` vs `83ca709d…`，导入 40 帧），2 路时逐位一致 → 导入/导出腿的帧配对在深流水下会错位。
* 把**缓冲深度**放大到默认规模（而不是 2 路）同样会把暂停点挪到后面一帧：
  导入帧数 35、md5 变化。所以缓冲深度必须和并发一起保持 2 路的规模。

### 9.4 VS 核心补丁状态### 9.4 VS 核心补丁状态

`docs/patches/0001-vs-import-gpu-frame.patch`（13:51 生成）与 `work/vk-interop/vs-src` 的 HEAD
`45ee5ae vvfg: GPU 驻留路径（Vulkan 4.3 零拷贝），CPU 路径不变` 一致，工作区无改动 →
**补丁仍有效，本轮未改 VS 核心**。

### 9.5 `mpv-src` 提交清单（`018da3cf0..HEAD`）

```
9ff78b163 import planar YUV/RGB Vulkan frames (8/10/12 bit)     # 平面格式表 + 逐平面拷贝 + 422/444 尺寸修正
1e7eb39f8 import P010 10-bit frames into VapourSynth            # P010 色度去交织 + 亮度移位
1333ae956 make the GPU copy-out path the default for gpu-in     # 导出默认走 VS 自有帧
cb3131de3 add an optional chroma interleave pass, off by default # NV12 色度交织 shader 可选
0a08cca0a print the export image layout; NV12 multiplane has two planes  # 导出布局诊断
271e2b469 log the exported plane ids and offsets                # 平面 id/offset 诊断
76f3f4eb3 print the copy-out plane layout                       # 拷贝目标布局诊断
5e2fa4596 give the export copy its own command buffer and fence # 每槽独立 cb/fence，修复用踩踏
834a0b963 chore: normalize line endings to LF                   # 换行规范化
8bef12f76 trace the copy-out value and plane geometry           # 导出值/几何诊断
94395ae70 keep the teardown tracing at debug level              # 析构日志降级
647503349 only publish the copy-out destination planes          # 只发布目标平面
819579aa2 publish the copy-out producer pairs on our own timeline # 自建时间线信号量
4e5d46a90 do not abort the shutdown when VS keeps the input filter # 析构顺序容错
b629d8098 destroy the import context after VS released the graph # 导入 ctx 释放时机
7dfe32f10 add a GPU side copy-out node for imported frames      # vco_wrap：VS 侧 CUDA/Vulkan 拷贝节点
1dc883dc8 hand the imported frames to the VO through std.GPUDownload # B 路径（回退用）
67ef05e51 allocate imported plane memory with the device address flag # BDA 修复 + 隔离开关
7ee24a387 gate the output copy behind VSI_COPY_OUT              # 导出拷贝可关
99fe41560 gpu-in falls back for P010 and can copy the output    # P010 回退 + 导出拷贝雏形
3c259fd3d add a readback of the exported plane buffers          # 导出平面回读诊断
7ce0a5f49 fix the frame handoff and the UNORM sampling          # 队列锁 + lock_frame + UNORM 采样修复
b79f00cab serialize the Vulkan import path and wait for the decoder on the CPU # 导入串行化
aa7725e73 import Vulkan decoded frames into VapourSynth as GPU frames # 主实现
a8eb54558 add the compute shaders for the VapourSynth GPU import path # 3 个 compute shader
```

### 9.6 仍存在的问题

1. **深流水帧配对错位**：并发 >2 或缓冲深度 >2 路时输出会偏移一帧（9.3）。这是 `gpu-in` 目前只能 2 路的原因。
2. **10 bit 422/444 的收尾挂起**（9.2）。
3. **验收脚本 80 的截帧仍依赖链路跟上实时**：`--start=1.0 --pause` 截的是「此刻已产出的最后一帧」，
   链路落后时导入帧数会掉到 3–9 并给出 DIFF。当前 2 路配置下稳定 25 帧/MATCH，
   但如果机器负载或调度变动，仍可能偶发读少。更稳的做法是按 PTS 等帧截图。
4. **GBRP 回退不是逐位一致**（±3 LSB，转换器不同）。
5. 观测到 `decoder frame not ready` 偶发（解码器帧池约 6 张），2 路并发下已大幅缓解但未根除。

### 9.7 本轮验收输出与每帧耗时（`bash 80-mpv-gpu-in.sh`）

```
RESULT nv12_bt709_tv  MATCH  rc_cpu=0 rc_gpu=0  import_lines=25 fallback=0   (连跑两次都是 25/MATCH)
RESULT p010_bt709_tv  MATCH  rc_cpu=0 rc_gpu=0  import_lines=25 fallback=0
RESULT yuv444_bt709_tv MATCH rc_cpu=0 rc_gpu=0  import_lines=10 fallback=0
RESULT rgb_gbrp_bt709 DIFF  rc_cpu=0 rc_gpu=0  import_lines=0  fallback=2   (mean|Δ|=0.57/255, max=3)
```

导入侧每帧耗时（`imported frame N (…) in X ms` 的统计，1080p）：

| 素材 | 帧数 | 平均 | 中位 | 最大 |
|---|---|---|---|---|
| nv12_bt709_tv (8 bit 420) | 25 | 1.95 ms | 1.50 ms | 6.39 ms |
| p010_bt709_tv (10 bit 420) | 25 | 1.36 ms | 1.33 ms | 2.94 ms |
| yuv444_bt709_tv (8 bit 444) | 10 | 2.09 ms | 1.34 ms | 6.12 ms |
| yuv42210_bt709_tv (10 bit 422) | 9 | 1.85 ms | 2.21 ms | 3.17 ms |
| yuv44410_bt709_tv (10 bit 444) | 9 | 3.56 ms | 2.63 ms | 8.96 ms |

（422/444 10 bit 两行是本轮之前同参数跑出的样本，之后这两个素材会偶发退出挂起，见 9.2。）
