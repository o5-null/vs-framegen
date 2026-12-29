# vfi-bench — 性能/吞吐/质量/准确度/基准/分析统一框架

`bench/vfi.py` 把仓库里原本散落在 `work/`、`test/suite`、`vk-interop/test` 和 `bench/src`
的测量与基准工具收进同一套命令行和结果格式，后续做性能测试、质量对照和瓶颈分析都从这里进。

- 入口：`python bench\vfi.py <子命令> [选项]`
- 底层优先复用已有脚本，不重写已验证的探针；新写的是统一调度、结果归档、对比与补齐缺失组件。
- 每个子命令把结果写入 `bench/out/<时间>_<套件>_<tag>/`：`result.json`（机器可读）、
  `summary.md`（中文摘要表）、`logs/`（命令行与输出）、`tmp/`、`artifacts/`、`raw/`。
  退出码：`0` = 无 error（可有 warn），`1` = 有 error。
- 运行环境：框架本体是标准库 Python（默认 `C:\software\Python312` 的 `python` 即可）。
  涉及 VapourSynth 的组件自动调用 `.venv\Scripts\python.exe`（R82）；涉及 numpy/cv2 的
  评测自动调用 `E:\code\VFI\.venv\Scripts\python.exe`。可用 `VFI_PY_VS` / `VFI_PY_BENCH` 覆盖。

> 定位边界：`test\suite` 仍是正确性门禁（pytest）；`vfi-bench` 负责性能、吞吐、质量、
> 准确度、基准汇总和运行期分析，不替代 suite。
>
> **版本性能台账**：每个 vs-framegen 发布版本的标准性能数据、DLL 指纹与原始结果目录统一记在
> [`..\docs\vs-framegen-perf-history.md`](../docs/vs-framegen-perf-history.md)；新版本回测后必须追加。

## 组件地图

| 能力 | 子命令 | 底层组件 / 来源 |
|---|---|---|
| 盘点现有工具与环境 | `inventory` | 检查 work/、test/suite、vk-interop/test、bench/src、benchmark 等 25 项 |
| 吞吐 · 理论性能（VS 插件） | `throughput --mode theory` | `vk-interop/test/perf_ab.py`（每对统计、耗时拆解、hash）、`gpu_xfer_4k.py`（原始传输） |
| 吞吐 · mpv 实际性能 | `throughput --mode mpv` | 内置墙钟探针（`--method wall`）与 `installer/mpv_filter_bench.lua`（`--method lua`） |
| 吞吐 · 两者同时 | `throughput --mode both` | 同上，写入同一结果文件 |
| 插帧质量 · 合成真值 | `quality --mode synth` | 新写：平移合成 GT + 线性混合基线，worker 跑 vvfg/vdlssg |
| 插帧质量 · 八引擎基准 | `quality --mode bench8` | 复用 `bench/src/metrics.py` 的数据口径（VMAF/PSNR/SSIM/MAE/锐度） |
| 插帧质量 · 任意序列 | `quality --mode dirs --dist … --ref …` | 同上评测器 |
| 准确度 · 比特/容差比对 | `accuracy --mode rawdiff` | 新写 numpy/array 回退，支持 yuv420p8/yuv420p10le/rgb24 |
| 准确度 · 哈希比对 | `accuracy --mode hash` | 复用 perf_ab `--json` 输出格式 |
| 准确度 · 确定性 | `accuracy --mode determinism` | 同一引擎+路径跑两次 `perf_ab --hash 1` 比对哈希集合 |
| 准确度 · 色彩格式矩阵 | `accuracy --mode format` | `vk-interop/test/perf_fmt.py`（SDR/PQ/HLG/full/DV，帧数与哈希） |
| 八引擎旧基准 | `benchmark` | `bench/src/run_throughput.py`、`run_quality.py`、`metrics.py`、`make_charts.py`、`make_compare.py`、`make_pv_compare.py` |
| 性能分析 · GPU 采样 | `analysis --action gpu-sample -- <cmd>` | `nvidia-smi -lms` 轮询采样（利用率/显存/功耗/时钟/温度） |
| 性能分析 · nsys | `analysis --action nsys -- <cmd>` | `nsys profile --trace=cuda` + `nsys stats`（需安装 nsys） |
| 性能分析 · 线程/帧时间线 | `analysis --action threadwatch -- <cmd>` | `tools/mpv_threadwatch/watch.py`（png/json/html） |
| 结果对比 | `analysis --action compare --a <dir> --b <dir>` | 按用例名匹配指标，输出 Δ 与 Δ% |
| 批量 A/B 对比 | `batch --plan <json>` | `bench/vfi_bench/batch.py` + `bench/plans/*.json`：批量执行 throughput 并自动生成 `compare.md` |

### 吞吐：理论性能 vs mpv 实际性能

两条口径不要混用：

- **理论性能**（`--mode theory`）：直接驱动引擎/插件，不经过播放器。
  - 所有理论路径都按 100ms 采样累计输出帧数（从首帧前开始，覆盖预热+稳态全过程），
    `result.json` 指标追加 `samples_n/duration_s/overall_out_fps/warmup_s/warmup_frames/steady_s/steady_out_fps/steady_src_fps`，
    完整采样落在 `raw/*_samples.csv`。
  - 默认 `--steady-seconds 20`：vvfg 走 `workers/steady_bench.py` 定长采样跑（`--pix yuv8|yuv10`、`--repeat`、
    `--plugins-dir` 可换 DLL 对比）；`--steady-seconds 0` 走 `perf_ab.py` 固定 `--frames` 短跑（同样带 100ms 采样）。
  - `--repeat N` 对短跑与稳态均生效，重复轮次生成 `.r1/.r2/...` 用例名（单轮无后缀）；同参数 A/B 两份结果可按同名用例直接对比。
  - `--env KEY=VALUE` 可重复，注入子进程环境（`KEY=` 清除）；用于 `VFG_MODE=1`、`VVFG_CADENCE=0`、`VVFG_SCENE=0` 等开关，
    覆盖值会记入结果 `params.env` 与用例 `details.env`。框架协议变量（如 `VVFG_MULTI`、`MPV_BENCH_*`）始终以框架写入为准。
  - `--path gpu`（默认）：`perf_ab.py` 测 `core.vvfg.FrameGen` 的插件端到端，含 `eval/up/rb/gpu/wall`
    拆解；指标 `ms_per_gen_mean/median`、`ms_per_pair`、`out_fps`、`src_fps`、`first_ms`、`x_src_24fps`。
  - `--path cpu`：插件 CPU 路径（上传→生成→回读）。
  - `--backend transfer`：`gpu_xfer_4k.py` 的原始下载/上传/模糊测试，附派生
    `upload_only_ms/download_only_ms/blur_only_ms` 与 `upload_gbps`。短跑（几帧）下派生值为负
    是噪声，属正常，分析时看均值并加大 `--transfer-frames`。
  - `--log-split` 会解析插件日志的 `eval/up/rb/gpu/cp/wall ms/帧`（名称含 `log`/`debug` 的 vpy 才输出）。
  - 引擎名：`vdlssg`（或 `dlssg`）、`vvfg`（或 `vfg`）、`vxessfg`（或 `xessfg`）、`vfsr4`（或 `fsr4`）、`vanr`。
- **mpv 实际性能**（`--mode mpv`）：统计播放链路实际产出的帧率，含宿主、脚本、VO/显示链路的开销。
  - `--method lua`（默认）：内置 `bench/vfi_bench/mpv_filter_bench.lua` 每 100ms 采样一次累计输出帧数
    （从播放开始到 `--mpv-seconds` 结束，默认 20s，覆盖预热+稳态），采样 TSV 落 `raw/*_samples.tsv`；
    框架按同一算法给出 `warmup_s/warmup_frames/steady_out_fps/steady_src_fps/overall_out_fps`；
    探针自身仍输出 `out_fps`（稳态起点到结束的均值）。不依赖包内 installer 文件，dev/resident 均可用。
  - `--method wall`：两段 `--frames` 墙钟差消掉启动/模型加载；失败日志（VS Error、滤镜被禁用、
    视频链初始化失败等）直接判 error，不产假数据；窗口过短（<0.05 s）判 error，提示加大 `--meas-frames`。
  - `--packages dev|resident` 自动识别包类型（`mpv.conf` 的 `gpu-api=vulkan` 或 README-resident →
    resident profile；否则 d3d11 profile）。两份包绝不混用：dev 是 CPU 驻留主线，resident 是实验性
    VK 互操作/GPU 驻留。
  - `--lanes vs|playkit`：`vs` 走 `--vf=vapoursynth=<vpy>`（所有包）；`playkit` 走原生 `playkit=`
    滤镜（仅 resident 支持；dev 的 mpv 没有该滤镜会明确报错）。
  - `--mpv-engines` 控制 VPY 模板：vdlssg→`MEMC_DLSSG_NV.vpy`、vvfg→`MEMC_VFG_NV.vpy`、
    vxessfg→`MEMC_XESSFG_NV.vpy`、vfsr4→`MEMC_FSR4.vpy`、vanr→`MEMC_ANR.vpy`。
  - `--res` 支持 `720p/1080p/2k/4k/original`（逗号分隔多档）；dev 的 `4k` 档由 1080p 片经 `d3d11vpp=scale=2`
    上采样（不是原生 4K 解码）；测原生 4K 请 `--clip 4k --res original`。resident 不做 `d3d11vpp` 缩放，
    改用 `测试数据` 中同分辨率原生片；分辨率档位与 `--multi` 会写进用例名。
  - `--env KEY=VALUE` 同理论吞吐，可注入 `VVFG_CADENCE=0`、`VVFG_SCENE=0`、`VFG_MODE=1` 等；可用于隔离插件检测/模式开关
    对 mpv 实际吞吐的影响（框架写入的 `VVFG_MULTI`/`MPV_BENCH_*` 优先）。
  - 指标：`out_fps`、`src_fps`、`ms_per_out`、`ms_per_pair`、`warm_s`、`window_s`；`--vpy-log`
    追加解析插件日志拆解。
  - 安全：mpv 一律 `--geometry=4000:3000 --no-border --focus-on=never` 离屏不抢焦点；
    收尾只终止本次启动的进程，严禁全局 kill mpv。resident 当前 GPU 驻留路径实测约 10 out fps
    （multi=2），属现状性能而非框架问题，日志已确认。

### 质量与准确度

- `quality --mode synth`：默认 1280x720 窗口，以 `测试数据/1080p/0001.png` 平移生成 GT，输出
  `psnr_y_mean/min`、`mae_y_mean`、`exact_ratio_mean`、`blend_psnr_y_mean/mae`（线性混合基线）与
  `psnr_gain_db`，直接看超分辨率/插帧一致性与是否退化。
- `quality --mode bench8`（默认）：从 `测试数据/engines/quality/frames/<engine>` 取 19 帧，与
  `测试数据/1080p` 真值帧比对，输出 `vmaf/psnr_y/ssim/mae/sharpness_vs_gt/frames`，与旧的
  `bench/results/quality.json` 口径一致（`vfg` 复现实测 vmaf≈61.43、psnr≈32.12）。
- `accuracy --mode determinism`：同一引擎两次运行哈希必须完全一致（默认 vvfg+cpu，可 `--engine/--path`）。
- `accuracy --mode format`：一次遍历 6 档（yuv420p8/10 SDR、PQ、HLG、full、DoVi PQ），报告 `frames_ok`
  是否等于 `frames*multi - 2*multi`（perf_fmt 的 n≥2*multi 才记录 hash 的口径）与各档哈希一致性。
- `accuracy --mode rawdiff --a x.yuv --b y.yuv --width W --height H --raw-format yuv420p10le --tolerance 0`：
  给 `samples_over_tol`、`max/mean_abs_diff`、`identical_after_tol`、`psnr_db`、`md5/sha256_equal`。

### 性能分析与对比

```powershell
# GPU 采样包裹任意命令（采样间隔毫秒，命令写在 -- 之后）
python bench\vfi.py analysis --action gpu-sample --interval 100 -- python your_cmd.py
# 时间线（注意最外层用 -- 包围，例如包 mpv 时里面自己的 -- 不会被误收）
python bench\vfi.py analysis --action threadwatch --seconds 10 --warmup 2 --title "vfg-cpu" -- mpv.exe ...
# 两次运行结果对比（目录或 result.json 均可）
python bench\vfi.py analysis --action compare --a bench\out\A --b bench\out\B --tag cmp
```

- 网络/GPU 采样在后台线程读 `nvidia-smi`，结束后输出均值/最大/p95 和 `gpu_samples.csv`。
- `nsys` 未安装时 inventory 会 warn，nsys 分析会明确报 error。
- `compare` 按用例名匹配（同名多条加 `#idx`），数值指标输出 `<k>_delta` 与 `<k>_pct`；不匹配的
  用例在 `compare.md` 的 only A/B 列出。

### 批量 A/B 对比（batch）

`batch` 把一次性批量脚本收进框架：按 JSON 计划依次执行多条 `throughput` 子命令，自动把结果写成
`runs/<label>/result.json`，并按计划里的 `compare` 配对生成 `artifacts/compare.md`（复用
`analysis.compare_results`，Δ/Δ% 表与 `analysis compare` 同口径）。适合发布回归的“旧版 vs 新版 DLL ×
多分辨率/位深/倍率/路径”矩阵，也支持 mpv 实际吞吐和 `--env` 开关组合。

计划 JSON 字段：

| 字段 | 说明 |
|---|---|
| `name` / `suite` | 计划名；子命令（当前用于 `throughput`） |
| `vars` | 变量表，`${name}` 可在 args/env 中替换；内置 `root`=仓库根、`plan_dir`=计划目录；命令行 `--var name=value` 覆盖 |
| `defaults.args` / `defaults.env` | 所有 run 共享的 throughput 参数（数组）与环境变量对象 |
| `runs[]` | `{label, args, env?, description?}`；每个 run 一个独立子进程，输出到 `runs/<label>/` |
| `compare[]` | `{a, b, label?}`（或 `[a, b]`）；省略时恰好 2 个 run 自动配对；a/b 为 run label |

```powershell
# 只解析/打印命令与环境变量，不执行（改计划或换旧 DLL 目录后先验证）
python bench\vfi.py batch --plan bench\plans\vfg-release-ab.json --dry-run

# 0.6.0 旧插件目录 vs vs-fg\bin 新版：理论 CPU 多行矩阵，自动生成 compare.md
python bench\vfi.py batch --plan bench\plans\vfg-release-ab.json `
  --var old=<旧版 vs-plugins 目录> --var new=vs-fg\bin --var repeat=1 --tag vfg-release-ab

# mpv dev 包：默认 / 关闭 cadence / 关闭 cadence+scene 对比
python bench\vfi.py batch --plan bench\plans\vfg-mpv-dev-cadence.json --var mpv_seconds=10 --tag mpv-cadence

# 快速冒烟（短跑 ×2 轮）
python bench\vfi.py batch --plan bench\plans\smoke-ab.json --tag ab-smoke
```

- 内置计划：`bench\plans\vfg-release-ab.json`（理论 CPU yuv8/yuv10 × m2/m5 + 4K m5 新旧对比）、
  `bench\plans\vfg-mpv-dev-cadence.json`（dev mpv lua 检测开关对照）、`bench\plans\smoke-ab.json`。
- `batch` 顶层结果 `result.json` 含 `run.<label>`（rc/耗时/用例统计）与 `compare.<label>`（matched/only 统计 + 逐指标 rows）；
  任一行程失败会继续执行其余行程并在 `compare` 里标明缺侧，退出码为 1。
- 子行程与 `throughput` 的 `--env`/`--repeat`/`--plugins-dir`/`--var` 组合即可覆盖 0.6.1 发布回测用到的所有命令；
  下次只需新建或覆盖 `bench\plans\*.json`，不要再在 `_scratch` 里写一次性批量脚本。

### 旧八引擎基准（benchmark）

`benchmark --what status`（默认）只读现成 `bench/results/*.json` 汇总（不重跑，秒级）；
`--what throughput|quality|metrics|charts|compare|pv_compare|all` 调 `bench/src/` 旧脚本，
产物在 `bench/results/` 与 `bench/results/charts|compare/`（大帧序列在 `测试数据/engines/quality/frames`）。
旧脚本的完整说明仍见 `bench/README.md` 与 `bench/docs/method.md`。

## 预热与冷启动口径（性能对比必读）

性能对比只认热稳态，不同组件预热方式不同，跨结果比较前先核对口径：

| 组件 | 预热/采样方式 | 备注 |
|---|---|---|
| `throughput --mode theory --steady-seconds N`（默认 N=20） | vvfg 走 `steady_bench.py`：首帧前启动 100ms 采样线程，跑满 N 秒（含预热的首帧/模型加载）；框架用两相邻 1s 窗差值≤8% 判稳态起点并统计预热/稳态 | `--steady-seconds 0` 改用 `perf_ab.py` 固定帧数短跑（同样带 100ms 采样） |
| `throughput --mode theory`（`perf_ab.py` 短跑） | 首帧前启动 100ms 采样线程覆盖首帧/2 对预热/测量全过程；perf_ab 自身仍以 `n>=2*multi` 的帧均值报 `out_fps` | 短跑窗口可能不足以判定稳态，`settled=false` |
| `throughput --backend transfer`（`gpu_xfer_4k.py`） | 先 `get_frame(0)`，再 `warm=2`（i=1 一帧）预热，从 i=2 计时 | 纯传输/模糊无模型延迟，预热很轻 |
| `throughput --mode mpv --method lua`（默认） | 探针从 playback 开始每 100ms 记录累计输出帧数直到 `--mpv-seconds`（默认 20s）；写完整 TSV 采样，同时给出预热段与稳态段（1s 窗收敛口径同下） | 自适应稳定窗口：≥1s、连续两个 1s 窗口帧率差≤8%、最长等 12s；`warm-timeout` 会标注 |
| `throughput --mode mpv --method wall` | 先跑 `--frames warm_frames` 的进程，再跑 `--frames warm_frames+meas_frames`，两进程墙钟差为测量耗时 | 仅保留作兼容，不产出 100ms 采样；需要采样用 lua |
| `accuracy --mode format`（`perf_fmt.py`） | 跳过前 `2*multi` 帧哈希；`frames_ok` 按该口径 | 只验格式正确性与哈希，不看吞吐 |
| `quality` / `accuracy --mode determinism` | 每进程会加载模型但不看冷启动耗时；`determinism` 的 ms 来自已预热的 `perf_ab` | 质量指标与预热无关 |
| `analysis --action gpu-sample` | **不自动跳过启动段**，采样被包裹命令全程 | 要测稳态请让被包裹命令自行预热 |
| `analysis --action threadwatch` | `--warmup` 默认 2 s | 轨迹只看预热后区间 |

## 常用示例

```powershell
# 0) 先看工具与依赖盘点（25 项，nsys 缺失只 warn）
python bench\vfi.py inventory

# 1) 理论吞吐：vvfg CPU/GPU 路径，各采样 20s（含预热+稳态，落 100ms samples CSV）
python bench\vfi.py throughput --mode theory --engines vvfg --paths cpu,gpu --steady-seconds 20 --tag vvfg-baseline

# 2) mpv 实际吞吐：dev 包 vs 通道，1080p，multi=2，lua 100ms 采样 20s
python bench\vfi.py throughput --mode mpv --packages dev --mpv-lanes vs --mpv-engines vvfg --res 1080p --mpv-seconds 20 --tag dev-vvfg

# 3) 一次跑理论 + mpv（同一 result，便于后续对比）
python bench\vfi.py throughput --mode both --engines vvfg --paths gpu --mpv-lanes vs --mpv-engines vvfg --tag combo

# 4) 质量：合成真值与八引擎数据
python bench\vfi.py quality --mode synth --engines vvfg --frames 6 --tag synth
python bench\vfi.py quality --mode bench8 --engines vfg --tag bench8

# 5) 准确度：确定性 + 格式矩阵
python bench\vfi.py accuracy --mode determinism --engine vvfg --path cpu --tag det
python bench\vfi.py accuracy --mode format --engines vdlssg --frames 4 --multi 2 --tag fmt

# 6) 结果对比
python bench\vfi.py analysis --action compare --a <旧结果目录> --b <新结果目录> --tag ab

# 7) 批量 A/B 计划（先 dry-run 看命令，再执行）
python bench\vfi.py batch --plan bench\plans\vfg-release-ab.json --dry-run
python bench\vfi.py batch --plan bench\plans\vfg-release-ab.json --var old=<旧插件目录> --tag vfg-ab
```

## 结果格式与对比约定

- 每个 case：`name`（不含 tag，便于跨运行匹配）、`status`（ok/warn/error）、`metrics`（数值字典）、
  `details`、`error`、`log`、`artifacts`、`extra`。`result.json` 顶层含 `schema=vfi-bench/1`、
  `suite`、`tag`、`params`、`host`（平台/CPU/GPU/git commit）、`cases`、`notes`、`duration_s`。
- 同一运行内同名多实例自动追加 `#2` 后缀；`compare` 按同名同序配对。
- tag 只影响输出目录名，不进入 case 名，因此不同 tag 的结果可直接对比。
- `bench/out/` 已 gitignore，结果按需保留或清理。

## 依赖与环境变量

| 项 | 默认 | 覆盖 |
|---|---|---|
| 框架 Python | PATH 中 `python`（3.12，带 numpy 2.2.5；框架核心只用标准库） | — |
| VS 环境 Python | `<repo>\.venv\Scripts\python.exe`（R82，vapoursynth 82） | `VFI_PY_VS` |
| 评测 Python | `E:\code\VFI\.venv\Scripts\python.exe`（numpy/opencv/matplotlib） | `VFI_PY_BENCH` |
| ffmpeg（含 libvmaf） | `C:\software\ffmpeg-2024-08-04-git-eb3cc508d8-full_build\bin\ffmpeg.EXE` | `VFI_FFMPEG` |
| 插件目录 | `<repo>\vs-fg\bin` | `VFI_PLUGINS_DIR` |
| 输出目录 | `<repo>\bench\out` | `VFI_OUT_DIR` |
| Nsight Systems | 自动搜索 PATH | `VFI_NSYS` |
| 测试数据 | `测试数据/`（1080p 源帧、`engines/quality/frames/<engine>`、阿哈角色PV、`test.mp4` 等） | `VFI_TEST_DATA` / `VFI_CLIPS_DIR` 等见 `config.py` |

插件必须显式 `LoadPlugin`（worker 会清掉 `VAPOURSYNTH_EXTRA_PLUGIN_PATH` 与 `VDLSSG_ALLOW_AUTOLOAD`，
避免 autoload 把代理 hook 打进错误模块）。

## 目录结构

```
bench/
├─ vfi.py                 统一入口（python bench\vfi.py ...）
├─ vfi_bench/
│  ├─ cli.py              子命令解析与 dispatch
│  ├─ config.py           路径/样片/环境探测与覆盖
│  ├─ result.py           Run 结果目录、result.json、summary.md
│  ├─ proc.py             子进程封装（日志、超时、环境清理）
│  ├─ inventory.py        工具与依赖盘点
│  ├─ throughput_theory.py  理论吞吐（perf_ab / gpu_xfer_4k）
│  ├─ throughput_mpv.py   mpv 实际吞吐（wall / lua 探针）
│  ├─ quality.py          质量（synth / bench8 / dirs）
│  ├─ accuracy.py         准确度（rawdiff / hash / determinism / format）
│  ├─ analysis.py         分析（gpu-sample / nsys / threadwatch / compare）
│  ├─ batch.py            批量计划执行（runs + compare.md）
│  ├─ benchmark.py        旧八引擎基准封装与汇总
│  └─ workers/            独立进程 worker：vs_engine_run.py（引擎出帧）、image_eval.py（指标评测）
├─ plans/                 批量计划 JSON（vfg-release-ab / vfg-mpv-dev-cadence / smoke-ab）
├─ src/                   旧八引擎基准脚本（仍可直接用）
├─ results/               旧基准结果快照
├─ docs/method.md         旧基准测量口径（见 README）
└─ out/                   本框架运行结果（gitignore）
```

## 扩展约定

新增组件时：在 `vfi_bench/` 新建模块，导出 `execute(args, run_obj)`；在 `cli.py` 注册子命令并统一
`--tag/--out-dir`；在 `inventory.py` 登记来源与状态检查；依赖非框架 Python 的代码放进 `workers/`
以子进程隔离；结果只通过 `run_obj.add_case(..., metrics=..., details=..., artifacts=...)` 落盘，
保证 `compare` 与 `summary.md` 自动可用。
