# ANR 帧生成：Vulkan 直连引擎版（vanrvk）

日期：2026-12-02
状态：可运行、多倍率质量与 D3D12 版逐值一致；吞吐已追平 D3D12 版（6×），2× 仍略慢。**未 push**。

## 1. 背景与动机

D3D12 版 `vanr` 每对要走「D3D12 命令队列 → NGX D3D12 后端 → 逐 slot 回读 → unpack」，
实测插件本体约 32.5 ms/pair（1080p 6×）。用户要求「直接 vs+vulkan，回读参考其他插件使用一致的回读」。

探针（`vs-dlssg/test/ngxvk_probe.cpp`）先证实 `nvngx_dlssg.dll` 的 Vulkan 导出在自建 VkDevice 上可用：
`NVSDK_NGX_VULKAN_Init_Ext2` SUCCESS、`CreateFeature1` SUCCESS、`MultiFrameCountMax=5`。
关键坑：`BackbufferFormat` 必须传 **VkFormat 97 (R16G16B16A16_SFLOAT)**，传 DXGI 10 会被包当成 0 并返回 `0xBAD00000`。

## 2. 实现（新插件 `vanrvk`）

新增 `vs-dlssg/src/anr_vk_session.{h,cpp}`，接口与 `anr_session.h` 完全一致（`acquire/release/generate/newStream/resetHistory/width/height`），
因此 `fg_filter.cpp` / `fg_create.cpp` 无需改动；`profiles.h` 增加 `FG_PLUGIN_VANRVK` 分支，`build.bat` 增加 `vanrvk` 目标。

流程（每对）：

1. `packColor` / `packMotion`：把 VapourSynth 的三平面 float 帧交错成 RGBA16F / RG16F 到 host-visible 缓冲；
2. 一次 command buffer 内：copy 源图 → `vkCmdFillBuffer(disable, 0)` → `count` 次 `NVSDK_NGX_VULKAN_EvaluateFeature_C`（第 i 次写 `outImg[i]`）→ copy disable 与各输出图到 staging；
3. 一次 submit + fence 等待；
4. 按 `multiFrameIndex` 从映射的 staging 直接解包（RGBA16F half → 3 个 float 平面）。

实现要点：

- 自建 `VkInstance`(1.4，回退 1.3/1.2) / 选 NVIDIA 物理设备 / compute queue / cmd pool / fence；
- 资源：color、real、output[8] 均为 `VK_FORMAT_R16G16B16A16_SFLOAT`（GENERAL 布局，STORAGE|TRANSFER_SRC|TRANSFER_DST），
  depth `R32_SFLOAT` 常量 0.5，motion `R16G16_SFLOAT` 常量 0，disable 为 4 字节 buffer（evaluate 前清零、后回读，非零即 suppressed）；
- 参数：`MultiFrameCount = count`（**不是 count-1**，与 `anr_session.cpp:920` D3D12 host 一致）、`MultiFrameIndex = 1..count`、
  单位矩阵占位、`MvecScale=(1,1)`、`BackbufferFrameID = pushFrameId`；
- ini 的 `path` 在 `CreateFeature` 期间临时改写为 `vulkan-packed`，创建后立即还原（包日志确认最终走 `coopmat` 程序 `fg-lite-any-coopmat-scrgb16`）；
- 回读缓冲用 `VK_MEMORY_PROPERTY_HOST_CACHED_BIT`：非 cached 主机可见内存经 PCIe 逐字节读 16.6 MB 要 ~65 ms，改 cached 后 ~1.2 ms；
- pack/unpack 按行多线程（`parallelRows`，上限 16 线程）；
- 不再二次 memcpy：直接从未映射拷贝的 staging 指针解包。

## 3. 质量验证（`test/anr_multi_geometry.py --plugin vanrvk`）

| 倍率 | 期望 t | 实测 t |
|---|---|---|
| 2× | 0.5000 | 0.5000 |
| 4× | 0.2500 / 0.5000 / 0.7500 | 0.2500 / 0.5000 / 0.7500（std 0.0000） |
| 6× | .1667/.3333/.5/.6667/.8333 | 0.1250/0.3125/0.5000/0.6875/0.8750 |

与 D3D12 batch 版逐值相同；非整数档的偏差来自重心法阈值截断 + 像素取整（`test/anr_centroid_truth.py` 对理想线性混合帧也测得 0.3125/0.6875），不是生成错误。

## 4. 性能（1080p，RTX 3080）

12 帧 3 passes（解码摊薄，单位 ms/pair）：

| 倍率 | vanr (D3D12) | vanrvk |
|---|---|---|
| 2× | 7.36 | 10.34 |
| 6× | 26.13 | 26.60 |

40 帧 2 passes（测试脚本含 PNG 源解码，~70 ms/源帧，故绝对值远高于插件成本）：

| 倍率 | vanr | vanrvk |
|---|---|---|
| 2× | 77.4 | 86.4 |
| 6× | 96.1 | 96.8 |

分项（`ANR_LOG=1`，1080p 6×）：pack ≈ 4.4 ms、batch ≈ 12–13 ms（record 0.5 / GPU 7.5 / 早先 memcpy 5，已移除）、每槽 unpack ≈ 2.6 ms。

## 5. 已知问题 / 后续

- 探针进程退出期有 `0xC0000005`（包残留线程/静态析构），进程内 release+shutdown 干净；长驻 VS 进程不受影响。
- 2× 仍比 D3D12 慢 ~3 ms（pack 为主）。进一步优化方向：把 color/output 改为 `R32G32B32A32_SFLOAT` 省 half 转换、预提交流水（submit-ahead）。
- 尚未使用 VS R83 的 GPU 帧 API（`ffGPUOutput` / `newGPUVideoFrame`）；v1 仍输出 CPU 帧，省掉的是 D3D12↔Vulkan 桥接与逐 slot 回读。
- k7sfunc / k7-wiki 本轮未动（用户指定只改 vs-dlssg）。

## 6. 复现

```
cmd /c "cd /d E:\code\dlssg-vfi\vs-dlssg\src && build_vanrvk_tmp.bat"
python test\anr_speed.py --res 1080p --multi 2 6 --passes 3 --frames 12 --plugin vanrvk
python test\anr_multi_geometry.py --plugin vanrvk --multi 4 --frames 13 --width 960 --height 540
```
