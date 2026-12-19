# 性能测试与瓶颈分析 — 子代理指南（perf_ab / Nsight Systems）

适用范围：对 `vs-fg` 帧生成引擎（`vvfg` / `vdlssg` / `vxessfg` / `vfsr4` 等，CPU 与 GPU 路径）做吞吐测试、
GPU 占用采样、以及用 Nsight Systems（`nsys`）定位 kernel / memcpy / stream / host API 瓶颈。
主代理派发测试类子代理时，必须让子代理先读本文件；根 `AGENT.md` 只保留入口索引。

## 0. 硬约束（先读）

- **只停本次测试启动的进程（按 PID / 等待退出）**；严禁 `taskkill /im mpv.exe`、`Stop-Process -Name mpv`
  之类全局清理——用户可能正开着 mpv 播放。
- 不自动 `git commit` / `push`；不部署到 `dev\mpv`、`vk-interop\dev\mpv-playkit-resident`、`k7sfunc`，
  除非用户明确要求。
- 回报与文档用中文；程序日志用英文。预计超过 5 分钟的命令不要自行前台阻塞跑。
- 测试前、后各记录一次 GPU 基线：
  `nvidia-smi --query-gpu=utilization.gpu,memory.used,memory.total --format=csv,noheader`。
  后台游戏/浏览器等 GPU 争用会显著拉高帧时间；跨时段 A/B 不能当精确对比。
- **分辨率必须用 `ffprobe` 核对**：`测试数据\media\codec\` 下名字带 `2160p` 的某些片源实际是 3840×1632。
  真 4K 3840×2160 片源可用：
  `E:\code\dlssg-vfi\测试数据\media\src\2160p_vp9_yuv420p_8bit_sdr_797s_src_【星穹铁道】4.7版本此刻将群星付之一笑4K过场.mkv`
  （或 `_scratch\vfg-cpu-4k5x-20261217\nsys2160\clip2160p.mkv` 硬链接）。

## 1. 端到端吞吐：`perf_ab.py`

- 位置：`E:\code\dlssg-vfi\vk-interop\test\perf_ab.py`；**每个进程只测一个 engine/mode**（会话级单例，
  同进程不能测第二个）。
- Python：R82 用 `C:\msys64\clang64\bin\python.exe`；R74 用仓库 `.venv\Scripts\python.exe`（按 DLL 的 VS API 选）。
- 4K 5x 标准命令（64 源帧、每对 5 输出 = 4 生成、跳过前 10s）：

```powershell
C:\msys64\clang64\bin\python.exe E:\code\dlssg-vfi\vk-interop\test\perf_ab.py vvfg cpu 64 `
  E:\code\dlssg-vfi\vs-fg\bin --w 3840 --h 2160 `
  --clip E:\code\dlssg-vfi\_scratch\vfg-cpu-4k5x-20261217\nsys2160\clip2160p.mkv `
  --start 10 --multi 5 --hash 1 --tag <label> `
  --json <out.json> --dump <out-dump.json>
```

- 结果字段：`ms_per_frame` = 所有生成帧（`frames*(multi-1)` 个，含切镜/尾对）平均；`ms_per_generated` 中位；
  `first_ms` 首帧；`stats` 为生成帧分布。`--dump` 的 `generated` 是逐生成帧耗时，`passthru` 是每对首帧耗时。
- **按对统计**（`m = multi`）：
  `pair[i] = passthru[i] + sum(generated[i*(m-1) : (i+1)*(m-1)])`。
  找并剔除异常快对（切镜对、片尾 hold 对；本 4K 片 64f×5x 固定为 62 对中的 **idx 41 与 idx 61**，
  但换了片源/起点必须重新识别），再报稳定对均值、中位、折算输出 fps = `1000 / mean_pair * multi`。
  5x 预算：33.33 ms/对 ↔ **150 fps**；不要只报 `ms_per_frame` 下结论。
- 哈希：`--hash 1` 产出 310 个 SHA-256（62 对×5 帧，不含 2 个 warmup 对）。
  必须和同片源同参数的上一个版本 JSON 的 `hashes` 数组逐项比对，全同才可宣称输出逐位未变。
- 至少跑 2–3 轮报告范围/中位，避免单轮偶然值；每轮开始前记 GPU 负载。`perf_ab.py` 末尾
  `os._exit(0)`，是脚本设计，不代表崩溃。

## 2. GPU 占用采样

- 用现有 `_scratch\vfg-cpu-4k5x-20261217\run_gpu_sampled.py <out.csv> <cmd...>`，或 PowerShell 循环采样：
  `nvidia-smi --query-gpu=utilization.gpu,memory.used,power.draw,clocks.sm --format=csv,noheader,nounits`。
- 报告窗口、样本数、util 的 min/中位/max、显存峰值（并与测试前空载对比）、功耗和频率峰值。
- 显存有效值看**整卡 `memory.used` 增量**（WDDM 下 `--query-compute-apps` 的 used_memory 常为 `[N/A]`，
  单进程显存查询不可信）。4K CPU 主线实测插件约 +2.3–2.4 GB（总峰值约 4.1–4.2 GB，空载约 1.7–1.8 GB）。
- 整进程采样包含模型加载、初始化和退出；不能把整进程的中位 util 当稳态利用率，报告要说明窗口。

## 3. nsys 瓶颈分析

- 工具路径：`C:\Program Files\NVIDIA Corporation\Nsight Systems 2025.6.3\target-windows-x64\nsys.exe`。
  本机无 `nvprof`；**不要用 `ncu` 替代整体分析**（逐 kernel replay 改变时序，且流水线/会话状态有风险）。
- Windows 约束：
  - 只加 `--trace=cuda`（可拿 CUDA driver/RT 的 launch、memcpy、event、sync）。CPU sampling / 上下文切换需管理员；
    本机 `--trace=osrt` 被直接拒绝（`Illegal --trace argument 'osrt'`），Vulkan/dx12 追踪通常也需管理员。
  - nsys 不认中文路径：先在纯 ASCII 临时目录做硬链接
    （`New-Item -ItemType HardLink -Path <dst> -Target <src>` 或 `cmd /c mklink /H <dst> <src>`），
    例如 `_scratch\<实验>\nsys2160\clip2160p.mkv`。
  - 采集：`nsys profile --trace=cuda --force-overwrite=true -o <ascii-dir>\<tag>.nsys-rep <python> <perf_ab.py ...>`。
    nsys 插桩会给绝对帧时间加 overhead，**帧时间/帧率结论只引用不挂 nsys 的 `perf_ab`**；
    nsys 用来看相对结构、kernel/memcpy 时长分布、stream 时序和空闲间隙。
  - 结束只处理本次启动的 PID，不碰用户的 mpv。
- 汇总与导出：
  - `nsys stats -r cuda_gpu_kern_sum,cuda_gpu_mem_time_sum,cuda_gpu_mem_size_sum,cuda_api_sum <rep>`
  - `nsys export --type sqlite --force-overwrite=true -o <rep>.sqlite <rep>`，再用 Python `sqlite3` 查：
    `CUPTI_ACTIVITY_KIND_KERNEL`（join `StringIds` 取 kernel 名）、`CUPTI_ACTIVITY_KIND_MEMCPY`
    （kind 区分 DtoH/HtoD/DtoA/AtoD 等）、`CUPTI_ACTIVITY_KIND_RUNTIME`（host API）；时间列为 ns。
- 读数据的顺序（按每次推理或每对归一）：
  1. kernel 总调用数、总时长、每推理 kernel 数、前几名 kernel 占比；同时看 avg 与 median/p95：
     少数 >500 µs 的超慢调用通常是外部 GPU 争用/后台任务，不要当成设计瓶颈。
  2. memcpy 按 kind 分组：调用数、总时长、平均耗时、payload 字节（3840×2160 RGBA = 33,177,600 B = 33.18 MB）。
     例：4K5x 每对约 DtoH 4×1.4 ms、HtoD 约 1×1.3 ms、DtoA/AtoD 各 4×~0.1 ms。
  3. GPU stream busy：各活动区间并集 / GPU 墙钟跨度；看 compute 与 memcpy 是否在同一 stream 串行
     （旧 vvfg CPU 路径全在 stream 13，busy 约 63%），以及 pair 间是否有明显 GPU idle 间隙。
  4. host API：`cuEventSynchronize` 的次数/总时长/avg/max（每对多次同步会切碎流水线）、`cuLaunchKernel`、
     `cuMemcpy*Async`、`cuEventRecord`；把 host 同步与 GPU idle 对齐看。
  5. 与同片源不挂 nsys 的 `perf_ab --dump` 逐对时间线交叉验证；剔除切镜/尾对，排除前 2 个 warmup 对后统计
     （64f×multi5 = 62 对，稳定 60 对）。
- 既有参考与结论：
  - `docs\vsfg-cpu-4k5x-nsys-bottleneck-2026-12-17.md`（nsys 实测方法与瓶颈）
  - `docs\vsfg-cpu-readback-options-2026-12-17.md`（独立 copy stream 重叠回读）
  - `docs\vsfg-cpu-unpack-fused-2026-12-18.md`（融合 AVX2 unpack + 常驻线程池与 4K5x 复测）
  - 4K5x 参考成绩（2026-12-18，新融合+线程池，GPU 后台 25–39%）：稳定 60 对 24.86–26.46 ms/对
    （188.9–201.2 fps），310 哈希与旧版相同；旧 A 前干净基线 30.52 ms/对（163.8 fps）。
    这些只是回归参考，新问题要重新采集，不要拿旧数字充当当前成绩。

## 4. 子代理回报格式

- 先一行结论，再列证据。必须写明：宿主（python + `perf_ab.py`）、`Resident`、脚本/命令、被测 DLL 路径 +
  大小 + 编译时间、片源及 `ffprobe` 核对后的分辨率、运行轮数、稳定对统计（含剔除的 pair idx 与原因）、
  `ms_per_frame`、折算输出 fps、哈希对比结果（与哪个文件、是否全同）、GPU 采样（util min/中位/max、
  显存峰值及空载基线、功耗/频率）、测试期间其他 GPU 负载、未验证项与建议下一步。
- 测试临时产物放 `_scratch\<任务>\`；结论与实测数字写成 `docs\<主题>-<YYYY-MM-DD>.md`；临时文件不入库。
