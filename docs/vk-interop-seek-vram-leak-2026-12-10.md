# vk-interop 拖动进度条显存泄漏 —— 根因与修复（2026-12-10）

测试包：`vk-interop/dev/mpv-playkit-resident`（mpv 0.41.0-945-g2a25ee395）
链路：`portable_config/vs/MEMC_VFG_NV.vpy`（Resident=2，vvfg 引擎）+ mpv `vo=gpu-next` / `gpu-api=vulkan` / `hwdec=auto-copy`
复现工具：`vk-interop/test/seekleak.ps1` + `seekleak.lua`（定时 seek + 显存采样）
测量口径：`\GPU Adapter Memory(*)\Dedicated Usage`（适配器）、`\GPU Process Memory(pid_*)\Dedicated Usage`（进程）、`nvidia-smi memory.used` 交叉校验

## 1. 现象量化（修复前）

| 指标 | 数值 |
|---|---|
| 适配器显存 | 每次 seek **+125 ~ 190 MiB**（8 次 seek：2162 → 3222 MiB） |
| 进程侧 GPU committed | 每次 seek **+485 ~ 512 MiB**（1198 → 5335 MiB） |
| 单代内播放 | 7 s @180 fps 显存**完全平线**（不是每帧泄漏，是每次重建漏一次） |
| 退出后 | 全部归还（属进程内泄漏，不是驱动级） |

对照实验把范围钉死：

| 组合 | 结果 |
|---|---|
| 无 vf（纯播放） | 平 |
| `GPUUpload + BoxBlur`（VS GPU 帧，无引擎） | 平 |
| 同一 vpy 改 `Resident=0`（引擎照跑，CPU 边界） | 6 次 seek **完全平**（648 MiB 不涨） |
| `VSFG_KEEP=0`（每代销毁 CUDA 上下文） | 4 次 seek 适配器稳定在 ~1760 MiB，**不涨** |
| 默认 `VSFG_KEEP=1`（上下文跨代复用） | 每代稳定 −128 MiB |

`VSFG_KEEP=0` 不涨这一条，把泄漏定位到「跨代复用的 CUDA 上下文里留下的东西」。

## 2. 根因

`E:\code\dlssg-vfi\vs-dlssg\src\vsgpu_cu.cpp` 的 `vsgpu::Imports`：插件把 VS 导出的显存
`cuImportExternalMemory` 后再 `cuExternalMemoryGetMappedBuffer` 拿到 `CUdeviceptr` 送进核函数。

CUDA 头文件（`cuda.h`，`cuExternalMemoryGetMappedBuffer` 注释）写明：

> The returned pointer `devPtr` **must be freed using ::cuMemFree**.

而 `Imports::clear()` 只做了 `cuDestroyExternalMemory()`，没有 `cuMemFree(devPtr)`。
后果：每个 filter 实例（= mpv 每次 seek 重建的一代）映射出来的 devPtr 一直挂在复用的
CUDA 上下文里，钉住整块外部内存——正是 VS 分配器的 **128 MiB block**。于是：

1. VS 侧一切正常：`VSVULKAN_LIFETIME=1` 显示每代 `device deleted (#N)` 且
   `allocator destroy: 1 block(s), 128.0 MiB`（vkFreeMemory 真的调了）；
2. 但物理显存不回来，因为 CUDA 仍持有映射；要等到上下文销毁（`VSFG_KEEP=0`）才一次归还。

`VFG_MEM_TRACE=1` 的直接证据（每行是一次 seek 前后的空闲显存）：

```
修复前                                        修复后
createStage done: free 8820.1                  createStage done: free 8820.1
destroyStage enter: free 8405.9                destroyStage enter: free 8405.9
destroyStage done: free 8405.9   ← 0 归还      destroyStage done: free 8533.9  ← +128 MiB
createStage done: free 8537.4    ← 少 128      createStage done: free 8665.9   ← 不再累积
...每代再少 128                                  ...10 代全部停在 8663~8673
```

## 3. 修复

### 3.1 显存泄漏（主因）

`vs-dlssg/src/vsgpu_cu.cpp` — `Imports::clear()` 先 `cuMemFree(ptr)` 再
`cuDestroyExternalMemory(mem)`：

```cpp
if (kv.second.ptr && cu.memFree) cu.memFree(kv.second.ptr);
cu.destroyExternalMemory(kv.second.mem);
```

`vsgpu::Imports` 是各插件共用的，所以 vvfg / vdlssg / vxessfg（以及 vsgpu_pilot 系列）
同一处受益。`dlssg_gpu.cpp` 的 resident 导入（`cu.importExternalMemory` +
`externalMemoryGetMappedBuffer`，`destroyStage` 原来只销毁外部内存对象）走同一模式，一并
补上 `cuMemFree`。两处 `destroyStage` 都在 `imports.clear()` 之前先
`cuStreamSynchronize`：帧路径只靠外部信号量做 GPU 侧同步，主机侧从不同步，归还映射前必须
把那条流排空。

### 3.2 同一处的小泄漏：cubin 模块从不卸载

`vsgpu_cu.cpp` 的 `Kernels::unload()` 原本写着「cuModuleUnload 未绑定，进程退出由驱动回收」，
于是每代 `cuModuleLoad(vsgpu_kernels.cubin)` 都往复用的上下文里再加一份模块。
现绑定 `cuModuleUnload` 并在 `unload()` 里真正卸载。

### 3.3 拖动进度条卡死（同一区域，独立缺陷)

现象：`[vsx] WARN: vsxFree: take frame seq=N not confirmed (done counter=N-1,
wait=timeout, host_taken=1), reclaiming during core teardown` 之后 mpv 永久冻结；
快速连续 seek（0.6 s 间隔）几乎必现。

机理：`vs-plugin/vsxexport.c` 的 `pf_release_teardown()` 只给「宿主从没 pop 过」的帧补 host
signal；「宿主 pop 过但到 teardown 仍没确认」的帧不补。那种帧的 producer 对永不推进，而
`freeFrame()` 会在 `VSPlaneData` 析构里按 `UINT64_MAX` 等这个对——直接挂死。

修复：500 ms 有界等待之后，对**所有**仍未确认的 seq 补 host signal（取最大值一次覆盖）。
安全性依据：该函数只有 `vsxFree`（core 销毁）一个调用点，而 interop 宿主在到那个点之前已经
`vkDeviceWaitIdle`（`vfgpu_destroy → destroy_vk`），队列里不可能还有本代 done 提交在飞，
所以 `vkSignalSemaphore` 不会与在飞 signal 撞值。旧的「不补」行为用 `VSX_NO_RECLAIM_SIGNAL=1`
保留，供 A/B 与排查。

### 3.4 基础设施（否则改 VS 源码根本不生效）

* `vk-interop/build.ps1 -Target vs` 原来只把 `libvapoursynth*.dll` 同步到包根目录；
  测试包实际是通过 Python 模块载入核心（`vapoursynth.pyd` → `Lib\site-packages\vapoursynth\libvapoursynth.dll`），
  所以改动完全没进测试。现在两处都同步（用 `$p.Modules` 验证过）。
* `vk-interop/test/seekleak.ps1`：
  * 采样改用 CIM（`Get-CimInstance Win32_PerfFormattedData_GPUPerformanceCounters_*`），
    比 `Get-Counter` 快一个量级，才能拿到 120~300 ms 粒度；
  * 新增 `-SampleMs`、`-EnvList "K=V,.."`、`-MsgLevel`；
  * `-Capture` 必须用 `mpv.exe` 重定向，**不能用 `mpv.com`**：mpv.com 的孙进程会继承管道，
    mpv 卡住时 `Start-Process` 会等管道 EOF 一起卡死；
  * 文件必须保持纯 ASCII（Windows PowerShell 5.1 按 ANSI 读无 BOM 文件，中文注释会把
    反引号续行解析坏）。

### 3.5 诊断开关（本次新增，env 门控，默认关闭）

| 开关 | 作用 |
|---|---|
| `VSVULKAN_LIFETIME=1` | VS 侧：`[vsgpu] device %p created (#N)` / `deleted (#N)`、`allocator destroy: N block(s), X MiB` |
| `VFG_MEM_TRACE=1` | 插件侧：`[vvfg] createStage done / destroyStage enter / destroyStage done: free X of Y MiB` |
| `VSX_PF_LOG=1` | vsxexport：`vsxFree: npf=… freed=… unconfirmed=…` |
| `VSX_NO_RECLAIM_SIGNAL=1` | 关掉 3.3 的补 signal（回到挂死行为） |
| `VSFG_KEEP=0` | 每代销毁引擎 CUDA 上下文（泄漏/会话复用对照） |

## 4. 验证

| 场景 | 修复前 | 修复后 |
|---|---|---|
| 10 次 seek，2 s 间隔（720p 320 s） | 每 seek +125~190 MiB，单向增长 | 适配器 2056~2188 MiB（**平**），进程 committed 稳定 2006 MiB |
| 20 次 seek，0.6 s 间隔（暴力拖动） | 2 次 seek 后冻结 | 适配器 2154~2203 MiB（**平**），mpv 自行正常退出 |
| `VFG_MEM_TRACE` 逐代空闲显存 | 每代 −128 MiB | 10 代停在 8663~8673 MiB（波动 < 10 MiB） |
| `destroyStage` 归还量 | 0 MiB | 每代 +128 MiB |
| `MEMC_DLSSG_NV.vpy` 8 次 seek（2.5 s） | — | 适配器 1518~1563 MiB 持平，进程 committed 219 MiB 持平，正常退出 |

mpv 日志无 `error/lost/WARN` 相关项（只剩与本问题无关的 `auto_profiles` 条件告警）。

## 5. 复现命令

```powershell
# 泄漏曲线（默认采样 400 ms）
cd E:\code\dlssg-vfi\vk-interop
powershell -NoProfile -ExecutionPolicy Bypass -File test\seekleak.ps1 `
  -Name vfg -Media "E:\code\dlssg-vfi\vk-interop\results\long720p.mkv" `
  -Vf "~~/vs/MEMC_VFG_NV.vpy" -Seeks 10 -Warm 14 -Interval 2 -Tail 3 -SampleMs 300

# 逐代显存打点（看 create/destroy 的归还量）
... -Capture -EnvList "VFG_MEM_TRACE=1,VSVULKAN_LIFETIME=1"

# 暴力拖动（卡死回归）
... -Seeks 20 -Warm 12 -Interval 0.6
```

结果落在 `vk-interop/results/seekleak/<Name>-vram.csv`（每行：秒、两块卡的 `memory.used`、
进程 dedicated/shared/working set、适配器 dedicated）。

## 6. 残留与后续

* `vsgpu_cu.cpp` 的 `Imports` 缓存键用 `memoryId`，而每代 core 的 memoryId 从 1 重新计数；
  因为缓存是 per-stage（per 代）生命周期，目前不会串，但若将来把它提升为跨代缓存会踩坑。
* 插件的 `Session::release(data->session)` 默认 `keep=true`，引擎会话与 CUDA 上下文跨代保留；
  本次修完之后这条路径不再积累显存，但如果将来出现「上下文内持续增长」，先用 `VSFG_KEEP=0`
  做二分。
* 卡死修复是「teardown 时兜底补齐」，没有回答「为什么宿主会漏掉某一帧的 done signal」。
  继续排查的话，在 `vf_vapoursynth_gpu.c` 的 `vfgpu_frame()` 各早退路径加计数（谁 pop 了却没
  `release_record`），比继续在 VS 侧猜要快。
