# vvfg 互操作 / GPU 驻留分支 4K 5× 测试（2026-12-18）

## 测试对象与环境

- 测试请求：在互操作分支上验证 `vvfg` GPU 驻留路径（4K 30fps 片源，5× 输出 = 150 fps）。
- 宿主：`vk-interop/dev/mpv-playkit-resident` 隔离副本
  `_scratch/vfg-interop-20261218/mpv-resident/`，未改动原包
  `vk-interop/dev/mpv-playkit-resident`。
  - `mpv.exe`: `mpv v0.41.0-949-g2159ef0fb-dirty`（built Dec 16 2026），libplacebo v7.387.0，
    FFmpeg N-126537-g022320ebd3（interop 宿主）。
  - 隔离副本 `vs-plugins/` 使用最新 `vs-fg/bin/{vvfg.dll, vsgpu_kernels.cubin, vsgpucopy.dll}`：
    - `vvfg.dll` 315,392 B，2026-12-18 00:02:17 构建（含 GPU 驻留分支）
    - `vsgpucopy.dll` 111,104 B；`vsgpu_kernels.cubin` 41,248 B
- 模板脚本：
  - GPU 驻留：`portable_config/vs/MEMC_VFG_NV.vpy`，`Resident = 2`，`Multi = 2`（本次通过
    `VVFG_MULTI=5` 覆盖为 5），`Scene = 0.12`、`Dup = 0.005`；链为
    `color_carrier → GPUUpLoad → GPU_SCENE → GPU_CADENCE → FRAMEGEN_VPY(resident=2, stack=True)`。
  - CPU 对照：隔离副本内复制模板为 `MEMC_VFG_CPU0.vpy`，仅把 `Resident = 2` 改为
    `Resident = 0`（其余参数与 GPU 模板一致）。
- 片源：`_scratch/vfg-mpv-vo-20261218/media/clip2160p_30fps.mkv`
  （3840×2160、30 fps、H.264、yuv420p、10 s），5× 为目标 150 输出帧/s，
  每对 4 个生成帧 + 1 个直通帧；输出 1 帧预算 6.667 ms，每对（5 帧）预算 33.33 ms。
- 5× 计时口径：`perf_ab` 的 `ms_per_frame` 为生成帧平均耗时；真实输出帧率按
  `pair_ms = 4 × gen_mean + passthru_mean`、`output_fps = 5000 / pair_ms` 计算。
- 背景状态：测试期间桌面存在 GPU 占用（Edge/WebView 等），GPU 基线利用率约 21–35%、
  内存基线约 2.7–3.5 GB，**不是干净空载环境**；绝对数值偏悲观，但同背景下 GPU/CPU 对比仍有意义。
- 测试期间没有全局终止任何 mpv/ffmpeg 进程；只终止本次启动的测试进程（按 PID）。

## 1. perf_ab 纯滤镜路径（4K 5×，无真实 VO）

命令形态（`vk-interop/test/perf_ab.py`，engine=`vvfg`，mode=`gpu`，`--scene 0 --duplicate 0`）：

```powershell
C:\msys64\clang64\bin\python.exe E:\code\dlssg-vfi\vk-interop\test\perf_ab.py vvfg gpu 16 `
  vs-fg\bin --w 3840 --h 2160 --clip <4K30 clip> --start 10 --multi 5 --scene 0 --duplicate 0 --json out.json
```

`gpu` 模式即 `GPUUpLoad(src) → FrameGen(resident=2, multi=5) → GPUDownload(node)`；
CPU 对照为 `mode=cpu` 加载同一个 `vvfg.dll`。

| 运行 | 生成帧均值 (ms) | 中位数 (ms) | p95 (ms) | 直通均值 (ms) | pair (ms) | 折算输出 fps |
|---|---:|---:|---:|---:|---:|---:|
| GPU r1（当前 bin） | 7.667 | 7.63 | 10.08 | 4.963 | 35.63 | 140.3 |
| GPU r2（当前 bin） | 7.685 | 7.67 | 10.46 | 4.784 | 35.52 | 140.7 |
| GPU r3（当前 bin） | 8.492 | 8.56 | 11.90 | 5.131 | 39.10 | 127.9 |
| GPU 旧包 DLL（285,696 B） | 8.102 / 7.425 | 8.27 / 7.57 | 11.72 / 9.74 | 5.423 / 4.974 | 37.83 / 34.67 | 132.2 / 144.2 |
| CPU（当前 bin） | 6.789 | 4.31 | 17.06 | 0.086 | 27.24 | 183.5 |

- 当前 bin GPU 路径; 128–141 fps，低于 150 fps 目标约 6–15%；CPU 路径 183.5 fps，
  反而高约 22–43%（同背景、同源、同 `perf_ab` 口径；CPU 路径生成帧中位数 4.3 ms 但有
  17 ms 的长尾，GPU 生成帧更均匀、均值更高）。
- 旧包 DLL 也在 132–144 fps，说明当前性能差距不是本轮 CPU 侧改动引入的；
  背景 GPU 占用（峰值采样到 40%）会明显拉低 GPU 路径，但不能排除驻留路径自身开销。
- r3 采样（采样点很少）：GPU util 14/22/40%（min/avg/max），显存峰值 4,579 MiB，
  功耗峰值 150.4 W，SM 时钟峰值 1905 MHz —— GPU 未饱和。

## 2. 真实 mpv + Vulkan VO（隔离副本，`--vo=gpu-next --gpu-api=vulkan`）

公共参数：`--start=1`、`--length=N`、`--ao=null`、`--no-border`、`--focus-on=never`、
`--geometry=4000:3000`、`--msg-level=all=info`、`--idle=no --keep-open=no`、
`--vf=vapoursynth:file=~~/vs/<模板>.vpy`；`VVFG_MULTI=5`。Vulkan VO 不使用
`--window-minimized=yes`（该组合不可用）。mpv.conf 自带 `video-sync=display-resample`、
`framedrop=decoder+vo`，display-fps=180。

### 2.1 干净未定时（无 `VVFG_LOG` / 无采样）2 s 内容

| 模板 | Resident | wall (s) | 输入 300 请求区间 (s) | 完成播放 (s) | 输出队列 |
|---|---:|---:|---|---:|---|
| `MEMC_VFG_NV.vpy`（GPU 模板） | 2 | 8.06 | 1.094 → 4.414（3.32） | 7.549 | gpu: 365 帧入队，0 乱序 |
| `MEMC_VFG_CPU0.vpy`（CPU 对照） | 0 | 6.78 | 0.983 → 2.449（1.47） | 6.310 | 无 gpu 队列，residency=0 |

- 两条路径都启用了 `hwdec=auto`（Vulkan 解码后下载到 CPU；GPU 模板再由链头
  `GPUUpLoad` 上传，输入不是零拷贝）。
- GPU 模板真实输出至 Vulkan VO 成功：`VO: [gpu-next] 3840x2160 => 3840x2160 vulkan[yuv420p]`，
  `gpu-resident` 帧日志正常，0 重排，无崩溃。
- 同条件下 GPU 模板（带 `GPU_SCENE`+`GPU_CADENCE`）比 CPU 对照更慢：源输入生产阶段
  约 3.32 s vs 1.47 s（约 90 vs 204 input/s），整进程 wall 多约 1.3 s。
- 两者都未达到 150 输出 fps 的节奏（2 s 内容 300 输出帧）；缩窗到 640×360 的 base 测试
  也只从 8.06 s 变为约 9.6 s（带日志，不能直接比），并非单纯 4K VO 渲染尺寸问题。

### 2.2 真实 5 s 实时播放（`Resident=2`，Vulkan VO，250 ms 采样）

- 结果：exit=0，但日志 `finished playback` 在 14.496 s（5 s 内容被拖长约 2.9×），
  stdout 出现 `Audio/Video desynchronisation detected!`；`gpu: 819 帧入队，0 乱序`；
  `dropping one` 计数 0（无跑满丢帧，而是整体变慢/失步）。

| GPU 指标 | 基线 | 运行中 |
|---|---:|---:|
| 利用率 | 21% | min 13% / avg 38% / max 53% |
| 显存占用 | 3,548 MiB | 峰值 9,179 MiB |
| 功耗 | 64.7 W | 峰值 161 W |
| SM 时钟 | 1125 MHz | 峰值 1920 MHz |

- 5 s 实时播放的实际有效输出约 50–70 fps，远低于 150 fps；GPU 平均仅 38%、峰值 53%，
  说明瓶颈不在 GPU 算力饱和，更可能在互操作零拷贝输出/同步、`GPU_SCENE`/`GPU_CADENCE`
  检测节点或 mpv 的 display-resample 呈现链路上。

### 2.3 其他观察

- `--vo=null` 不能用于本互操作包验证 GPU 驻留：日志
  `GPU output node but no zero-copy path available; falling back to CPU frames.`，
  随后退出码 `0xC0000005`。
- 直接写 `MEMC_VFG_NODETECT.vpy` 裸调 `FrameGen(resident=2, scene_threshold=0, ...)`
  （绕过 `k7f.FRAMEGEN_VPY`）会加载插件但不出帧、40 s 超时，属于测试脚本封装缺口，
  不是有效性能数据。
- 只设置环境变量 `VVFG_RESIDENT=0` 不会让 GPU 模板退回 CPU 路径：模板 L54/L56/L58/L67
  判断的是脚本内字面量 `Resident`，必须改模板本身；本次 CPU 对照使用独立副本
  `MEMC_VFG_CPU0.vpy`。
- `Scene=0` / `Dup=0` 在 `k7sfunc` 的 resident 链中会被删除阈值参数（`mod_vpy.py:2242-2244`），
  因此 `perf_ab` 的 `--scene 0 --duplicate 0` 只适用于直接调用插件的场景，不能直接套回模板；
  完整模板测试用默认 `0.12/0.005`，由 `GPU_SCENE`/`GPU_CADENCE` 提供外部属性，未触发旧版
  host 指针崩溃。
- 原始包目录未改动；本轮测试只写 `_scratch/vfg-interop-20261218/` 与本文件，未改仓库源码，
  未提交、未推送。

## 结论

1. 最新 `vvfg.dll` 在互操作 GPU 驻留路径（`Resident=2`）下功能可用：4K H.264 输入经
   GPU 驻留滤镜链零拷贝输出到 Vulkan `gpu-next`，0 重排、无崩溃，退出码 0。
2. 性能未达到 4K 5×（150 fps）：纯滤镜 `perf_ab` GPU 路径 128–141 fps，真实 mpv 5 s
   实时播放被拖到 14.5 s 并出现 A/V 失步；CPU 对照路径在同样 4K 5× 下 183.5 fps（纯滤镜）
   和 wall 6.78 s（2 s 未定时），反而更快。
3. GPU 利用率最高 53%（平均 38%），显存峰值约 9.2 GB，功耗峰值 161 W —— GPU 没有打满，
   不是生成算力上限；需要进一步拆分 `GPU_SCENE`/`GPU_CADENCE`、零拷贝输出与
   display-resample 呈现各段成本，并在干净背景（无 Edge/WebView 占用）下复测。
4. 测试环境有明显背景 GPU 占用（21–35%），以上绝对数值偏悲观；建议干净环境复测后再
   决定是否修改互操作输出/检测路径。

## 复现要点

```powershell
# 隔离副本已存在；重跑纯滤镜（GPU 路径）
C:\msys64\clang64\bin\python.exe E:\code\dlssg-vfi\vk-interop\test\perf_ab.py vvfg gpu 16 `
  E:\code\dlssg-vfi\vs-fg\bin --w 3840 --h 2160 `
  --clip E:\code\dlssg-vfi\_scratch\vfg-mpv-vo-20261218\media\clip2160p_30fps.mkv `
  --start 10 --multi 5 --scene 0 --duplicate 0

# 真实 mpv 未定时（GPU 模板，Resident=2）
$env:VVFG_MULTI='5'
E:\code\dlssg-vfi\_scratch\vfg-interop-20261218\mpv-resident\mpv.exe `
  --vo=gpu-next --gpu-api=vulkan --hwdec=auto --msg-level=all=info --no-border `
  --focus-on=never --geometry=4000:3000 --start=1 --length=2 --untimed --ao=null `
  --idle=no --keep-open=no `
  --vf=vapoursynth:file=~~/vs/MEMC_VFG_NV.vpy `
  E:\code\dlssg-vfi\_scratch\vfg-mpv-vo-20261218\media\clip2160p_30fps.mkv
```

## 测试产物（`_scratch/vfg-interop-20261218/`）

- 隔离包：`mpv-resident/`（`vs-plugins/` 最新 DLL，`portable_config/vs/MEMC_VFG_NV.vpy`、
  `MEMC_VFG_CPU0.vpy`、`MEMC_VFG_NODETECT.vpy`）
- 日志：`clean-untimed-2s.*`、`clean-cpu0-untimed-2s.*`、`clean-cpu-untimed-2s.*`（无效对照）、
  `vo-vulkan-untimed.*`、`vk-hwdec-untimed-1s.*`、`vk-hwdec-realtime-5s.*`
- perf_ab JSON：`perf_vvfg_gpu_5x_scene0*.json`（当前 bin GPU r1/r2/r3）、
  `perf_oldpkg_gpu*.json`（旧包 DLL，a/b）、`perf_cur_cpu.json`（当前 bin CPU 对照）；
  采样 `*.gpu.csv`
- 日志文件：`*.mpvlog` / `*.out` / `*.err`
- 辅助分析脚本：`parse_err.py`、`parse_1s.py`
- 原始包 `vk-interop/dev/mpv-playkit-resident/` 未修改
