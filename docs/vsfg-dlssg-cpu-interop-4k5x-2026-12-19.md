# vdlssg 4K 5×：官方 VS CPU 路径 vs 互操作全驻留 测试（2026-12-19）

## 测试对象与环境

- 请求：测试 `dlssg`，分别验证「官方 VS CPU 路径」与「互操作 GPU 全驻留路径」。
- 引擎 DLL：`vs-fg\bin\vdlssg.dll`（513,536 B，2026-12-17 20:43:46，最新构建，含 GPU 驻留分支），
  以及配套 `dlssg_kernels.cubin`；两份隔离包的 `dlss45` 引擎包均保留。
- 官方 VS CPU 宿主：官方 `dev/mpv` 的隔离副本
  `_scratch/vfg-mpv-vo-20261218/mpv/`（原 `dev/mpv` 未改）
  - `mpv.exe`：`mpv v0.42.0-269-gafd386480`（built Dec 10 2026）
  - 脚本：`portable_config/vs/MEMC_DLSSG_NV.vpy`，`Resident = 0`，`multi=5`（`VDLSSG_MULTI=5`）
  - 播放参数：`--vo=gpu-next --hwdec=auto --window-minimized=yes`（如约定最小化避免抢焦点）
  - `Resident=0` 时走插件 CPU 路径：内建切镜/节奏检测，CPU 上传/回读，DLSS-G 本身仍在 GPU 上执行
- 互操作全驻留宿主：`vk-interop/dev/mpv-playkit-resident` 的隔离副本
  `_scratch/vfg-interop-20261218/mpv-resident/`（原包未改）
  - `mpv.exe`：`mpv v0.41.0-949-g2159ef0fb-dirty`（built Dec 16 2026），libplacebo v7.387.0
  - 脚本：`portable_config/vs/MEMC_DLSSG_NV.vpy`，`Resident = 2`，`multi=5`（`VDLSSG_MULTI=5`）
  - 播放参数：`--vo=gpu-next --gpu-api=vulkan --hwdec=auto --no-border --focus-on=never --geometry=4000:3000`
  - `Resident=2`：`GPUUpLoad → GPU_SCENE → GPU_CADENCE → FRAMEGEN_VPY(resident=2, stack=True)`，
    输出 GPU 零拷贝到 interop Vulkan VO；输入为 nvdec/Vulkan 解码后下载到 CPU 再上传
- 重要环境问题：互操作副本的 DLSSG 模板会传 `color=_SrcColor`，而随包 `k7sfunc`（12-13）与仓库
  `k7sfunc` 都没有 `color` 参数，初始化直接报
  `FRAMEGEN_VPY() got an unexpected keyword argument 'color'`。本次只在**互操作 scratch 副本**
  模板里删除了该行（`_SrcColor` 缺失时为 `None`，属可选通路），未改原包/仓库；
  **原互操作包的 DLSSG 模板当前与其随包 k7sfunc 不匹配，需要同步 k7sfunc 或修模板后才能直接使用**。
- 片源：`_scratch/vfg-mpv-vo-20261218/media/clip2160p_30fps.mkv`
  （3840×2160、30 fps、H.264、yuv420p、10 s）；5× 目标 = 150 输出帧/s，
  输出 1 帧预算 6.667 ms，每对（4 生成 + 1 直通 = 5 帧）预算 33.33 ms。
- 计时口径：`perf_ab` 的 `ms_per_frame` 是生成帧均值；真实输出帧率按
  `pair = 4 × gen_mean + passthru_mean`、`out_fps = 5000 / pair` 折算。
- 背景 GPU：测试期间桌面存在 8–43% 不等的 GPU 占用（Edge/WebView 等），并非干净空载；
  高背景轮次（38%）明显拖低两条路径。测试只结束本次启动的 mpv 进程（按 PID），未动用户的 mpv。

## 1. `perf_ab` 纯滤镜路径（4K 5×，无真实 VO）

命令形态：`perf_ab.py vdlssg <cpu|gpu> 16 vs-fg\bin --w 3840 --h 2160 --clip <片源> --start 1 --multi 5 --scene 0 --duplicate 0 --json ...`
（`cpu` 为官方 CPU 路径；`gpu` 为 `GPUUpLoad → FrameGen(resident=2) → GPUDownload`）。

| 运行 | 生成帧均值 (ms) | 中位 (ms) | p95 (ms) | 直通均值 (ms) | pair (ms) | 折算输出 fps |
|---|---:|---:|---:|---:|---:|---:|
| CPU r1（背景 38%） | 8.671 | 4.026 | 26.55 | 0.112 | 34.80 | 143.7 |
| CPU r2（背景 22→43%） | 6.980 | 4.03 | 20.57 | 0.063 | 27.98 | 178.7 |
| CPU r3（背景 10→9%） | 6.901 | 3.52 | 20.74 | 0.067 | 27.67 | 180.7 |
| GPU r1（背景 38%） | 7.306 | 7.341 | 10.20 | 5.884 | 35.11 | 142.4 |
| GPU r2（背景 43→10%） | 6.133 | 5.92 | 9.70 | 5.041 | 29.57 | 169.1 |
| GPU r3（背景 9→9%） | 6.116 | 6.13 | 9.01 | 5.556 | 30.02 | 166.6 |

- 干净低背景轮次：官方 CPU 路径 **178.7–180.7 fps**，互操作 GPU 路径 **166.6–169.1 fps**，
  CPU 路径约快 **7–8%**；两条路径都能超过 150 fps 目标。
- 高背景（38%）轮次两者都掉到 **142–144 fps**，低于 150 fps，说明 GPU 背景占用对两条路径都有明显影响。
- 形态差异：CPU 路径生成帧中位数仅 3.5–4.0 ms，但长尾很大（p95 20–27 ms，均值被拉到 6.9–8.7 ms）；
  GPU 路径生成帧更平稳（中位 5.9–7.3 ms，p95 9–10 ms），但每帧均值更高，且 `perf_ab` 中
  直通帧还要回读到 CPU（约 5.0–5.9 ms）；真实 `Resident=2` 零拷贝不经过这一步读取。
- 多条运行在结果打印后进程退出时出现 `exit=-1073741819 (0xC0000005)`（CPU r1/r2、GPU r1），
  另几轮 exit=0；结果已完整写出，属 vdlssg 退出/卸载阶段的偶发崩溃（真实 mpv 冒烟/播放也偶发）。

## 2. 真实 mpv 播放（2 s 未定时 + 5 s 实时）

同一 4K30 片源；官方 CPU 最小化窗口，互操作 Vulkan 离屏。表中为 mpv 日志时间（秒）。

| 场景 | 路径 | 初始化/首输出 | `finished playback` | wall | 输出队列/丢帧 | exit |
|---|---|---:|---:|---:|---|---|
| 2 s 未定时 - 带采样 | 官方 CPU | vs initialized 3.705 | 6.902 | 10.9 | `destroying VS filters` 6.696；无 gpu 队列 | 0 |
| 2 s 未定时 - 无采样 | 官方 CPU | vs initialized 3.7 左右 | 6.848 | 11.97 | 0 丢帧 | 0 |
| 2 s 未定时 - 带采样 | 互操作 GPU | output timing 4.275 | 8.424 | 13.9 | gpu 369 帧入队（1 次重排） | 0 |
| 2 s 未定时 - 无采样 | 互操作 GPU | output timing 4.404 | 8.664 | 14.03 | gpu 369 帧入队（0 重排） | 0 |
| 5 s 实时 - 带采样 | 官方 CPU | vs initialized 3.673 | 9.789 | 13.97 | `dropping one` 44 次，未报失步 | 0 |
| 5 s 实时 - 无采样 | 官方 CPU | — | 9.905 | 14.27 | `dropping one` 39 次，未报失步 | 0 |
| 5 s 实时 - 带采样 | 互操作 GPU | output timing 4.256 | 11.467 | 16.84 | gpu 819 帧入队（0 重排、0 丢帧） | 0 |
| 5 s 实时 - 无采样 | 互操作 GPU | output timing 4.346 | 11.565 | 16.11 | gpu 819 帧入队（0 重排、0 丢帧） | 0 |

- 两条路径都能在真实 mpv 中正确加载最新 `vdlssg.dll`、`multi=5`、4K 输出并成功播完（exit=0）。
- **端到端时序上官方 CPU 路径更快**：2 s 未定时 `finished` 早约 1.8 s、5 s 实时早约 1.7 s；
  `wall` 也分别少约 2–3 s。官方 CPU 在 5 s 实时下通过丢帧（39–44 次 `dropping one`）维持实时节奏；
  互操作 GPU 全驻留路径 0 丢帧但整体偏慢，导致 5 s 播放被拉长到约 7 s 左右才结束。
- 互操作 GPU 输出确实是零拷贝到 Vulkan VO：`VO: [gpu-next] 3840x2160 => 3840x2160 vulkan[yuv420p]`，
  `output node residency = 1 (nrGPU=1)`，`gpu: 819 帧入队，0 乱序`。
- 官方 CPU 日志只输出 `d3d11[nv12]`，无互操作 fork 的逐帧 `input:`/`gpu:` 行；`2 s` 活动窗口约
  3.0 s（含预取/排空），实时 5 s 播放由丢帧兜底。
- 互操作 1 s 冒烟和官方 1 s 冒烟都在播放成功后出现 `0xC0000005` 退出崩溃；后续批量运行退出码为 0。

## 3. GPU 占用采样（250 ms `nvidia-smi`，整进程期间）

| 运行 | 开头基线 | 利用率 min/avg/max | 显存峰值 | 功耗峰值 | SM 峰值 | 采样数 |
|---|---|---:|---:|---:|---:|---:|
| 官方 CPU 2 s 未定时（带采样） | 14% / 1965 MiB | 8 / 33 / 100% | 3339 MiB | 171 W | 1920 MHz | 24 |
| 官方 CPU 5 s 实时（带采样） | 28% / 3646 MiB | 8 / 43 / 75% | 4346 MiB | 175 W | 1920 MHz | 32 |
| 互操作 GPU 2 s 未定时（带采样） | 10% / 1951 MiB | 8 / 29 / 64% | 6056 MiB | 145 W | 1920 MHz | 30 |
| 互操作 GPU 5 s 实时（带采样） | 9% / 1934 MiB | 8 / 34 / 63% | 6032 MiB | 144 W | 1920 MHz | 40 |

- 互操作全驻留路径显存峰值约 **6.0 GB**，比官方 CPU 路径（约 3.3–4.3 GB）多约 **1.7–2.7 GB**；
  显存数值含系统其他 GPU 进程。
- 互操作全驻留 GPU 利用率平均 **29–34%**、峰值 **63–64%**，GPU 未饱和；官方 CPU 路径因
  CPU 上传/回读和丢帧节奏呈现更尖的瞬态（峰值 75–100%）。
- 桌面背景在 9–43% 间波动，采样轮次每隔 250 ms 调一次 `nvidia-smi` 也引入额外开销；
  绝对数值应视为带负载参考，但两路在同轮背景下的相对趋势一致。

## 4. 结论

1. 最新 `vdlssg.dll` 的**官方 VS CPU 路径（Resident=0）**与**互操作全驻留路径（Resident=2）**
   在 4K 5× 下都能正常工作：`multi=5`、4K 输出、互操作 Vulkan 零拷贝、0 重排、成功播完。
2. 纯滤镜吞吐（低背景）官方 CPU 路径 178.7–180.7 fps，互操作 GPU 路径 166.6–169.1 fps，
   CPU 路径约快 7–8%；真实 mpv 端到端同样是官方 CPU 路径更快（5 s 实时提前约 1.7 s 结束，
   官方用丢帧维持实时，互操作无丢帧但整体拉长）。
3. 两条路径在高背景（约 38% GPU）下都会掉到 142–144 fps；背景占用是必须剔除的干扰因素，
   建议在干净 GPU 环境复测后再评价绝对性能。
4. 互操作全驻留的 GPU 利用率平均约 29–34%（峰值 64%），显存约 6.0 GB；GPU 没有打满，
   慢更像来自互操作输出/同步、`GPU_SCENE`/`GPU_CADENCE` 检测节点或 mpv 端节奏链路，
   而不是 DLSS-G GPU 算力饱和（DLSS-G 本身在两条路径都跑在 GPU 上）。
5. 发现两个附带问题：
   - 互操作包内 DLSSG 模板的 `color=_SrcColor` 与随包 `k7sfunc` 不匹配，原包直接跑 DLSSG 会
     初始化失败；本次只在 scratch 副本删除该行后完成测试，需要同步更新包内 k7sfunc 或模板。
   - 最新 `vdlssg.dll` 在部分进程退出/卸载阶段出现 `0xC0000005`（perf_ab 多条与两路冒烟各一次），
     播放和数据输出已完成；真实批量 mpv 运行退出码正常，建议后续单独排查该卸载崩溃。

## 5. 复现与产物

隔离副本（原包未改，均换入最新 `vdlssg.dll` + `dlssg_kernels.cubin`）：

- 官方 CPU：`_scratch\vfg-mpv-vo-20261218\mpv\`（模板 `Resident=0`）
- 互操作全驻留：`_scratch\vfg-interop-20261218\mpv-resident\`（模板 `Resident=2`，
  DLSSG 模板已临时删 `color=_SrcColor` 行）

测试目录 `_scratch\dlssg-4k5x-20261219\`：

- runner：`run_mpv.ps1`
- perf_ab：`perf_vdlssg_cpu_r1..r3.json`、`perf_vdlssg_gpu_r1..r3.json` 及对应 `.err`
- 真实 mpv：`official-cpu-untimed-2s.*`、`interop-gpu-untimed-2s.*`、
  `official-cpu-realtime-5s.*`、`interop-gpu-realtime-5s.*` 及 `-nosample` 版本
  （`.mpvlog/.out/.err/.gpu.csv`）
- 冒烟：`smoke-official-cpu.*`、`smoke-interop-gpu2.*`
- 汇总：`batch2.txt`、`batch3.txt`
- 原始包 `dev\mpv`、`vk-interop\dev\mpv-playkit-resident` 均未修改，未提交、未推送
