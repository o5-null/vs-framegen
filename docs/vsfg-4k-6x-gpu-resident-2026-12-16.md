# vsfg GPU 全驻留 4K 6× 性能测试（2026-12-16）

## 条件
- 素材：`2160p_vp9_yuv420p_8bit_sdr_189s_mtx_vp9_2160p.mkv`（3840×2160，4K 30fps 源）
- 命令：`C:\msys64\clang64\bin\python.exe vk-interop\test\perf_ab.py <engine> gpu 16 vs-fg\bin --w 3840 --h 2160 --clip <clip> --start 10 --multi 6 --scene 0 --duplicate 0`
  - `gpu` 模式 = 源 `std.GPUUpload` → `FrameGen(resident=2)` → `std.GPUDownload`（全驻留路径）
  - **必须 `--scene 0 --duplicate 0`**：见下文「崩溃」
- 构建：vs-fg\bin vdlssg.dll 09:38:08（496640 B）、vvfg.dll 09:40:56（292352 B）
- 预算：4K30×6 = 180 fps → 5.56 ms/输出帧，33.3 ms/对

## 结果（4 次交替，有效 3 轮）

| 引擎 | 轮次 | 生成帧中位 ms | 每输出帧均值 ms | fps | p95 | 退出码 |
|---|---|---|---|---|---|---|
| vvfg | r1 | 5.95 | 5.81 | 172.0 | 8.08 | 0 |
| vvfg | r2 | 6.25 | 5.96 | 167.8 | 8.38 | 0 |
| vvfg | dump | 5.90 | 5.80 | 171.4 | — | 0 |
| vdlssg | r1 | 5.54 | 5.48 | 182.5 | 6.97 | 0 |
| vdlssg | r2 | 5.85 | 5.72 | 174.9 | 7.39 | **0xC0000005**（结果已打印，收尾阶段崩） |
| vdlssg | dump | 5.51 | 6.01 | 166.4 | — | 0 |

- **vdlssg gpu 约 175–183 fps**，在 180 预算线上附近（超/欠 ±2%）；**vvfg gpu 约 167–172 fps**，欠预算约 ~5–8%。
- 对比 **CPU 路径**（`docs/vsfg-4k-6x-perf-2026-12-16-r2.md`）：vdlssg cpu 220–225 fps；vvfg cpu 164–168 fps。
  - vdlssg 走全场驻留反而**比 CPU 路径慢 ~20%**（CPU 220+ vs GPU 驻留 175–183）。
  - vvfg 两种路径基本一致（CPU 164–168 vs GPU 167–172，驻留略优几个 fps）。
- 对照更早基线（08:54，CPU 路径旧构建：vdlssg 160–164、vvfg 111–113），两者的驻留路径都显著高于那条旧基线。

## 分槽（带 dump 一场，70 生成帧）
- **vvfg**：slot1 6.16 / slot2 6.29 / slot3 5.68 / slot4 5.81 / slot5 5.76（各槽均衡，无对首尖峰）；直通帧均值 3.85 ms。
- **vdlssg**：slot1 6.62 / slot2 5.83 / slot3 5.51 / slot4 4.94 / slot5 5.10；直通帧均值 4.07 ms；存在 10–19.7 ms 长尾（slot4/5 max 19+）。
- 与 CPU 路径不同：GPU 驻留下两引擎的「对首」不再是 14 ms 尖峰，所有槽 5–6 ms 均衡；直通帧（对首）3.9–4.1 ms。

## 关键发现：vvfg GPU 驻留默认配置崩溃（0xC0000005）
- 现象：`vvfg.FrameGen(gpu_clip, resident=2)` 在 `get_frame(1)`（首帧插帧）访问违例；`get_frame(0)` 正常；与 `multi`、分辨率、线程无关。
- 根因：默认 `scene_threshold=0.12`（`fg_create.cpp:618`）触发内置检测 → `vfg_gpu.cpp:623` `measurePair()` → `measurePairHost()`，
  该函数在**主机**直接解引用 `a.plane[0].base`（`vfg_gpu.cpp:567-581`），而那是 `cuImportExternalMemory` 得到的
  **CUDA 设备指针**，主机读必然 AV。异常地址 `vvfg.dll+0x10316`：`movzx eax, byte ptr [rcx+rax]`，正是 `measurePairHost` 的 `luma()`。
  （背景：2026-12-11 从 GPU `measurePair` kernel 回读改为主机测量，见 `vfg_gpu.cpp:615-618` 注释；在当时 `resident=2` 测试中应有场景阈值已关闭或未被覆盖路径。）
- 绕过：`--scene 0 --duplicate 0`（或 vpy 传 `scene_threshold=0, duplicate_threshold=0`）。此时 `needsMeasure=false`，直接走 `toSourceSlot` 内核路线，正常。
- 需修：`measurePair` 不能读主机指针；要么恢复 GPU 侧 measure kernel + 小结构回读（或异步事件），要么对 resident=2 在 `decide` 前强制跳过 detect（fg_create.cpp:720 已经 warning 说 scene_threshold 被忽略但实际还执行了）。

## 遗留问题
- vdlssg gpu 偶发退出阶段 `0xC0000005`（r2 轮测完打印结果后的退出收尾；之前 CPU 路径也偶发），不进测得的耗时行但应排查。
- 4K 6× 下 GPU 驻留 vdlssg 比 CPU 路径慢（~183 vs ~225 fps），可能的原因：D3D12 共享 buffer 桥的上传/回读或 resident 路径每帧的 import/export/handle 管理开销；需单独 profile。
- 本轮未测 vvfg 的 `--scene 0` 之外是否只需关 scene（duplicate 保持默认是否也触发 measure；`needsMeasure = scene>0 || duplicate>0`，任一 >0 即走 host measure，所以两个都要 0）。


## 为什么 vdlssg 全驻留反而比 CPU 路径慢（根因分析）

结论：**慢的不是“驻留”，是 resident 路径丢了 CPU 路径的异步 pass 流水线；每次 pass 都同步等 GPU。**

### 一帧的同步点对比（4K 6×，每输出帧一次 get_frame）

- **CPU 路径**（`ngx_generate.cpp` 的 async pass ring，:117-125）：reset pass、output pass 用 `runPass(..., async=true)` + `Gpu::beginSlot/submit` 背靠背提交，下一 slot 的 pass 在当前帧 readback 前就提交为 prefetch（:344-356），`waitSlot` 只在真正需要读回的那一 slot 上等一次。实测 `VDLSSG_ASYNC=0` 关掉这条流水后，吞吐从 **220–225 fps 掉到 163.7 fps**（生成帧中位 2.32 → 4.12 ms）——异步重叠省下的正好是每次 pass 的“提交→等 GPU 跑完”这一段。
- **resident 路径**（`dlssg_gpu_filter.cpp` + `ngx_resident.cpp`）：`residentRun(pass1)` 末尾 `endAndWait()`（`ngx_resident.cpp:112`，= `submit` + `waitSlot` 的 `WaitForSingleObject(fenceEvent_, INFINITE)`），然后 `toColorBuffer(cur)+signalFence`，再 `residentRun(pass2)` 又一次 `endAndWait()`，最后 `waitFence(signal2)`（`dlssg_gpu.cpp:92`，CUDA 流 `cuWaitExternalSemaphoresAsync`）+ `fromOutputBuffer`。也就是说一帧里 **两次 CPU 阻塞等 D3D12 队列**（pass1、pass2），第三处 `waitFence` 在 CUDA 流上等 D3D12 fence。日志 `result.gpuMs 0.07 ms / wall 3.7–4.6 ms` 就是这个含义：`gpuMs` 是 GPU 时间戳间隔，`wall` 是 `residentRun` 的墙钟，墙钟远大于 GPU 时间说明主机在等队列。
- 一帧里 **NGX 的 Evaluate 在 pass1（reset，不产出图）和 pass2（产出图）各跑一次**，每跑一次就 `endAndWait` 一次；CPU 路径的 pass1 与 pass2 本来也能重叠（reset pass 的结果丢弃却仍占一次完整 eval 是既有设计，但代价在 resident 下完全暴露为串行墙钟）。

### 其它因素（次要）

- 每帧要做 4 次 `cuImportExternalMemory/CUexternalMemory` 等 per-frame import（通过 `releaseImports` 注释可知每帧都 import/归还）；CPU 路径是 upload → readback 两次 copy，没有 crossing-fence 语义。
- vvfg 的 resident 路径反而没掉速（167–172 vs CPU 164–168），因为 `vfg_gpu_filter.cpp:379-410` 的 `generateDeviceAsync` 明确“提交即可……主机不再等整条 lane 流，重叠本帧的转换、拷贝与发布”。同样是驻留，vvfg 保留了异步，vdlssg 没有。
- CPU 路径直通（对首）4.3–4.5ms、resident 直通 3.9–4.1ms，驻留在直通帧上确实更快一点，也说明拷贝/上传不是问题；问题只在生成帧的串行等待。

### 修复方向（供参考）

1. 把 `residentRun` 的 `endAndWait` 拆成 `submit` +（下一 pass 前才）`waitSlot`，让 pass1 与 `toColorBuffer(cur)`/pass2 重叠；`waitFence(signal2)` 只是 CUDA 流的异步等待，可不阻塞主机（现已在 stream 上排队）。
2. 但 `recordResidentWait`/`recordResidentCopyOut` 是跨队列（D3D12 ↔ CUDA）的，要小心“当前帧 pass2 的 eval 要等上一帧信号的值”这类链式依赖；CPU 路径的 `kRingSlots` 多槽思想可复用（`Gpu::beginSlot` 已有 ring，只是 resident 走 slot 0 且立刻 waitSlot）。
3. 预期收益：把 vdlssg resident 的 175–183 fps 拉回 220+ 量级；一帧只剩一次真正的等待。


## 2026-12-16 下午：落地异步 pass1 + 事件化延迟归还（vdlssg GPU 驻留）

### 改了什么

1. **异步 pass1**（`ngx_resident.cpp` / `ngx_session_impl.h` / `dlssg_gpu_filter.cpp` / `d3d12_ctx.*`）
   - `residentRun(slot, pass, ..., bool async)`：pass1 用 `async=true`，只提交不立刻等；pass2 前再等 pass1 槽位。
   - 结果：**对墙钟无收益**（单轮 5.77→5.14 mean 属于噪声范围）。原因：pass2 的 `waitSlot` 仍让 GPU 串行跑 pass1+pass2，而 pass1 主机侧本来只占 ~0.3 ms。保留该改动无代价，但不是瓶颈。

2. **事件化延迟归还（defer release）**（照搬 `vfg_gpu.cpp` 的 deferRelease）
   - 新增 `dlssg_gpu_stage.h`：`ImportedFrame::held`、`Stage::PendingRelease`、`pending[]`（kPendingReleases=6）及 `pendingHead/Count/Waits`。
   - `dlssg_gpu.cpp`：`finishImports` 把 import 的归还改成 record CUDA event 后放进 pending 队列，event 完成后由 `drainCompleted` 用 `releaseOne` 归还；`destroyStage` 里 `drainAllPending` + `destroyPendingEvents` 兜底。
   - `importFrame`/`importField`/`importOutput` 末尾 `held = vsapi->addFrameRef(frame)`，保证归还前 VS 帧存活。
   - 实测分段（VDLSSG_TIMING=1）：release 0.75–0.7 → 0.09–0.75（平均明显下降），import 0.18–0.7，toColor 0.14–0.19，pass2 0.82–1.32，readback 0.28–1.36，wall 3.3→~2.4–2.6。
   - **4K 6× 结果**：vdlssg GPU 驻留 mean/median/p95 = 4.67/4.42/7.15 与 4.07/4.11/6.25（passthru 3.9–4.3），改动前 ~5.0–5.8 → **降到 ~4.1–4.7 ms（~215–245 fps）**，接近 CPU 路径（4.79 mean）。

### 退出阶段 0xC0000005 定位
- VEH 抓到崩溃地址在 `vs-fg\bin\dlss45\dlssg_sm86\backend\sm86_backend.dll+0`——进程退出 DLL detach 时崩在引擎 sm86 backend，**与插件/本次改动无关**（perf_ab 注释早有记录）。vdlssg_resident.py 5 次验收全 PASS，无需处理。

### 其它发现（未修，记录备查）
- `perf_ab --hash` 下 vdlssg GPU 路径生成帧 hash 全相同（每 slot 一个值，slot 间相同），与 CPU 路径 hash 不同；但 `vk-interop/test/vdlssg_resident.py` 验收 PASS（16 帧 640×360，luma max|cpu-gpu|=1，插值帧非源帧）。疑为 hash 取的是上一帧/错位帧，需单独看。
