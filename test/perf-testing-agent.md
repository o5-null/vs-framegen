# 性能测试与瓶颈分析 — 子代理指南（vfi-bench / perf_ab / Nsight Systems）

适用范围：对 `vs-fg` 帧生成引擎（`vvfg` / `vdlssg` / `vxessfg` / `vfsr4` 等，CPU 与 GPU 路径）
做吞吐测试、新旧版本 A/B 对比、GPU 占用采样，以及用 Nsight Systems（`nsys`）定位 kernel /
memcpy / stream / host API 瓶颈。主代理派发测试类子代理时，必须让子代理先读本文件；
根 `AGENT.md` 只保留入口索引。

## 0. 硬约束（先读）

- **只停本次测试启动的进程（按 PID / 等待退出）**；严禁 `taskkill /im mpv.exe`、`Stop-Process -Name mpv`
  之类全局清理——用户可能正开着 mpv 播放。
- 不自动 `git commit` / `push`；不部署到 `dev\mpv`、`vk-interop\dev\mpv-playkit-resident`、`k7sfunc`，
  除非用户明确要求。改/换测试包内 DLL 前记录原始哈希，测试后必须恢复并复核哈希。
- 回报与文档用中文；程序日志用英文。预计超过 5 分钟的命令不要自行前台阻塞跑。
- 测试前、后各记录一次 GPU 基线：
  `nvidia-smi --query-gpu=utilization.gpu,memory.used,memory.total --format=csv,noheader`。
  后台游戏/浏览器等 GPU 争用会显著拉高帧时间；跨时段 A/B 不能当精确对比。
- **分辨率必须用 `ffprobe` 核对**：`测试数据\media\codec\` 下名字带 `2160p` 的某些片源实际是 3840×1632。
  真 4K 3840×2160 片源可用：
  `E:\code\dlssg-vfi\测试数据\media\src\2160p_vp9_yuv420p_8bit_sdr_797s_src_【星穹铁道】4.7版本此刻将群星付之一笑4K过场.mkv`
  （或 `_scratch\vfg-cpu-4k5x-20261217\nsys2160\clip2160p.mkv` 硬链接）。
- **复用优先**：常规吞吐/对比先走 `bench\vfi.py`（统一框架）；可复用的批量矩阵写进
  `bench\plans\*.json`，不要每次在 `_scratch` 里另写 PowerShell/Python 一次性脚本。确需扩展功能，
  改 `bench\vfi_bench\` 并同步 `bench\VFI_BENCH.md` 与本文件。

## 1. 统一入口：`bench\vfi.py`（常规测试优先）

框架自动选环境：VS 用仓库 `.venv`（R82，`vapoursynth 82`），可用 `VFI_PY_VS` 覆盖；
框架本体标准库 Python 即可。每个子命令输出到 `bench\out\<时间>_<套件>_<tag>\`
（`result.json`、`summary.md`、`logs/`、`raw/`），`analysis compare` 与 `batch` 都按
`result.json` 的用例名匹配指标。

### 1.1 理论吞吐（VS 进程内）

```powershell
# 1080p vvfg CPU/GPU 稳态采样 20s；默认 --steady-seconds 20 走 steady_bench.py（含 100ms 采样）
python bench\vfi.py throughput --mode theory --engines vvfg --paths cpu,gpu --steady-seconds 20 --tag vvfg-baseline

# 0.6.1 发布回测曾用到的参数：multi=5、yuv10、lanes=1、8s 稳态、重复 2 轮
python bench\vfi.py throughput --mode theory --engines vvfg --paths cpu --multi 5 --pix yuv10 `
  --lanes 1 --steady-seconds 8 --repeat 2 --tag vvfg-m5-yuv10

# 短跑 perf_ab（固定帧数，同样带 100ms 采样）：--steady-seconds 0；重复轮次生成 .r1/.r2
python bench\vfi.py throughput --mode theory --engines vvfg --paths cpu --multi 2 --frames 30 `
  --steady-seconds 0 --repeat 3 --tag vvfg-short

# 换旧发布/其它构建插件目录对比
python bench\vfi.py throughput --mode theory --engines vvfg --paths cpu --multi 5 --pix yuv8 `
  --steady-seconds 8 --plugins-dir <旧版 vs-plugins 目录> --tag old-m5
```

- `--plugins-dir`：换 DLL 目录（默认 `vs-fg\bin`）；同参数对新旧目录各跑一次，再
  `analysis --action compare`，或直接用 `batch` 计划一次完成。
- `--repeat N`：短跑与稳态都生效，轮次后缀 `.r1/.r2/...`；A/B 按同名轮次配对。
- `--pix yuv8|yuv10`：稳态模式（`steady_bench.py`）支持 yuv10（内部 ffmpeg 转 `yuv420p10le`）。
- `--env KEY=VALUE`：可重复，注入子进程环境变量（`KEY=` 清除）。常用于 `VFG_MODE=1`
  （medium 复用）、`VVFG_CADENCE=0` / `VVFG_SCENE=0`（关 dev 插件内建检测）、`VVFG_LOG=1`；
  写入结果 `params.env` 与用例 `details.env`。框架必须项（`VVFG_MULTI`、`MPV_BENCH_*`）后写、优先。
- 输出指标：`ms_per_gen_mean/median`、`ms_per_pair`、`out_fps`、`src_fps`、`first_ms`、
  `x_src_24fps`，以及 100ms 采样分析的 `samples_n`、`duration_s`、`total_out_frames`、
  `overall_out_fps`、`warmup_s`、`warmup_frames`、`steady_s`、`steady_frames`、
  `steady_out_fps`、`steady_src_fps`、`settled`；完整采样在 `raw/*_samples.csv`。
- 稳态判定口径：相邻两个 1s 窗输出帧率相对差 ≤8%，且稳态起点后至少 1s / 8 帧；否则 `settled=false`，
  不得把未收敛结果当稳态（消抖可加长 `--steady-seconds` 或先 `VVFG_CADENCE=0` 排查检测干扰）。

### 1.2 mpv 实际吞吐

```powershell
# dev 包（主线 CPU 驻留）：1080p multi=5，lua 100ms 探针 10s（自动跳过开头不稳定段）
python bench\vfi.py throughput --mode mpv --packages dev --mpv-lanes vs --mpv-engines vvfg `
  --res 1080p --mpv-multi 5 --method lua --mpv-seconds 10 --tag dev-m5

# 用环境变量隔离插件内建 scene/cadence 检测开销（注意：不是改代码）
python bench\vfi.py throughput --mode mpv --packages dev --mpv-lanes vs --mpv-engines vvfg `
  --res 1080p --mpv-multi 5 --method lua --mpv-seconds 10 --env VVFG_CADENCE=0 --tag dev-m5-cad0

# 原生 4K 片（不经过 dev 的 d3d11vpp 2x 上采样）：--clip 4k --res original
python bench\vfi.py throughput --mode mpv --packages dev --mpv-lanes vs --mpv-engines vvfg `
  --clip 4k --res original --mpv-multi 5 --method lua --mpv-seconds 10 --tag dev-4k-m5
```

- `--method lua` 是默认，内置 `bench\vfi_bench\mpv_filter_bench.lua`（不再依赖包内 installer 脚本），
  产出 `raw/*_samples.tsv` 与同样的预热/稳态指标；`--method wall` 仅作兼容对照（两进程墙钟差）。
- dev 包 `--res 1080p/2k/4k` 的 `4k` 档由 1080p 源经 `d3d11vpp=scale=2` 放大，**不是原生 4K 解码**；
  要测原生 4K 用 `--clip 4k --res original`。resident 包不做缩放，走同分辨率原生片。
- `VVFG_MULTI` 由框架按 `--mpv-multi` 写入；手跑 mpv 时漏设曾导致倍率映射错误（按 multi=2 解析
  multi=5 的帧数），一律优先用框架命令，不要手敲长 mpv 命令行。
- 若 mpv 实际吞吐明显低于理论值，按顺序排查：`--env VVFG_CADENCE=0`（插件 CUT/重复帧检测）、
  `--env VVFG_SCENE=0`、多输出帧倍率是否真为 multi=5、是否被 VO/CPU 路径瓶颈限制；结论以
  `steady_out_fps` 与 `settled=true` 为准，不要拿包含预热段的 `out_fps` 直接对比。

### 1.3 批量 A/B 计划（`batch`，替代一次性批量脚本）

计划文件在 `bench\plans\*.json`，由 `bench\vfi_bench\batch.py` 执行：每个 run 调独立子进程
`vfi.py throughput ... --out-dir runs/<label>`，最后按 `compare` 配对复用 `analysis.compare_results`
生成 `artifacts/compare.md`。计划支持 `vars`（`${var}` 替换，`--var KEY=VALUE` 覆盖）、
`defaults.args/env`、`runs[{label,args,env,description}]`、`compare[{a,b,label}]`（省略时 2 个 run 自动配对）。

```powershell
# 先用 dry-run 检查解析出的命令与环境变量（不执行）
python bench\vfi.py batch --plan bench\plans\vfg-release-ab.json --dry-run

# 0.6.1 vs 0.6.0 理论回测矩阵：覆盖 yuv8/yuv10 × m2/m5 1080p + 4K m5
python bench\vfi.py batch --plan bench\plans\vfg-release-ab.json `
  --var old=<旧版 vs-plugins 目录> --var new=vs-fg\bin --var repeat=1 --tag vfg-release-ab

# dev mpv：默认 / VVFG_CADENCE=0 / VVFG_CADENCE=0+VVFG_SCENE=0 对照
python bench\vfi.py batch --plan bench\plans\vfg-mpv-dev-cadence.json --var mpv_seconds=10 --tag mpv-cadence

# 快速功能冒烟（短跑 ×2 轮）
python bench\vfi.py batch --plan bench\plans\smoke-ab.json --tag ab-smoke
```

- 内置计划：`bench\plans\vfg-release-ab.json`、`bench\plans\vfg-mpv-dev-cadence.json`、
  `bench\plans\smoke-ab.json`；新版本回测可复制计划改 `vars`/参数，不再写 `_scratch\...\batch1.ps1`。
- `batch` 输出：顶层 `result.json` 有 `run.<label>`（rc/用例统计）与 `compare.<label>`
  （matched/only 统计 + 逐指标 rows），`artifacts/compare.md` 是可直接贴报告的 Δ/Δ% 表；
  子运行目录 `runs/<label>/` 内含各自 `result.json`、`summary.md`、`raw/*_samples.*` 与 `logs/`。
- 任一子运行失败不中断其余行程；`compare` 会标出缺侧，最终退出码非 0。

### 1.4 结果对比（单次运行）

```powershell
python bench\vfi.py analysis --action compare --a <旧结果目录> --b <新结果目录> --tag ab
```

`compare` 按用例名匹配（同名多条加 `#idx`），数值指标输出 `<k>_delta` 与 `<k>_pct`，
`compare.md` 列出仅在 A/B 的用例。新旧 DLL 对比前核对 DLL 的实际路径 + 大小 + SHA-256
（`Get-FileHash`），不要只看目录名。

## 2. `perf_ab.py`（逐对精确统计与哈希回归专用）

- 位置：`E:\code\dlssg-vfi\vk-interop\test\perf_ab.py`；**每个进程只测一个 engine/mode**（会话级单例，
  同进程不能测第二个）。底层被 `bench\vfi.py throughput` 调用，但需要 `--dump` 逐对时间线、
  `--hash 1` 全帧哈希或自定义 4K5x 精确口径时仍可直接调用。
- Python：仓库 `.venv\Scripts\python.exe`（R82；`VFI_PY_VS` 可覆盖）。旧 R74 已删除，
  `C:\msys64\clang64\bin\python.exe` 不再用于本仓库 R82 测试。
- 4K 5x 标准命令（64 源帧、每对 5 输出 = 4 生成、跳过前 10s）：

```powershell
.venv\Scripts\python.exe E:\code\dlssg-vfi\vk-interop\test\perf_ab.py vvfg cpu 64 `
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

## 3. GPU 占用采样

- 统一框架：`python bench\vfi.py analysis --action gpu-sample --interval 100 -- <命令...>`
  （后台线程跑 `nvidia-smi -lms`，输出 `gpu_samples.csv` 与 util/显存/功耗/时钟均值、最大、p95）。
- 也可用既有 `_scratch\vfg-cpu-4k5x-20261217\run_gpu_sampled.py <out.csv> <cmd...>`，或 PowerShell 循环采样：
  `nvidia-smi --query-gpu=utilization.gpu,memory.used,power.draw,clocks.sm --format=csv,noheader,nounits`。
- 报告窗口、样本数、util 的 min/中位/max、显存峰值（并与测试前空载对比）、功耗和频率峰值。
- 显存有效值看**整卡 `memory.used` 增量**（WDDM 下 `--query-compute-apps` 的 used_memory 常为 `[N/A]`，
  单进程显存查询不可信）。4K CPU 主线实测插件约 +2.3–2.4 GB（总峰值约 4.1–4.2 GB，空载约 1.7–1.8 GB）。
- 整进程采样包含模型加载、初始化和退出；`analysis gpu-sample` 不自动跳启动段，要测稳态请让被包裹命令
  自行预热或在报告中说明窗口；不能把整进程中位 util 当稳态利用率。

## 4. nsys 瓶颈分析

- 工具路径：`C:\Program Files\NVIDIA Corporation\Nsight Systems 2025.6.3\target-windows-x64\nsys.exe`。
  本机无 `nvprof`；**不要用 `ncu` 替代整体分析**（逐 kernel replay 改变时序，且流水线/会话状态有风险）。
- 统一框架：`python bench\vfi.py analysis --action nsys -- <命令...>`（固定 `--trace=cuda`）；
  也可直接调 `nsys` 命令：
- Windows 约束：
  - 只加 `--trace=cuda`（可拿 CUDA driver/RT 的 launch、memcpy、event、sync）。CPU sampling / 上下文切换需管理员；
    本机 `--trace=osrt` 被直接拒绝（`Illegal --trace argument 'osrt'`），Vulkan/dx12 追踪通常也需管理员。
  - nsys 不认中文路径：先在纯 ASCII 临时目录做硬链接
    （`New-Item -ItemType HardLink -Path <dst> -Target <src>` 或 `cmd /c mklink /H <dst> <src>`），
    例如 `_scratch\<实验>\nsys2160\clip2160p.mkv`。
  - 采集：`nsys profile --trace=cuda --force-overwrite=true -o <ascii-dir>\<tag>.nsys-rep <python> <perf_ab.py ...>`。
    nsys 插桩会给绝对帧时间加 overhead，**帧时间/帧率结论只引用不挂 nsys 的运行**（`vfi.py throughput` 不带 nsys 的结果）；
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

## 5. 子代理回报格式

- 先一行结论，再列证据。必须写明：宿主（`bench\vfi.py ...` 或 `perf_ab.py` + 命令/计划路径与 `--var`）、
  `Resident`/模式与 `--env` 变量、被测 DLL 路径 + 大小 + 编译时间 + **SHA-256**、片源及 `ffprobe`
  核对后的分辨率与起始秒、运行轮数、100ms 采样口径（`settled`、`warmup_s`、`steady_out_fps`、
  `steady_src_fps`、`samples_n`、`duration_s` 与 `raw/*_samples.*` 路径；`settled=false` 必须明说）、
  稳定对统计（若直接跑 perf_ab：剔除的 pair idx 与原因、`ms_per_frame`、折算输出 fps）、
  哈希对比结果（与哪个文件、是否全同）、GPU 采样（util min/中位/max、显存峰值及空载基线、功耗/频率）、
  测试期间其他 GPU 负载、未验证项与建议下一步。
- A/B 对比直接引用 `batch` 的 `artifacts/compare.md`（或 `analysis compare` 的 `compare.md`）中的
  `Δ` / `Δ%`，并说明 A/B 各自来源目录与 DLL 哈希。
- **版本性能数据必须写入统一台账** `docs\vs-framegen-perf-history.md`：新版本回测/发布回测完成后，
  按该文件「版本总览」与「下次发版更新流程」追加版本行和详情节（测试条件、DLL SHA-256、稳态
  指标、原始结果目录、已知限制）；同步 `vs-fg\docs\release-notes-<版本>.md` 的性能段。
- 测试临时产物放 `_scratch\<任务>\`；结论与实测数字写成 `docs\<主题>-<YYYY-MM-DD>.md`；临时文件不入库。
  复用型脚本/计划必须放进 `bench\vfi_bench\` / `bench\plans\`，并同步 `bench\VFI_BENCH.md` 与本文件。
