# vfsr4 复用同一座 GPU 桥的评估（12-09）

对象：`vs-dlssg/src/fsr4_*`（AMD FSR 4 插帧通道）能否像 `vdlssg` / `vvfg`（以及刚接入的
`vxessfg`）那样，用 `FG_RESIDENT` 能力位把 VS 的 GPU 帧直接喂进去、再从设备上取回，而不是走
“下载到 CPU、再上传”的边界。

结论先说：**现在不做，且不是因为能力位难加，而是验证路径被上一节的 mpv 阻断挡住，同时 FSR 的
接口只有一半能复用。** 下面是依据。

## 1. 现有 FSR 通道的形状（`fsr4_session.h`）

```
三个共享纹理 + 一个 fence，由 fsr4\smv_fsrfg_bridge.dll 提供；
FSR 跑在 vkd3d-proton（Vulkan）上；Fsr4Session 自己持有 bridge 实例、
D3D12 侧的拷入/拷出纹理，以及每进程单例。
```

这和我们 `dlssg_gpu_stage.h` 的骨架**同构**：一组设备驻留缓冲 + 一个 fence 握手 + 两侧拷贝。
差别在于实现不复用：

| 维度 | vdlssg 桥（已验） | vfsr4（现状） |
|---|---|---|
| 缓冲 | 5 个（色 2、运动 2、输出 1），R10G10B10A2 / R16G16_FLOAT | 3 个纹理 + fence，格式由桥定 |
| 设备 | 本插件建的 D3D12 设备，CUDA 侧 import | 桥自己的装置（vkd3d 设备） |
| 帧率倍数 | 任意 `multi` | `generate()` 只在 `multiFrameCount==1, multiFrameIndex==1` 调用（中点，限 2×） |
| 运动数据 | 我们打包 R16G16（`motion_pack` 内核） | FSR 自己的光流约定，插件目前不产生 |
| fence | VS 时间线（`createGPUTimeline` + export） | 桥自己的 fence 对象 |

## 2. 能复用的部分

1. **导入参数的经验**（这是踩过的坑，与引擎无关）：用 `cuImportExternalMemory` 导入 D3D12
   分配的共享句柄时，`CUDA_EXTERNAL_MEMORY_HANDLE_DESC` 必须
   `flags = CUDA_EXTERNAL_MEMORY_DEDICATED` 且 `size = 分配字节数`，
   否则 `cuExternalMemoryGetMappedBuffer` 返回 `INVALID_VALUE`（见
   `vdlssg-gpu-resident.md` §3）。
2. **fence → timeline 的握手**：`exportGPUSemaphore` + `CU_EXTERNAL_SEMAPHORE_HANDLE_TYPE_TIMELINE_SEMAPHORE_WIN32`
   的那一套，FSR 侧如果愿意把 fence 换成时间线，可以照抄。
3. **内核**：`yuv_to_rgb10` / `rgb10_to_yuv` / `motion_pack` 只关心色彩与通道布局，与引擎无关；
   只要 FSR 桥接受 R10G10B10A2 与 R16G16 两个运动平面，编译期就能共用（`dlssg_kernels.cubin`）。
4. `dlssg_gpu_stage.h` 的“缓冲表 + 帧导入 + 槽位拷贝 + 发布”结构可以直接照抄一份 `fsr4_gpu.*`。

## 3. 不能复用的部分

- **会话与设备所有权**：FSR 的 bridge 自带 Vulkan(vkd3d) 设备，帧要在 D3D12↔Vulkan 之间过，
  而我们的桥是单进程单 D3D12 设备 + CUDA import。共用代码会把两套设备管理缠在一起。
- **运动契约**：DLSS-G 收 R16G16 屏幕空间向量；FSR FG 的光流有自己的缩放/符号约定与额外
  参数（深度、相机矩阵等），现在 `vfsr4` 走的是桥的默认值。要接驻留路径，得先知道它对运动
  平面的确切要求，否则“能跑”也只是把两帧糊在一起。
- **倍率**：FSR 只出中点，`multi>2` 不成立，因此它的能力位语义只能是 `resident=2`（单张插帧），
  文档里要写清，不然用户会以为和 `vdlssg` 一样 2–8×。

## 4. 成本与验证

- 代码量估：新的 `fsr4_gpu.cpp`（导入/输出/fence/槽位）+ 会话侧 resident 入口约 300–500 行，
  不含运动映射；内核可复用，无需新 cubin。
- 验证：需要“宿主既能跑 FSR(vkd3d) 又能给出 VS GPU 帧”。目前两个宿主都不满足：
  `build-interop` 的 mpv 一建 NGX/桥就崩（上一节 9.3），`dev/mpv`（PlayKit）的
  `libvapoursynth.dll` 里没有 `GPUUpLoad`（字符串里都没有），拿不到 GPU 帧。
  也就是说**加完也测不了**，只能编译通过。
- 因此建议顺序：先把 interop 的初始化崩溃解决（9.4），或者让 PlayKit 换一份带 GPU 帧的 VS；
  在此之前 `vfsr4` 保持 CPU 边界，能力位不加。

## 5. 已做的相邻工作

`vxessfg` 已经按同一能力位接入（`profiles.h` 的 `FG_RESIDENT` + `build.bat` 复用
`dlssg_gpu*.cpp` 与同一份 cubin），它是“同一座桥跨引擎复用”的低成本证明：两者都走 NGX 的
frame generator，接口一致。FSR 不属于这一类，所以结论不同。
