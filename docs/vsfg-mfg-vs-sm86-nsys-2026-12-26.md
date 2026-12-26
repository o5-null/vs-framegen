# mfg (Vulkan channel) vs sm86 (D3D12) 驻留吞吐 nsys 对比（2026-12-26 深夜）

同日 23:26–23:28（管理员 PowerShell 执行）用 `nsys profile --trace=vulkan,dx12,cuda,nvtx`
采集了 4 个 Python 宿主 GPU 驻留 trace（`_scratch\nsys_perf_mfg.py`，48 源帧、`--multi 5`、
`--no-download`、`--start 0`），随后在本机用 `C:\Program Files\NVIDIA Corporation\Nsight Systems
2025.6.3\target-windows-x64\nsys.exe stats` 导出统计报表并用 sqlite 直接聚合 `VULKAN_WORKLOAD` /
`DX12_WORKLOAD` / `CUPTI_ACTIVITY_KIND_KERNEL`。本文件只记录这次管理员 trace 的结论。

命令（管理员 PowerShell，PATH 前置 `vk-interop\vs-build82;C:\msys64\clang64\bin`）：

```powershell
$nsys='C:\Program Files\NVIDIA Corporation\Nsight Systems 2025.6.3\target-windows-x64\nsys.exe'
$py='E:\code\dlssg-vfi\.venv82\Scripts\python.exe'
$tst='E:\code\dlssg-vfi\_scratch\nsys_perf_mfg.py'
$out='E:\code\dlssg-vfi\_scratch'
& $nsys profile --trace=vulkan,dx12,cuda,nvtx --sample=none --cpuctxsw=none --force-overwrite=true -o "$out\nsys_1080_mfg_vk" -- $py $tst vdlssg gpu 48 E:\code\dlssg-vfi\dev\mpv\vs-plugins --w 1920 --h 1080 --multi 5 --start 0 --provider mfg --proxy E:\code\dlssg-vfi\vs-fg\bin\dlssg_sm86\runtime --no-download --tag mfg-vk-1080
& $nsys profile ... -o "$out\nsys_1080_sm86_r2" -- $py $tst vdlssg gpu 48 E:\code\dlssg-vfi\dev\mpv\vs-plugins --w 1920 --h 1080 --multi 5 --start 0 --provider sm86 --proxy E:\code\dlssg-vfi\dev\mpv\vs-plugins\dlss45 --no-download --tag sm86-r2-1080
# 4K 两条同参数，--w 3840 --h 2160
```

## 1. GPU 时间线（VULKAN_WORKLOAD = 每个 vkQueueSubmit 的 GPU 持续时间）

| 指标 | 1080p mfg Vulkan | 1080p sm86 驻留 | 4K mfg Vulkan | 4K sm86 驻留 |
| --- | --- | --- | --- | --- |
| VULKAN_WORKLOAD 事件数 | 1521 | 898 | 1591 | 2362 |
| GPU 忙碌并集 (ms) | 1023.9 | 20.4 | 502.4 | 221.9 |
| 实测跨度 (ms) | 2859.5 | 321.5 | 4077.0 | 1171.6 |
| 忙碌占比 | 35.8% | 6.4% | 12.3% | 18.9% |
| 每次 submit 中位/ p90 / 最大 (µs) | 7.2 / 942.5 / 70543 | 21.8 / 127.5 / 320 | 6.7 / 354.7 / 79383 | 92.4 / 617.0 / 840 |
| >3 ms 的 submit 个数 / 合计 ms | 71 / 1210 | 0 | 41 / 645 | 0 |
| DX12_WORKLOAD | 无 | 126 次 / 106.9 ms (med 792 µs) | 无 | 36 次 / 62.5 ms (med 1.65 ms) |
| CUDA kernel | 无 | 321 次 / 5.7 ms（rgb10_to_yuv / scene_measure / yuv_to_rgb10） | 无 | 225 次 / 7.4 ms |

- mfg 侧 VULKAN_WORKLOAD 是它**唯一的 GPU 工作**（Vulkan native DLSS-G）；sm86 侧 Vulkan 只做帧交接
  （VULKAN_WORKLOAD 仅 20 ms 级），NGX 计算在 D3D12（DX12_WORKLOAD）里。
- sm86 没有任何 >3 ms 的 submit（p99 = 724 µs），而 mfg 有 41–71 个 3–80 ms 的长尾；
  最大的 70–80 ms 出现在冷启动首个 submit（首次 eval/编译），稳态仍有大量 1–10 ms 的 submit。

## 2. Vulkan API 调用构成（同 trace 的 VULKAN_API）

| API | 1080p mfg | 1080p sm86 | 4K mfg | 4K sm86 |
| --- | --- | --- | --- | --- |
| vkCmdPipelineBarrier | 7977 | 0 | 2253 | 0 |
| vkQueueSubmit | 787 | 0 | 763 | 0 |
| vkQueueSubmit2 | 510 | 657 | 618 | 1159 |
| vkWaitForFences | 687 | 0 | 735 | 0 |
| vkWaitSemaphores | 1182 | 1954 | 1290 | 3998 |
| vkCreateBuffer | 2291 | 1297 | 2615 | 2479 |
| vkAllocateMemory | 1475 | 5 | 1803 | 9 |
| vkFreeMemory | 1244 | 0 | 1568 | 3 |
| vkCmdBindPipeline | 585 | 0 | 705 | 0 |

mfg 的 Vulkan 通道每帧还在创建/销毁显存、录制几十个 barrier 并同步等待 fence；sm86 的
Vulkan 侧只有 `vkQueueSubmit2` + `vkWaitSemaphores`（timeline semaphore，异步交接），没有
barrier/fence/pipeline 绑定调用。

## 3. 同一 trace 期间的 timing（`VDLSSG_TIMING=1`，稳态中位数，1080p）

| 路径 | gen wall (ms) | pass2 (ms) | fromOut (ms) | gen fps |
| --- | --- | --- | --- | --- |
| mfg Vulkan 驻留 | 4.86 | 3.05 | 0.88 | 198.3 |
| sm86 驻留 | 4.70 | 0.94 | 2.79 | 194.3 |

两者 1080p 吞吐几乎相同，但构成相反：mfg 的瓶颈是 `pass2`（Vulkan 通道 Evaluate 串行），
sm86 的瓶颈是 `fromOut`（D3D12 结果复制回 Vulkan 帧）。4K（白天 timing）：mfg pass2 7.08 ms、
fromOut 1.19 ms、gen fps 95；mfg multi=2 时 toColor 8.16 ms+fromOut 1.98 ms（76 fps）——即 mfg
Vulkan 通道在这个 4K 配置下每生成帧的 GPU eval 约 7–8 ms（是观测值，不是已证明的固定下限）。

## 4. 结论

1. **preset 相同**（两边都是 A：sm86 日志 `DLSS-G preset a`，mfg `mfg_preset` 默认 0 不干预、provider 默认 A）。
2. **差距主要来自 mfg 的 Vulkan NGX 通道（`NVSDK_NGX_VULKAN_*` 导出）调用开销比 D3D12 通道慢**：
   mfg Vulkan 在 4K 每生成帧约 7 ms（nsys 长尾 3–80 ms 的 submit），sm86 的 D3D12 workload
   p99 0.72 ms、无 >3 ms submit。同机 mfg **D3D12** 通道 4K 167.4 fps、1080p 227.9 fps，接近
   sm86（187.5 / 245.3）而远高于 mfg **Vulkan** 通道（81.5 / 244.7）。注意 `channel=d3d12|vulkan`
   是 **NGX API 后端**（`NVSDK_NGX_D3D12_*` vs `NVSDK_NGX_VULKAN_*` 导出），不是推理后端：两种
   通道用的都是同一份 provider `nvngx_dlssg.dll` 的 Tensor Core 推理，差别在 NGX core 对
   D3D12 与 Vulkan 命令流的 marshalling、各自的后端 kernel、同步与资源重建（Vulkan 通道的
   `vkCmdPipelineBarrier`/`vkAllocateMemory`/`vkWaitForFences` 量级远大于 D3D12 通道）。
   这里能确认的是“mfg 的 Vulkan 通道（NGX Vulkan 后端）慢”，不能推断“DLSS-G 的 Vulkan 推理
   本身有 7 ms 的固定下限”。
3. **串行化**：`NgxVkRunner` 只有一条 VkQueue（`qci.queueCount=1`），pass2 固定 `slot=1`，
   `residentRun` 每次提交前 `waitSlotFence(slot)`（`ngx_vk_runner_resident.h:247`），一个 pair 的
   in-between 按队列顺序执行；sm86 的 D3D12 通道用 timeline semaphore（`vkWaitSemaphores`）
   异步交接，不阻塞 host 线程。
4. **1080p 打平是瓶颈互补的巧合**（mfg pass2 3.05 ms ≈ sm86 fromOut 2.79 ms + pass2 0.94 ms）；
   **4K 差距 2.3 倍**（mfg 81–101 gen fps vs sm86 150–187 fps），被 mfg Vulkan 通道的 7 ms/生成帧
   GPU eval 主导。
5. 可优化方向（未实施）：把 native 转换/拷贝搬独立 compute 队列；去掉 pass 间 fence 阻塞让
   host 不卡；把 Vulkan 通道的实测时间拆成“NGX Vulkan core 开销/屏障/显存重建”与“真实推理”，
   若核心推理本身与 D3D12 通道相当而开销在 marshalling，则可期接近 D3D12 通道。

> 修正（2026-12-27 00:20）：上一版把差的来源写成“Vulkan 推理后端本身慢”，并据此推断“7 ms 的固定
> 下限”。实际 `channel=d3d12|vulkan` 是 NGX API 后端选项（对同一 provider 模块解析
> `NVSDK_NGX_D3D12_*` 或 `NVSDK_NGX_VULKAN_*` 导出），不是推理后端选择；DLSS-G 推理在两种通道
> 都是 Tensor Core 计算。能确认的是 mfg 的 Vulkan 通道实测吞吐低、GPU 时间线长尾大；“是推理慢还是
> 通道开销慢”尚需把 7 ms 拆开验证。

## 5. 限制

- 采集时后台 `magpie.exe` 约占 GPU 30%，SM 处于低功耗频率，绝对值偏低；本对比为同段同机相对比较。
- mfg trace 的 API 列表里没有 `vkCmdDispatch`/`vkCmdCopy`（NGX native lib 内部录制未被 nsys
  的 Vulkan layer 拦截），所以只能从 `vkQueueSubmit` 的 GPU 时间线看总 GPU 时间，无法再细分到
  kernel。
