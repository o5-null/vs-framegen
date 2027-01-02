# vxessfg（XeMfg）GPU 驻留路径第二轮性能优化与可用参数排查

日期：2027-01-01

## 目标

在 2026-12-31 批次连续性修复（见 `vxessfg-xemfg-resident-perf-2026-12-31.md`）基础上继续
优化 `vxessfg` + `VXESSFG_PROVIDER=xemfg` GPU 驻留路径，并排查哪些可用参数尚未接入。

## 一、热路径优化（`vs-fg`）

### 1. continuation 快速路径（fixer 子代理）

- `ngx_session.h`：`ResidentPass` 新增 `uint64_t outSignal`（由调用方分配）。
- `ngx_resident.cpp`：`providerReportsSuppression()` 门控 `recordDisableReset / readDisable /
  recordDisableReadback`（XeMfg 不报告抑制，省掉这些死活）；`signalValue = pass.outSignal`。
- `dlssg_gpu_stage.h` / `dlssg_gpu.cpp`：新增 `nextFenceValue()`，`signalFence()` 改为接受显式
  value；所有共享 fence 值（seed CUDA signal → pass2 CUDA signal → D3D12 copy-out signal）
  统一严格递增，修掉旧实现 CUDA signal 与 D3D12 signal 撞值（3 vs 3）隐患。
- `dlssg_gpu_filter.cpp`：`samePair/continuation/chainedPair/needSeed` 判定提前到 import 之前；
  continuation 帧跳过 `toColorBuffer/packMotion/signalFence`；motion 帧按需导入。
- 真实收益：1080p no-download 中位数约 -3%（交错 3 轮 A/B），不大；但建立了正确的 fence 语义
  与后续优化基础。

### 2. 惰性导入（主代理）

源码检查定位到 continuation 帧仍每帧导入 prev/cur 两帧（每帧 3 个平面：Vulkan export +
CUDA external memory map + addFrameRef），约 0.24–0.30 ms/帧，而 continuation 的 pass2 实际
不读任何颜色导入（只有内置度量 `measurePair` 或 hold 路径需要）。

- `dlssg_gpu_filter.cpp`：
  - 把外部 cut 属性读取与 `needsMeasure` 判定提前到 import 之前；
  - `wantPrev = needSeed || (needsMeasure && !measureCached)`；
    `wantCur = !continuation || (needsMeasure && !measureCached)`；
  - `hold` lambda 在需要时按需导入 `prev`（`prevImported` 标记）。

### 3. 对级度量缓存

CPU 路径已有 `fg::SceneMeasureCache`（同一对只测一次），GPU 路径缺失：一对的每个 slot
都对同一对源帧重复跑 `measurePair`（并因此被迫导入两帧）。

- `dlssg_gpu_stage.h`：`Stage` 增加 `measureValid / measurePairA / measurePairB /
  measureFormat / measure` 缓存；
- `dlssg_gpu_filter.cpp`：同一对且格式匹配（`ColorFormat::matches`）时复用测量结果，
  后续 slot 不再测量也不再为测量导入帧；hold 后仍可复用（像素不变）。

### 4. 已尝试但放弃

- 等待自旋（`waitSlot` 用 `_mm_pause` 自旋 400 µs 再退回事件等待）：
  交错 A/B 中位数无变化（1.15 ms vs 1.15 ms），均值/尾延迟仅 ~3% 噪声级波动，增加 CPU 空转
  与复杂度，已回退（`d3d12_ctx.cpp` 最终无 diff）。
- 细粒度计时探针（`VDLSSG_FINE`）与 `[fine]` 日志为临时诊断代码，已全部移除。

## 二、可用参数排查

XeSS 官方没有可切换的模型或档位（固定神经网络，仅 Ultra Performance/Ultra Quality 等画质
预设作用于超分）；XeSS-FG 由驱动决定代际。本机 `MFG-Unlocker` 的 XeFG 选项共 14 个键，其中
6 个已接入 vs-fg：

| 参数 | 映射 | 默认 | 实测 |
|---|---|---|---|
| `xemfg_model` | `XeFGModel` default/port | default | multi=2 时才可用 |
| `xemfg_tensor_cores` | `XeFGTensorCores` 0/1 | 1（on） | **on 明显更好**：tc0 1080p med 1.89–1.90 ms vs on 1.58–1.66 ms |
| `xemfg_tensor_cores_mask` | `XeFGTensorCoresMask` hex 0..0x1ffff | 1ffff | 未细测 |
| `xemfg_scene_change_threshold` | off/intel/0..1 | off | 未改 |
| `xemfg_hdr10_flag` | off/stock | off | 未改 |
| `xemfg_output_ring` | `XeFGOutputRing` 1/2 | 2 | ring=1 与默认在噪声内，无收益 |

其余 8 个键（FlipMetering/LeadUs/AmdFlipMeter/FlipQueue/NativeBuffers/PacingDiagnostics/
TensorCoresVulkanBarriers 等）属于 swapchain/宿主侧路径，不经过 D3D12 provider 的
`evaluate` 路径，不适用于本插件。环境变量 `RTXMFG_PROVIDER_WHOLE_BATCH`、
`RTXMFG_PROVIDER_PAIR_MIXED_INPUTS` 等此前已测过：whole-batch 中位数降但 p95 升，均值持平，
未暴露为默认。

`vk-interop/test/perf_ab.py` 增加通用 `--opt name=value` 透传（数值自动 int/float，其余字符串），
便于后续压测任意插件参数。

## 三、耗时拆解（用于定位剩余开销）

1080p（1920x816，multi=5，VDLSSG_TIMING+临时 VDLSSG_FINE）稳态 continuation 帧：

- 导入：~0.24–0.30 ms（惰性导入 + 度量缓存后消除）；
- `provider->evaluate` CPU 记录：~0.16 ms；
- `submit`（Close + ExecuteCommandLists + Signal）：~0.07 ms；
- `waitSlot` 阻塞：~0.76 ms（其中 GPU 时间戳 mark0→mark2 约 0.55 ms）；
- `readback`（waitFence + fromOutputBuffer + publishOutput）：~0.05 ms；
- 端到端稳态 ≈ 1.3–1.7 ms/生成帧（无计时开销），GPU 本身仅 0.55 ms。

## 四、验证与结果

宿主：VapourSynth R82 + `.venv\Scripts\python.exe`，`vk-interop/test/perf_ab.py`，
`run_bench.cmd`（`VXESSFG_PROVIDER=xemfg`），1080p 片段默认 clip，`--no-download`，
`--multi 5`，32 源帧（measure 60 个生成帧）。

### 正确性（sha256 对拍，全部 `same=True diff=0 n=40`）

- 1080p `--scene 0 --duplicate 0` 12 帧 multi4：与基线 `base-hash-1080.json` 一致；
- 1080p 默认阈值（scene 0.12 / dup 0.005，走 `measurePair` 路径）：与基线 DLL `defhash-base` 一致；
- 4K 3840x2160 真实 clip 默认阈值：与基线 DLL `defhash4k-base` 一致。

### 性能（交错 A/B，3 轮取中位趋势；DLL 直接原地替换 `vs-fg\bin\vxessfg.dll`）

1080p 默认阈值（走 measure 路径）：

| 版本 | mean (ms) | median (ms) | p95 (ms) |
|---|---|---|---|
| 基线 (`dll-base`, 所有本轮优化前) | 1.76 / 1.90 / 1.71 | 1.58 / 1.67 / 1.54 | 5.00 / 5.30 / 4.89 |
| 最终 (`dll-final`) | 1.34 / 1.38 / 1.39 | 1.11 / 1.16 / 1.15 | 4.29 / 4.12 / 4.40 |

→ mean 约 -23%，median 约 -28%，p95 约 -13~20%。

1080p `--scene 0 --duplicate 0`（无内置度量，纯惰性导入收益）：

| 版本 | mean (ms) | median (ms) |
|---|---|---|
| 基线 | 2.04 / 1.93 / 1.98 | 1.74 / 1.66 / 1.73 |
| 仅第一轮修复 | 1.96 / 2.04 / 1.94 | 1.61 / 1.68 / 1.67 |
| 惰性导入 | 1.75 / 1.70 / 1.69 | 1.37 / 1.35 / 1.28 |

→ 相对基线 mean 约 -14%，median 约 -22%；相对仅第一轮修复 mean 约 -13%，median 约 -19%。

4K（3840x2160，12 帧 multi4，`--scene 0 --duplicate 0 --no-download`）：基线 med 4.65–4.90 ms，
最终 4.35–5.30 ms，波动大，无可测收益（4K 单帧 GPU 与搬运成本高，导入节省占比小）。

## 五、修改文件

- `vs-fg/src/engines/ngx/dlssg_gpu_filter.cpp`（惰性导入、对级度量缓存、continuation 快速路径）
- `vs-fg/src/engines/ngx/dlssg_gpu_stage.h`（度量缓存字段、fence 注释/声明）
- `vs-fg/src/engines/ngx/dlssg_gpu.cpp`（`nextFenceValue`、`signalFence` 显式值）
- `vs-fg/src/engines/ngx/ngx_resident.cpp`（抑制上报门控、outSignal）
- `vs-fg/src/engines/ngx/ngx_session.h`（`ResidentPass.outSignal`）
- `vk-interop/test/perf_ab.py`（移除已废弃的 `resident=2` 参数、新增 `--opt name=value`）
- 未提交 git；构建 `vs-fg\src\build.bat vxessfg` 退出码 0。

## 六、第三轮：共享 fence 根因修复与异步 pass2（2027-01-01 续）

### 1. 根因：共享 fence 从未生效

`d3d12_ctx_resident.cpp` 的 `enableResident()` 用 `D3D12_FENCE_FLAG_NONE` 创建 D3D12 fence，
`CreateSharedHandle` 静默失败，`residentFenceHandle` 为空，`dlssg_gpu.cpp` 的
`importExternalSemaphore` 从未执行（`fenceSem == nullptr`）。因此尽管 `sharedFence` 日志为 1，
所有帧一直走 host 同步（CPU 每帧等待），GPU 侧 fence 从未参与排序。改为
`D3D12_FENCE_FLAG_SHARED` 后，CUDA/D3D12 共享 fence 才真正建立。

同时发现 `recordResidentCopyOut()` 在录制期调用 `queue_->Signal(residentFence_, value)`，
D3D12 队列的 Signal 实际排在 `ExecuteCommandLists` 之前，导致 CUDA 侧可能读到上一帧的
`resident_[4]`（异步首测 1080p 每对首帧重复上一对末帧）。修复为 `Gpu::pendingResidentSignal_`
记录待发信号，在 `submit()` 的 `ExecuteCommandLists` 之后再由队列 Signal。

### 2. 异步 pass2 流水线

- `ngx_session.h` / `ngx_resident.cpp`：新增 `providerReportsSuppression()` 供过滤层判断。
- `dlssg_gpu_stage.h`：`Stage` 新增 `readDoneFence` 与 `pass2Toggle`。
- `dlssg_gpu_filter.cpp`：
  - `asyncPass = session && sharedFence && !providerReportsSuppression()`（XeMfg 为真）；
  - continuation 的 `cudaValue = asyncPass ? readDoneFence : 0`；`pass2Slot` 让 seed 用 slot 0、
    evaluation 在 slot 0/1 间交替，避免与上一帧 GPU 工作抢同一命令分配器；
  - 发布阶段 `fromOutputBuffer` 后由 D3D12 侧 `signalFence(readDone)` 回写 CUDA fence，
    异步路径不再在提交时等待 GPU 完成，等待推迟到后续帧/宿主阶段。

### 3. 参数审计结论（无新增大块未接入项）

MFG-Unlocker `optiscaler_host.cpp` 的 `kXefgOverrideKeys` 共 14 个键，vxessfg/vpy 选项
接入了其中 7 个（对应 6 个选项：`xemfg_model` → `XeFGModel`/`RtxmfgModel`、
`xemfg_tensor_cores` → `XeFGTensorCores`、`xemfg_tensor_cores_mask`、
`xemfg_scene_change_threshold`、`xemfg_hdr10_flag` → `XeFGHdr10Flag`、`xemfg_output_ring`）。
其余 7 个键（`XeFGTensorCoresVulkanBarriers`、`XeFGFlipMetering`、`XeFGFlipMeteringLeadUs`、
`XeFGAmdFlipMeter`、`XeFGFlipQueue`、`XeFGPacingDiagnostics`、`XeFGNativeBuffers`）只服务宿主
换链/节奏路径（OptiScaler 换链主机或 `sdk_pacing`），D3D12 provider 实际走
`d3d12_provider.cpp` 的 `Evaluate`，`vxessfg` 没有可暴露给播放器的入口；其余可调项此前也
测过 `WHOLE_BATCH` 路径与 `xemfg_tensor_cores` 开关，均无稳定收益（tensor cores 默认为开，
关掉反而增加 CPU 提交成本）。结论：没有遗漏的、能直接影响 `vxessfg` 性能的参数。

### 4. 第三轮验证与性能

- 正确性：1080p（`--multi 4 --scene 0 --duplicate 0`，40 帧哈希）与基线
  `base-hash-1080.json` 完全一致；4K `clip2160p_60s_loop.mkv` 与上一版 dll 哈希 40/40 一致。
- 1080p `--no-download` 24 帧交替 A/B（上一版 vs 本轮）：mean 1.925/1.944/1.966 →
  1.362/1.474/1.371 ms，median 1.421/1.587/1.442 → 1.329/1.451/1.258 ms（mean 约 -28%）。
- 本轮后 `VDLSSG_TIMING` 中 `async=1 sharedFence=1`，pass2 等待转移到后续帧提交段。
- 清理：移除 `dlssg_gpu.cpp` 临时调试输出、`dlssg_gpu_filter.cpp` 临时日志行，并去掉
  `repos/MFG-Unlocker/source/native/xess/d3d12_provider.cpp` 的临时计时探针；重建后
  `vs-fg\bin\vxessfg.dll`、`vs-fg\bin\vdlssg.dll` 与干净的 `MFGUnlocker.dll` 均已部署。
- 已知环境现象（非本轮引入）：本机 `vdlssg` + `VDLSSG_PROVIDER=mfg` 在 `--no-download`
  测试下会访问冲突崩溃，已用 HEAD 基线构建复现同样崩溃；`vdlssg` 默认 `sm86` 的
  GPU 驻留路径正常（1080p 12 帧 multi4 no-download median 1.08 ms）。
