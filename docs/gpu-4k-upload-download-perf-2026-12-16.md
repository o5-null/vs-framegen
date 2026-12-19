# vsfg GPU 4K 帧上传/下载性能（2026-12-16）

测量 4K（3840×2160，YUV420P8）下 GPU 驻留链路各段开销：VS Vulkan 帧上传/下载、CUDA↔D3D12 共享缓冲桥的上下变换、NGX GPU 时间。

## 条件
- 素材：`测试数据\media\codec\2160p_vp9_yuv420p_8bit_sdr_189s_mtx_vp9_2160p.mkv`（4K30，SDR）
- 构建：`vs-fg\bin`（含 workspace 未提交改动：GPU YUV upload/readback、AVX2 等），vdlssg.dll 14:22:57（res. timing 补丁已撤回）
- Python：`C:\msys64\clang64\bin\python.exe`（VS R82 核心，API 4.3，Vulkan/nrGPU 可用）
- 设备：NVIDIA GeForce RTX 3080（`core.vulkan_device_info`）
- 素材帧在 host 上（`perf_ab.make_source`），4K 6×，必须 `--scene 0 --duplicate 0`

## 1. VS Vulkan 侧 4K 上传/下载（`vk-interop/test/gpu_xfer_4k.py`，14 帧）

| 链 | mean ms/帧 | median | 说明 |
|---|---|---|---|
| src（CPU/host） | 1.98 | 1.95 | host 帧读取 |
| `GPUUpload` | 3.50 | 3.45 | host→Vulkan 上传（**≈1.5 ms 纯上传**） |
| `GPUUpload → GPUDownload` | 2.67 | 2.45 | 往返下载，与上传同量级（流水线重叠） |
| `GPUUpload → BoxBlur` | 0.77 | 0.74 | GPU 滤镜（几乎免费，相对传输入） |
| `GPUUpload → BoxBlur → GPUDownload` | 3.12 | 3.10 | |

结论：4K 一帧 12.4 MB，VS 的 GPU→CPU 下载单帧约 **1 ms 量级**（与 user-space memcpy 4K 0.94 ms 同量级），上传约 **1.5 ms**。BoxBlur 在 GPU 上被传输掩盖。即 GPU 侧任一次往返 ~2.5–3.5 ms，占 180fps 预算（5.56 ms/输出帧）一半以上；生产链（GPU 驻留）不下载宿主帧，故这部分不进入引擎链路。

## 2. vdlssg GPU 驻留（FrameGen resident=2）4K 6× 分段时间（`VDLSSG_RESIDENT_TIMING=1`，临时插桩，已撤回）

测试：`perf_ab.py vdlssg gpu 10 vs-fg\bin --w 3840 --h 2160 --multi 6 --scene 0 --duplicate 0 --log 1`
每次生成帧（n=1..65，pass-through 帧 n%6==0 无此行）各段 host 累计（中位数，ms）：

| 段 | 中位 | 包含 |
|---|---|---|
| `color1` | 0.02 | `toColorBuffer(prev,kColor0)` 内核 launch 返回时间（非执行完，内核同 CUDA 流异步） |
| `pass1` | 0.63（slot1 1.21） | `residentRun(pass1 reset=true)` 整段：`begin`+D3D12 `Wait(fence)`+ColorCopyIn+MotionCopyIn+`recordPreEvaluate`+NGX Evaluate+`endAndWait`（提交并等 D3D12 队列完成） |
| `color2` | 0.02 | `toColorBuffer(cur,kColor1)` |
| `pass2` | 0.65 | `residentRun(pass2)` 整段（含 NGX Evaluate + `recordResidentCopyOut` output→shared[4] + queue Signal + endAndWait） |
| `waitfrom` | 0.89 | `waitFence(signal2)` + `fromOutputBuffer`（import 输出帧平面 + rgb10ToYuv kernel + finishImports streamSync + cuMemFree）+ `publishOutput` |
| `wall` | 3.12（整段 3.2） | pair 首帧 `fetchPairForExport` + importFrame×2 + importField + decide + 以上各段 + 日志，含 releaseImports/releasePair |

- `result.evaluateMs`/`gpuMs`/`copyMs` 在驻留路径日志一直是 **0.07 ms**（`cp 0.00`）：这不是 GPU 真实耗时，而是复位 pass 的 `begin`→`mark(0)` 之间时间戳口径问题（query 在 slot 复用后 `marks` 掩码已清零，`pass1` 走 `recordPreEvaluate` 的 mark(0) 但在 `recordResidentWait`/ColorCopyIn 之后），不可用于推断 GPU 耗时。
- 对比 CPU 路径同构建：vdlssg 4K 6× 218 fps（`docs/vsfg-4k-6x-perf-2026-12-16.md`）；GPU 驻留 ~187 fps（本构建，旧 175–183），主要差在每对两次 `residentRun` 的 `endAndWait` 同步（D3D12 队列整段 Wait，~0.6 ms/pass + 首次 pair 10.6 ms 初始化）。
- 与用户问题直接相关：**GPU 驻留路径的"上传"是 CUDA kernel `yuvToRgb10` 写 D3D12 共享 buffer（color1/2 各 0.02 ms host 侧，GPU 内核执行被下一 pass 的 Wait 吸收）；"下载"是 `waitFence`+`rgb10ToYuv`+import/free 输出帧（waitfrom 0.89 ms）**。下载侧 ~0.9 ms/生成帧是可见的最大单项 host 开销，其中含 import 输出帧 3 平面（每帧新 VSFrame → `cuImportExternalMemory` + `cuMemFree`）与 streamSync。

## 3. vvfg GPU 驻留对照（`perf_ab.py vvfg gpu`）

- 4K 6×：中位 5.97 ms、167.6 fps（与旧文档 167–172 一致）；`vvfg` GPU 驻留日志 `gpu-resident 6.87/5.09/1.08/4.57/0.94 ms`（convert/hit 交替，slots 2–5 有 ~1 ms 与 ~4.6 ms 两类）。
- 首帧 16.4 ms 与 vdlssg 16.5 ms 相当。

## 4. 结论与建议
- **VS 层 4K 上传 ≈ 1.5 ms、下载 ≈ 1 ms**（一次往返 ~2.7–3.5 ms）；这是 CPU 素材走 GPU 链必经开销。
- **GPU 驻留链无 VS 上传/下载**，瓶颈在：① 每对两次 `residentRun` 的完整队列等待（pass1+pass2 ≈ 1.3 ms/帧），② 输出下载段 `waitFence/fromOutputBuffer` ≈ 0.9 ms/帧（含每帧 `importOutput` + `finishImports` streamSync），③ 每对首帧 import/决策约 0.6–1.5 ms 长尾。
- 若继续优化：下载侧可把输出帧平面 import 缓存（按 VS 池块复用）而非每帧 cuImport/cuMemFree；residentRun 的 `endAndWait` 可与下一 pass 的 D3D12 提交重叠（需双缓冲 ring，当前 `beginSlot` 已等槽 fence）。
- 附：`perf_ab.py vdlssg gpu` 退出码偶发 `-1073741819`（0xC0000005，结果已打印后收尾阶段），与 `docs/vsfg-4k-6x-gpu-resident-2026-12-16.md` 遗留问题一致，本次未修。
- 临时文件：`work/gpu_xfer_4k.py`（已放 `vk-interop/test/gpu_xfer_4k.py`）、`work/patch_filter_timing.py`、`work/ab_rt_*.txt`。
