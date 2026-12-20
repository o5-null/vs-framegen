# vdlssg mfg Vulkan 通道 4K 性能诊断（Nsight Systems，2026-12-21）

> 宿主：VapourSynth R82 / API 4.3（`C:\msys64\clang64\bin\python.exe`）。
> 被测 DLL：`E:\code\dlssg-vfi\vs-fg\bin\vdlssg.dll`（2026-12-20 22:47:18，含 `c6a574a` CPU 路径优化）。
> 脚本：`$env:TEMP\opencode\vs_fg_mfg_test\bench_4k.py`（3840×1632 10-bit HEVC 第 100 帧起 16 帧，RGBS，`multi=2`，预热后测）。
> 工具：Nsight Systems 2025.6.3，管理员 PowerShell 运行 `run_nsys.ps1`（`--trace=vulkan,dx12,cuda,nvtx`）。
> 原始数据：`$env:TEMP\opencode\vs_fg_mfg_test\nsys_mfg_m2.nsys-rep`（207.9 MB）、`nsys_sm86_m2.nsys-rep`（208.7 MB）
> 及导出 sqlite（`nsys_mfg_m2.sqlite` 2.36 GB、`nsys_sm86_m2.sqlite` 2.50 GB）；两份运行日志 `nsys_*_run.log`。

## 结论

1. **GPU 推理本身不是瓶颈**：3840×1632 RGBS `multi=2` 下 mfg Vulkan 的 NGX eval 为 10–15 ms/插帧（插件 `eval_ms` 9.1–9.8 ms），
   sm86 D3D12 的 pair eval（含上传/回读拷贝）13.6 ms（中位）；4K 3840×2160 YUV `multi=6` 下 `gpu_ms` 仅 4–5 ms/帧。
2. **mfg Vulkan 通道（`provider=mfg` 默认通道）是同步执行**：`NgxVkRunner::generate()` 每次 `submitAndWait`
   （`vs-fg/src/engines/ngx/mfg/ngx_vk_runner.h:509/519`）等 GPU 完成（`vkWaitForFences` 32 次合计 230.6 ms / 912 ms 生成跨度 ≈ 25%），
   之后才 CPU `unpackColor`（6.4–12.5 ms），而下一对前还要 CPU `packColor`（6.2–7.8 ms）。
   **GPU 与 CPU 全程串行**：每对 ≈ reset 等 0.8 ms + pack 6.2–7.8 ms + GPU 10–15 ms + unpack 6.4–12.5 ms ≈ 24–35 ms。
3. **CPU 侧时间几乎全是 host pack/unpack**（RGBS float32 ↔ F16/RGB10 的逐像素转换，3840×1632 每帧 398 MB 浮点平面）：
   - mfg trace 生成窗口 912 ms 内进程采样 14187 个：主线程 1342 个，其中 67% 在内核等待（`ntoskrnl`，等 fence）、
     12% `nvapi64_impl.dll`（NGX API 调用）、8% `win32u`（等待对象）；真正干活的 vdlssg 热点全在线程池 worker 上
     （全线程 `vdlssg.dll` 1993 个 = 14%）。
   - 热点地址反汇编（vdlssg 加载基址 0x7ffb30a70000）：`RVA 0x2c406` = `vcvtph2ps` + `vextractps`（unpack F16→F32 解交错，759 样本）；
     `RVA 0x2bd7d/0x2bd8d/0x2bd95` = `vinsertps`（pack F32→F16 打包，678 样本）；`RVA 0x14896–0x1490a` = 标量光流乘法/累加（~170 样本）。
4. **D3D12 通道（sm86）的 HostScheduler 只在"对"内预取**：`mfCount = multi - 1`（`vs-fg/src/engines/ngx/bridge_pipeline.cpp:341`），
   `multi=2` 时只有 1 个插帧，`mfIndex < mfCount`（`vs-fg/src/common/cpu_schedule.cpp:74`）恒为假 → 无预取，
   每次 reset(1.34 ms GPU) + pack(4.8 ms host) + eval(13.6 ms GPU) + 等 GPU + unpack(~11.6 ms host) 全串行 ≈ 31 ms/对；
   `multi≥3` 时对内有多个插帧才能重叠（m6 时 ~7–10 ms/帧）。这也解释了为什么 4K RGBS `multi=2` 比 `multi=6` 的每帧耗时差 2–3 倍。
5. **历史 4K 160 fps 的口径是 YUV420P8 + `multi=6`**（`docs/vsfg-4k-6x-perf-2026-12-16.md`，`perf_ab.py` 生成 YUV 源），
   当时 `vdlssg` 生成帧中位 4.36 ms、整体 160–164 fps。2026-12-20 用 `perf_ab2.py` 同口径（3840×2160 YUV420P8，`multi=6`）复测：
   sm86 D3D12 146–147 fps、mfg D3D12 144–146 fps（生成帧中位 5.2–5.4 ms），与历史一致（差 ~10%，期间后台 GPU 占用 25–35%）。
   4K **RGBS** 的慢数字（m6：sm86 D3D12 34–39 fps、mfg D3D12 36–40 fps、mfg Vulkan 32–34 fps）是不同输入格式，不能与 160 fps 直接比。

## 4K 3840×2160 `multi=6` 对比（`perf_ab2.py`，YUV420P8 vs RGBS）

| 通道 | YUV420P8 整体 fps（生成帧中位） | RGBS 整体 fps（wall 中位 / 生成帧中位） |
|---|---|---|
| sm86 D3D12 | 144–147（5.2–5.4 ms） | 34.0–38.7（12.7–13.3 / 17.4–18.2 ms；rb 11.3–12.2、gpu 7.8–8.4、cp 5.7–6.1） |
| mfg D3D12 | 136–146（5.1–5.5 ms） | 35.6–40.1（12.1–12.8 / 16.7–17.5 ms） |
| mfg Vulkan（默认） | 不可用：仅支持 RGBS，报 `supports RGBS frames only` | 32.2–33.6（18.7–19.4 / 23.0–23.9 ms；eval 9.1–9.8、rb 9.1–9.3） |

- YUV 快是因为每帧只搬 12.4 MB 平面（host `yuvRowToRgb` 转 RGB10），RGBS 是 398 MB float32 平面（每帧 pack+unpack 两次）。
- k7 主线无 SR 时喂 YUV 平面（`k7sfunc/src/k7sfunc/mod_vpy.py:2207-2210`），因此 **mfg 默认 Vulkan 通道目前在 k7 主线会直接报错**，
  必须 `VDLSSG_CHANNEL=d3d12` 才能用；要让"默认 Vulkan"真正可用，需要给 Vulkan 通道加 YUV 输入支持。

## mfg Vulkan trace（3840×1632 RGBS `multi=2`，15 对，总跨度 ~910 ms）

- `VULKAN_API`：`vkCreateDevice` 1× 422.3 ms（init）；`vkWaitForFences` 32× 合计 230.6 ms，max 15.05 ms；
  `vkQueueSubmit` 32× 合计 5.78 ms（max 0.85 ms）；`vkBeginCommandBuffer` 32× 3.53 ms（max 2.99 ms）；`vkAllocateMemory` 216× 53.3 ms（init）。
- 每对时间线（相对首个 submit）：reset submit → wait 0.8 ms（reset GPU）→ host gap 6.2–7.8 ms（packColor(cur)+record+submit）
  → pair submit → wait 10–15 ms（GPU eval+上传/回读拷贝）→ host gap 6.4–12.5 ms（unpackColor+VS 帧处理；离群 35.4/38.6/39.8 ms）。
- 诊断：CUPTI 仅 3 个 CUDA runtime 事件（本机 CUDA 硬件追踪不支持，Vulkan 通道无 GPU kernel 活动表）；DX12 事件 0 条（符合预期）。
- CPU 采样窗口 [4.428 s, 5.340 s]：进程 14187 样本。全线程 leaf 模块：`ntoskrnl` 10272、`vdlssg.dll` 1993、
  `ntdll` 1547、`nvapi64_impl` 165、`win32u` 116。线程池约 30 个 worker（每线程 400–700 样本），主线程 1342 样本（ntoskrnl 904、nvapi64_impl 165、ntdll 119、win32u 110、vdlssg 2）。

## sm86 D3D12 trace（3840×1632 RGBS `multi=2`，15 对，总跨度 485 ms）

- `DX12_API`：`CreateCommittedResource` 191× 127.9 ms（init）；`ExecuteCommandLists` 31× 合计 20.16 ms（首个含预热 9.57 ms，
  其余 0.08–0.41 ms）；`CreateHeap` 2× 7.73 ms；`CopyBufferRegion` 127× 0.81 ms；`Map` 147× 0.67 ms；`CopyTextureRegion` 33× 0.39 ms。
- `DX12_WORKLOAD`：每对 2 个 workload —— reset ≈ 1.34 ms（中位）、pair eval（含上传/回读拷贝）≈ 13.6 ms（中位，mean 13.1，max 15.39）。
- 主机间隔：reset submit → eval submit 中位 4.80 ms（pack/上传暂存准备）；eval submit → 下一对 reset submit 中位 25.22 ms
  （GPU 等待 13.6 + unpack ~11.6）。全串行，无重叠。
- CPU 采样（窗口 7.642–8.128 s，9791 样本）：`ntoskrnl` 6382、`vdlssg.dll` 1966（20%）、`ntdll` 1338、`win32u` 39、
  `nvlddmkm.sys` 11、`nvwgf2umx` 8、`D3D12Core` 5、`nvngx_dlssg` 5。主线程仅 246 样本（166 ntoskrnl + 52 ntdll + 24 win32u），
  工作都在 ~30 个线程池 worker 上；热点与 mfg 相同（F16C pack/unpack 与标量光流）。

## 改进方向（按收益排序，尚未实施）

1. **Vulkan 通道流水线化（去掉 `submitAndWait` 串行）**：两套 staging/readback + 两个命令缓冲 + timeline semaphore，
   在 GPU eval 插帧 k+1 时 CPU unpack 插帧 k；跨对时把下一对的 pack/upload 与当前对末帧 unpack 重叠
   （对 `multi=2` 尤其关键，因为 D3D12 的 HostScheduler 在 `multi=2` 下也没有可预取的插帧）。
   理论上限：每帧 ≈ max(GPU 10–15 ms, host pack+unpack 12–20 ms) → 4K RGBS `multi=2` 从 ~31 ms/对 降到 ~20 ms/对。
2. **Vulkan 通道支持 YUV420P8 输入**（复用 `common/yuv.h` 的 `yuvRowToRgb` 在 CPU 侧转 RGB10，或上传平面在私有设备 compute shader 转）：
   k7 主线（无 SR）走 YUV，每帧只 12.4 MB；加上后 mfg 默认 Vulkan 通道在 k7 主线才可用，并回到 ~140 fps 量级。
3. **降低 RGBS 转换开销**：pack 的 alpha 通道可省（R16G16B16A16 上传时 A 恒 1）；unpack 可用非临时写/更宽 SIMD；
   标量光流占 ~10% 样本，可 AVX2 化。收益有限（pack/unpack 是内存带宽受限，3840×1632×8B 读写 ×2）。
4. 若保留 D3D12 通道：可让 HostScheduler 跨对预取（`multi=2` 时先提交下一对 reset/upload/eval 再 unpack 当前输出），
   但用户已定方向为 Vulkan 通道，优先级低于 1/2。

## 复现

```powershell
# 管理员 PowerShell
powershell -NoProfile -ExecutionPolicy Bypass -File "C:\Users\benben\AppData\Local\Temp\opencode\vs_fg_mfg_test\run_nsys.ps1"
# 导出 sqlite 后分析脚本：$env:TEMP\sm_samp.py / sm_stat.py / sm_dis2.py
```
