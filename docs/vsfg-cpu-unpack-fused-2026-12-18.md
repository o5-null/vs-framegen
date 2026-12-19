# vvfg CPU 路径 host RGBA→YUV unpack 融合 AVX2 与线程池复用（2026-12-18）

## 目标与背景

接在方案 A（独立 copy stream 重叠回读，`docs/vsfg-cpu-readback-options-2026-12-17.md`）之后，
优化 vvfg CPU 主线每帧的 host 端 RGBA→YUV unpack。此前实现并非纯标量：`unpackRow`
（`vs-fg/src/vfg_row_pack.cpp:17-76`）与 `YuvRowWriter::writeBlock8Bit420Avx2`（`vs-fg/src/yuv.h:301`）
已经使用 AVX2，但路径分两遍——先把整帧 RGBA 转成 32-bit float RGB 写进中间缓冲，再由 YUV writer
读出转 YUV（4K 每帧约 100 MB float RGB 写读）；另外 `parallelRows` 每次调用都新建最多 15 个线程，
在 4K 上实测线程创建本身约 1.0 ms/帧。

## 改动

1. **融合 AVX2 内核**：`vs-fg/src/yuv.h:427`
   `void YuvRowWriter::writeBlock8Bit420PackedAvx2(int chromaRow, const unsigned* row0, const unsigned* row1, bool eightBit)`
   - 输入打包 R10G10B10A2（`eightBit=false`）或 RGBA8（`eightBit=true`）两行，寄存器内解包成 float RGB，
     直接算 Y luma（每行 8 像素一组）与 2×2 平均色度 U/V；不再写读 float RGB 中间缓冲。
   - 运算顺序逐项复刻 `unpackRow + writeBlock8Bit420Avx2`（同样的 `_mm256_mul_ps` 解包缩放、
     `vQuarter128` 2×2 平均、`pairSum` shuffle 次序、`store8/store4` 截断与 +0.5），尾像素与跨界色度
     保持原标量逻辑，从而输出逐位一致。
   - 调用前提：两行完整成对（偶数高）、宽 >= 8；函数由 `unpack()` 控制。

2. **unpack 接入**：`vs-fg/src/vfg_session.cpp:1242`
   - 仅当输出是 YUV、8-bit（`plain.bits == 8`）、4:2:0（`subW == 2 && subH == 2`）、宽 >= 8 且高为偶数时，
     走 `parallelRows(writer.chromaRows(), ...)` 按 chroma 行带调用融合内核；其余 YUV 格式（10/12/16-bit、
     4:2:2/4:4:4、奇数高等）继续走原有 `unpackRow + YuvRowWriter` 路径，RGBS/float 输出路径不变。

3. **常驻行带线程池**：`vs-fg/src/vfg_internal.h:40`（`detail::RowPool`）与 `:146`（`parallelRows`）
   - 首次调用懒创建 `min(hardware_concurrency, 16) - 1` 个工作线程，经条件变量派发任务；主线程也参与
     处理行带（workers + 1 线程），不再每帧重新 `std::thread` 创建/join。
   - 工作线程只在 `parallelRows` 内复用，`busy_` 原子标志；若线程池正被重入/另一调用占用，退回旧的
     每调用新建线程逻辑，保证不死锁。析构时置 `stop_` 并 join 所有线程。
   - 开发中曾因 `RowPool::run()` 忘记把主线程完成计入 `done_` 导致测试挂起（等待 `done_ == workers+1`
     永不满足）；已补 `++done_` 后所有测试通过。

## 编译

沿用 `build.bat` vvfg profile 参数（`/O2 /arch:AVX2 /DFG_PLUGIN_VVFG /DFG_RESIDENT_BUILD`，R82 头 +
CUDA 13.2 头 + Vulkan 头 + nvof），MSVC 编译全部 15 个源文件；链接时 `nvsdk_ngx_d.lib` 使用绝对路径
`E:\code\dlssg-vfi\ngxsdk\lib\Windows_x86_64\x64\nvsdk_ngx_d.lib`。结果：

- `E:\code\dlssg-vfi\vs-fg\bin\vvfg.dll`，315,392 字节，2026-12-18 00:02:17，`cl_exit=0`。
- R82 Python（`C:\msys64\clang64\bin\python.exe`）`core.std.LoadPlugin(path=...vvfg.dll)` 加载成功（仅做加载冒烟，
  未做 GPU 端到端播放）。

## 正确性验证（CPU 独立测试，无 GPU 依赖）

测试源码：`E:\code\dlssg-vfi\_scratch\vfg-fused-unpack-20261217\test_unpack.cpp`（连同
`vs-fg/src/vfg_row_pack.cpp` 以 MSVC `/O2 /arch:AVX2` 编译成 `test_unpack.exe`）。
旧参考路径：逐行 `unpackRow` 到 float RGB 后 `YuvRowWriter::writeBlock`（相同 `parallelRows` 分带），
与新的 `writeBlock8Bit420PackedAvx2` 路径比较 Y/U/V 三平面全部字节。

| 用例 | 分辨率/格式/参数 | 结果 |
|---|---|---|
| 4K limited BT.709 R10G10B10A2 | 3840×2160，matrix=1，full=0 | IDENTICAL |
| 4K limited BT.709 RGBA8（eightBit=true） | 3840×2160，matrix=1，full=0 | IDENTICAL |
| 1080p full BT.2020 R10 | 1920×1080，matrix=9，full=1 | IDENTICAL |
| 1080p limited BT.601 R10 | 1920×1080，matrix=4，full=0，4 线程 | IDENTICAL |
| 奇数宽度 | 1919×1080，matrix=1 | IDENTICAL |
| 极窄宽度尾处理 | 17×6，matrix=1 | IDENTICAL |
| 最小宽度 8 + RGBA8 | 8×4，matrix=1 | IDENTICAL |

（奇数高 1079 不进入融合分支，由 `unpack()` 的偶数高条件回退旧 writer；测试中的融合函数调用契约要求偶数高。）

## 微基准（CPU-only，11 次中位数）

机器：`hardware_concurrency=24`，同一时段 `Endfield` 等后台进程占用 CPU/内存总线，绝对值有波动，
新旧在相同测试进程内交替测量。3840×2160 R10G10B10A2 → YUV420P8 limited BT.709，同一帧缓冲：

| 路径/线程 | 中位耗时 | 备注 |
|---|---:|---|
| 旧两步路径，1 线程 | 6.76 ms | 含分配 float RGB 缓冲 |
| 新融合路径，1 线程 | 6.14 ms | 单线程 kernel 计算量下降 |
| 旧两步路径，16 线程（每调用新建线程） | 1.7–2.2 ms（本次代表值 2.011 ms，另轮 2.442 ms） | 线程创建 spawn-only 约 0.97–1.11 ms |
| 新融合路径，16 线程（每调用新建线程） | 1.76 ms | 与上面同轮 |
| 新融合路径，16 线程 + 持久 RowPool | **1.42 ms** | 同轮 pooled old 2.21 ms；较旧新建线程约 -29%，较旧 pooled 约 -36% |
| 新融合路径线程扫描（每次新建线程） | 4 线程 2.34 / 8 线程 2.38 / 12 线程 2.16 / 16 线程 2.08 / 24 线程 2.52 ms | `parallelRows` 上限固定 16 |

说明：单线程融合内核 ~6.14 ms，16 线程下受内存带宽和任务调度限制，1.42 ms/帧。旧路径在此前真实
4K 播放中 host unpack 为 2.2–2.6 ms/帧；预计本轮可把每帧 host unpack 降到约 1.4 ms 量级（每对 4 帧
约省 3–5 ms），但尚未在 GPU 空闲时用 `perf_ab.py` 做端到端 4K 5x 复测（当前 `Endfield` 仍占用 GPU
约 31%、显存 7.6 GB/10 GB）。

## 端到端 4K 5x 复测（2026-12-18 00:06–00:08）

条件：Endfield 已退出，GPU 后台瞬时占用约 25–39%、显存约 1.7 GB；真 4K 素材
`_scratch\vfg-cpu-4k5x-20261217\nsys2160\clip2160p.mkv`（3840×2160 VP9 SDR），`--start 10 --multi 5 --hash 1`，
64 源帧。命令：

```
C:\msys64\clang64\bin\python.exe E:\code\dlssg-vfi\vk-interop\test\perf_ab.py vvfg cpu 64 E:\code\dlssg-vfi\vs-fg\bin --w 3840 --h 2160 --clip E:\code\dlssg-vfi\_scratch\vfg-cpu-4k5x-20261217\nsys2160\clip2160p.mkv --start 10 --multi 5 --hash 1 --tag fused-unpack-pool --json <out.json> --dump <dump.json>
```

| 轮次 | 稳定 60 对均值（剔除 idx 41/61） | 折算输出 fps | `ms_per_frame`（248 生成帧均值） | 切镜对 41 / 尾对 61 (ms) | 310 帧 SHA-256 |
|---|---:|---:|---:|---:|---|
| r1 `perf-4k5x-new.json` | 24.855 ms/pair | 201.2 | 6.0603 | 12.35 / 6.70 | 与旧 A 版、A 前旧版全同 |
| r2 `perf-4k5x-new-r2.json` | 26.462 ms/pair | 188.9 | 6.4613 | 15.94 / 6.78 | 全同 |
| r3 `perf-4k5x-new-r3.json` | 26.411 ms/pair | 189.3 | 约 6.436 | 15.03 / 5.34 | 全同 |
| r4 `perf-4k5x-new-r4.json`（带 GPU 采样） | 25.675 ms/pair | 194.7 | 6.254 | 12.53 / 6.02 | 全同 |

- 对照旧版（A 方案前）干净基线 `_scratch\vfg-cpu-4k5x-20261217\nsys2160\perf-clean.json`：稳定 60 对
  30.517 ms/pair（163.8 fps），`ms_per_frame` 7.4387。新版本稳定对 24.86–26.46 ms/pair（188.9–201.2 fps），
  即较旧干净基线输出 fps +15%～+23%（帧时间 -13%～-18.5%），明显高于 4K 5x 的 150 fps 门槛（余量约 +26%～+34%）。
  注意：本机后台 GPU 占用在两轮之间有 25%–39% 波动，且旧基线是此前另一时段测得，精确 A/B 需在相同后台负载下重跑旧 DLL。
- r4 的 `nvidia-smi` 采样（`gpu-r4.csv`，36 个样本，整进程窗口）：GPU util 20/37/57%（min/中位/max），显存峰值
  4142 MiB（空载约 1751 MiB，插件约 +2.39 GB，接近之前 A 方案实测的 4209–4237 MiB 峰值），功耗峰值 171.24 W，
  SM 频率峰值 1905 MHz。整进程采样包含启动/加载/退出，稳态利用率会高于中位值。
- 哈希逐帧对照：`perf-4k5x-new.json` 的 310 个 SHA-256 与 `perf-overlap-new.json`（A 方案实测）以及
  `perf-overlap-oldfull.json`（A 前旧版）全部相同，说明融合 AVX2 unpack 与线程池复用没有改动输出。
- 产出文件：`_scratch\vfg-fused-unpack-20261217\perf-4k5x-new*.json`、`*-dump.json`、`*.log`、`gpu-r4.csv`、
  `analyze_perf.py`（统计稳定对/哈希对照；保留在临时目录，不入库）。

## 实际 mpv + 真实 VO 复测（2026-12-18 00:25–00:27）

条件：`dev\mpv\mpv.exe` v0.42.0-269-gafd386480（自建 mpv 包，未修改 `dev\mpv`），隔离临时播放器目录
`_scratch\vfg-mpv-vo-20261218\mpv\`；临时 `vs-plugins\vvfg.dll` 指向新构建（315,392 B，
SHA-256 前 16 位 `4201AA09D1D406D3`，与 `vs-fg\bin\vvfg.dll` 相同）。片源仍为
`_scratch\vfg-cpu-4k5x-20261217\nsys2160\clip2160p.mkv`；ffprobe 为 VP9 3840×2160 yuv420p bt709
**60 fps**（60/1，797s）。`--start=10 --length=5`；环境变量 `VVFG_MULTI=5`、`VVFG_RESIDENT=0`；
`--vf=vapoursynth=~~/vs/MEMC_VFG_NV.vpy`；`--window-minimized=yes`；不指定 vo，使用真实 VO，
日志确认 `VO: [gpu-next] 3840x2160 yuv420p`、`Using hardware decoding (d3d11va)`；`vsync_auto` profile
使实际 `video-sync=audio`。k7sfunc stderr 证据：临时 DLL 路径 + `multi=5` + `out=3840x2160 @ 300 fps · ×5`。

- **实时轮（`runs\realtime-5s-ipc2.*`）**：真实 VO 实时播放严重跟不上。IPC 从开始到 EOF，
  `time-pos` 推进约 4.65 s 内容用了约 10.8 s 墙钟（约 **0.43× 实时**），`frame-drop-count` 从 0 升到
  **1295**；mpv 日志出现 14 条 `Timed frames shown ... dropping one to drain the queue` 与
  `Audio/Video desynchronisation detected!`。`finished playback, success (reason 0)` 后出现
  `vapoursynth returning error on reset/uninit`，进程不自行退出，运行器仅按本次 PID 终止（之后无 mpv 残留）。
- **`--untimed` 辅助轮（`runs\untimed-5s-ipc.*`）**：真实 `gpu-next` VO 能消费完整 5x 流水线且
  `frame-drop-count=0`，但 12.92 s 墙钟只推进 4.90 s 源内容（约 294 源帧 ×5 ≈ 1470 输出帧），
  折合约 **114 输出 fps**（不是实时显示结论；`estimated-vf-fps` 在 untimed 下不可作准）。
- **GPU 采样（整卡 `nvidia-smi` 约 150 ms 一次）**：实时轮 util 20/73/99%（min/中位/max），
  显存峰值 6374 MB（基线 3478 MB；较早一轮基线 1698 MB 时峰值为 4523 MB），功耗峰值 203–209 W，
  SM 最高 1905 MHz；untimed 轮 util 17/82/92%、显存峰值 5972 MB。测试期间后台 GPU 占用
  33–42%、显存基线 1.7–3.5 GB 波动，说明整卡采样受其它进程影响，非按进程隔离。
- **结论与口径**：真实 mpv/真实 VO 路径本身已验证（新 DLL 加载、`Resident=0`、`Multi=5`、`gpu-next`
  输出、硬件解码均确认）。但真实片源是 **60 fps**，`Multi=5` 目标输出为 **300 fps**；此前 `perf_ab`
  的稳定 24.855–26.462 ms/对（约 189–201 输出 fps 等效）已低于 300 fps，且真实 mpv 还要经过真实
  VO 合成/显示与硬件解码，落后更明显。因此：
  - 对 30 fps 源 ×5（150 fps 目标）：此前 `perf_ab` 的 4K5x 数据成立；
  - 对 60 fps 源 ×5（300 fps 目标）：当前 CPU 路径在真实 mpv 中不可实时，实时/吞吐均未达标。
- 限制：窗口最小化导致无法截图/目视画面确认黑屏或内容异常（仅日志/IPC/帧计数验证）；显示为 180 Hz，
  即使达到 300 fps 也不能逐帧上屏；`Resident=0` 为中性值，k7sfunc 日志不直接打印，由模板/环境/
  sidecar 参数与行为路径确认；EOF 后 VS 析构错误并需杀 PID 的收尾现象已记录。
- 产物：`E:\code\dlssg-vfi\_scratch\vfg-mpv-vo-20261218\runs\`（各轮 `.mpv.log`、`.stderr.log`、
  `.ipc.jsonl`、`.summary.txt`、`.gpu.csv`、`.modules.txt`）；临时运行器 `run_mpv_test.ps1` /
  `run_mpv_ipc.ps1`；未改 `dev\mpv`、仓库源码或 `docs` 以外文件，未提交/推送/部署。

## 验证 TODO / 后续

- 如需在真实 mpv 里复测“4K 5x 实时达标”，需先明确源帧率口径：
  - 若要 60 fps 源 ×5 = 300 fps 实时，当前 CPU 路径不达标（本记录：实时约 0.43×，untimed ~114 fps），
    需要进一步降耗（GPU/主机侧）或改用更低倍率/更低分辨率/GPU 驻留路径；
  - 若基准是 30 fps 源 ×5 = 150 fps，需换 3840×2160@30 fps 真片源（或用受控 fps 设置）再用真实 VO 复测，
    因为当前可用 4K 片源是 60 fps。
- 真实 mpv 窗口最小化时无画面人工确认；若需要目视/截图验证，需另行在不会抢焦距的显示环境进行（不要用
  `--vo=image` 代替真实 VO）。
- 如需精确同负载 A/B，在同一时段重建 A 方案（未融合 unpack）DLL 与新 DLL 交替跑上述命令；
  当前端到端结论已确认 4K 5x 可稳定通过且输出逐位一致。

## 30 fps 4K 真片源转码与真实 mpv/VO 测试（2026-12-18 00:38–00:45）

**目的**：前一轮真实 mpv 测试所用 `clip2160p.mkv` 实为 60 fps，`Multi=5` 目标 300 fps 过高；按用户要求（“那使用ffmpeg转码一段30fps的进行测试”）用 ffmpeg 转一段 30 fps 片源，使 5x 目标回到 150 fps 并复测。

### 转码产物

- 命令（ffmpeg 2024-08-04 full build，退出码 0，耗时 5.7 s；仅命令行日志重定向，未改原素材）：
  `ffmpeg -hide_banner -nostats -loglevel info -ss 10 -t 10 -i <nsys2160\clip2160p.mkv> -map 0:v:0 -map 0:a:0 -vf "fps=30,format=yuv420p" -fps_mode cfr -c:v libx264 -preset ultrafast -crf 18 -pix_fmt yuv420p -colorspace bt709 -color_primaries bt709 -color_trc bt709 -c:a copy <media\clip2160p_30fps.mkv>`
- 产物：`E:\code\dlssg-vfi\_scratch\vfg-mpv-vo-20261218\media\clip2160p_30fps.mkv`，60,339,652 B，300 帧 / 10 s 视频（视频流），容器时长 10.727 s（AAC copy 尾巴）。
- ffprobe：video h264 3840×2160 **30/1** yuv420p bt709/bt709/bt709；audio aac 44100 Hz 2ch。
- 转码日志：`media\ffmpeg_transcode.log`。隔离运行器 `run_mpv_ipc.ps1`（仅 `_scratch` 内）新增 `-SourceClip` 参数与 `$clip = $SourceClip`，不改 `dev\mpv`、仓库源码；`run_mpv_test.ps1` 未动。

### 测试命令与轮次（均真实 `gpu-next` VO、d3d11va、`Multi=5`、`Resident=0`、窗口最小化）

统一命令：`run_mpv_ipc.ps1 -StartSec 1 -LengthSec 5 -SourceClip <clip2160p_30fps.mkv> -Minimized $true -TimeoutSec 60`（`-Mode realtime|untimed`）。环境 `VVFG_MULTI=5;VVFG_RESIDENT=0`；stderr 确认加载临时 `vs-plugins\vvfg.dll`、`multi=5`、`out=3840x2160 @ 150 fps · ×5`；`VO: [gpu-next] 3840x2160 yuv420p`、`Using hardware decoding (d3d11va)`；`video-sync=audio`。所有轮次仅终止本次启动的 PID，结束后无 mpv 残留。

| tag | mode | 测试前 GPU 基线 util/mem | VO 就绪/开始播放/播完 (s) | 结果摘要 | 轮内 GPU util min/中位/max，mem 峰 |
| --- | --- | --- | --- | --- | --- |
| `realtime-30fps-5x` | realtime | 98% / 6563 MiB（游戏占用中） | 4.472 / 4.799 / 12.615 | 5 s 内容播放 7.82 s；`frame-drop-count` 峰 587；43 次 `Timed frames shown ... dropping one`；1 次音画失同步 | 1/87/100%，9469 MiB，226.7 W |
| `untimed-30fps-5x` | untimed | 72% / 7090 MiB | 51.582 / 51.817 / 未播完（60 s 超时，仅杀 PID 8260） | VS 0.8 s 已就绪，但 gpu-next VO 初始化拖到 51.6 s；开始播放后只推进到 pos 1.085（2 帧）；无效轮 | 50/100/100%，9479 MiB |
| `realtime-30fps-5x-r2` | realtime | **30%** / 1922 MiB | 2.705 / 2.927 / 8.165 | 5 s 内容播放 **5.24 s**，音画失同步 0；但 `frame-drop-count` 峰 **425**、114 次 `dropping one`；未做到无丢帧的完整 5x 输出 | 20/45/95%，4869 MiB（+约 2.95 GB），215.4 W |
| `untimed-30fps-5x-r2` | untimed | 78% / 3231 MiB | 3.278 / 3.556 / 12.485 | 5 s 内容耗 **8.93 s**（约 0.56× 实时）；VO 无丢帧事件（frame-drop 0）；751 次 `Render queue underrun`；1 次音画失同步（untimed 下音频仍按时钟走） | 69/92/100%，6189 MiB，219.0 W |
| `untimed-30fps-5x-r3` | untimed | **35%** / 2428 MiB | 3.061 / 3.337 / 10.586 | 5 s 内容耗 **7.25 s**（约 0.69× 实时，等效约 104 输出 fps）；frame-drop 0；751 次 `Render queue underrun`；1 次音画失同步；1 次 `vapoursynth returning error on reset/uninit`（结束阶段） | 31/74/96%，5365 MiB，204.2 W |

### 干净负载复测 r4（2026-12-18 01:15–01:16，GPU 基线 16–18%）

后台游戏占用消失（查询时 GPU 18% util、1524 MiB、25 W、600 MHz 待机，其余仅 Chrome 约 11%）；连续运行：

- `realtime-30fps-5x-r4`：基线 16% util / 1505 MiB；VO 就绪 2.879 s，播放开始 3.163 s，`finished playback` 8.599 s（5 s 内容播放跨度 5.436 s，音画失同步 0）；但 `frame-drop-count` 峰值 **328**，VO 70 条 `Timed frames shown`（其中 67 条 `dropping one to drain the queue`，3.942–8.239 s）；GPU util min/med/max 4/16/81%、显存峰 4452 MiB（+约 2.95 GB）、功耗峰 183.3 W、SM 1920 MHz。**空载真实实时轮仍丢帧。**
- `untimed-30fps-5x-r4`：基线 18% util / 1597 MiB；VO 就绪 2.570 s，播放开始 2.784 s，播完 8.335 s（播放跨度 5.551 s 跑 5 s 内容，约 0.90× 实时，等效约 **135 输出 fps**）；`dropping one`=0、`frame-drop-count`=0、失同步 0；751 次 `Render queue underrun`；GPU util min/med/max 8/41/83%、显存峰 4532 MiB（+约 2.94 GB）、功耗峰 187.6 W、SM 1920 MHz；末段 1 次 `vapoursynth returning error on reset/uninit`（运行器已按本次 PID 收尾，无 mpv 残留）。
- 干净结果判断：**4K 30 fps 源 ×5（150 fps 目标）在真实 mpv + 真实 gpu-next VO 下仍未达到零丢帧/150 fps**。真实 VO 无时钟上限约 135 输出 fps（比 150 低约 10%；相对 `perf_ab` 空跑 189–201 输出 fps，真实 VO/显示与上传回读额外开销约 10–12 ms/对）。实时轮以丢帧维持音画时间轴（约 5.44 s 播 5 s 内容，67 次 VO 丢帧日志、属性峰值 328）。

补充：各轮结束阶段均出现 `vapoursynth returning error on reset/uninit`（`realtime-30fps-5x-r2` 11 次；此前 60 fps 测试也有），进程不自行退出，由运行器在 `finished playback` 后按宽限 3 s 杀本次 PID；无残留。后台 GPU 由 `SilverPalaceClient-Win64-Shipping`（PID 63116，`SilverPalaceClient-Win64-Shipping`）占据，测试期间整卡 util 在 16%–100% 间波动、显存约 1.9–7.2 GB，未操作该进程。

### 结论

1. **30 fps 4K ×5（150 fps 目标）在真实 mpv + 真实 VO 下仍未测到“无丢帧达标”**：最轻后台负载（基线 30% util、显存 1.92 GB）的实时轮虽然 5 s 内容用 5.24 s 播完且 0 次音画失同步，但 `frame-drop-count` 达 425、VO 114 次 `dropping one`；更不能忽略的是这轮 GPU 中位 util 仅 45%、峰值 95%，仍有约 30% 基线后台。
2. **纯吞吐在非空载下低于 150 fps**：最轻一轮无丢帧 `--untimed`（基线 35%）用 7.25 s 播 5 s 内容（约 104 输出 fps，含 `gpu-next` VO 消费），过程中 GPU 仍被后台拉到中位 74%/峰值 96%。因此不能把当前结果当作纯空载性能；需要 GPU 真正空闲时复测才能判断插件本身是否达到 150 fps。
3. **VO 初始化耗时对负载非常敏感**：轻载时 VS 初始化后到 `VO: [gpu-next]` 约 2.4–2.7 s；98–100% 后台占用时先出现 4.47 s，后续一轮甚至 51.6 s（libplacebo/shaderc 编译阶段阻塞），导致 60 s 超时。多次出现 `Render queue underrun` 与 `vapoursynth returning error on reset/uninit` 是收尾/展示侧现象，未观察到插件加载失败或崩溃。
4. **干净空载复测已完成（r4）**：实时轮仍 67 次 VO 丢帧（`frame-drop-count` 328）；`untimed` 无丢帧但约 135 输出 fps（5.551 s/5 s，低于 150 fps）。若需满帧 30 fps×5 实时，需继续降低 host/GPU 路径开销（尤其真实 VO 上传/合成/显示部分），或接受丢帧/降低倍率。本轮未修改仓库源码、未提交/推送/部署。

产物：`_scratch\vfg-mpv-vo-20261218\runs\<tag>.*`（mpv.log / stderr.log / ipc.jsonl / gpu.csv / summary.txt / modules.txt）；转码片源与日志在 `_scratch\vfg-mpv-vo-20261218\media\`。未修改 `dev\mpv` 或仓库源码，未提交、推送或部署。

## 变更文件

- `E:\code\dlssg-vfi\vs-fg\src\yuv.h`（新增融合 AVX2 方法，约 +145 行）
- `E:\code\dlssg-vfi\vs-fg\src\vfg_session.cpp`（`unpack()` 8-bit 4:2:0 快速分支）
- `E:\code\dlssg-vfi\vs-fg\src\vfg_internal.h`（`RowPool` + `parallelRows` 线程池复用）
- 产物 `E:\code\dlssg-vfi\vs-fg\bin\vvfg.dll` 已更新；未提交 git、未 push、未部署到 `dev/mpv`。

## 10% 性能损失拆分诊断（2026-12-18 01:19–01:32）

口径：干净 `untimed-30fps-5x-r4` 用 5.551 s 播 5 s 内容（约 37.0 ms/对、135 输出 fps）；150 fps 目标是 33.33 ms/对，缺口 **3.7 ms/对（约 -10%）**。本节不改变 r4 结论，只定位缺口来源。

1. **cadence 检测是约 1/3–1/2 的来源，但不是全部**
   - `vs-fg\src\fg_filter.h:77-85`：vvfg 默认 `scene=0.12, duplicate=0.005, cadence=0`；真实模板经 `k7sfunc\src\k7sfunc\mod_vpy.py:2226-2228` 传入 `scene=0.12, duplicate=0, cadence=0.005`，走 `vs-fg\src\fg_filter.cpp:305-360` 的一拍二/三检测分支，每对多一次 `fg::measureScene`（`fg_scene.cpp:123-273`）并在规划阶段多请求 `srcA-2..srcA+3` 源帧（`fg_filter.cpp:233-244`）。
   - `perf_ab` 3 轮交替（30 fps 转码片源、3840x2160、start 10、multi 5、18 帧、同一 DLL、同后台）：默认口径 **6.090 ms/输出**（每对约 30.5 ms），模板口径 **6.353 ms/输出**（每对约 31.8 ms）→ cadence 额外约 **0.26 ms/输出 ≈ 1.3 ms/对（约 3.7%）**。产物 `_scratch\vfg-cpu-unpack-20261217\diag-thresholds\Ainter*.json / Binter*.json`。
   - 真实 mpv 配对（只改隔离测试模板 `_scratch\vfg-mpv-vo-20261218\mpv\portable_config\vs\MEMC_VFG_NV.vpy` 的 `Dup`，同后台 GPU≈31%/3.4 GB，untimed、3 s 内容）：`Dup=0.005` 两轮 `VO就绪→finished` 为 **4.413 s / 4.378 s**；`Dup=0` 两轮 **4.236 s / 4.186 s** → 关闭 cadence 稳定快约 **0.19 s/3 s（约 4.2%，~2 ms/对）**。按此比例外推干净 r4 约 5.24 s/5 s（≈143 fps），仍达不到 150 fps；该外推仅作量级参考。测试后 scratch 模板已恢复 `Dup = 0.005`。

2. **剩余部分来自 `Resident=0` 在真实 mpv 中的帧搬运/拷贝链**
   - 当前后台下配对对照 `diag-timing-gpu`（`vo=gpu-next`）与 `diag-timing-null`（`vo=null`）的 untimed 3 s 测试：`VO就绪→finished` **10.873 s vs 10.775 s**，`vvfg` 内部 `getFrame` 累计 **8.661 s vs 8.340 s**（均约 80% 墙钟）；即 gpu-next 的上传/渲染差异仅约 0.1 s/3 s（约 1 ms/对），**VO 不是 10% 缺口主项**。注意这两轮后台基线 29–35%/4.3 GB、GPU 中位 46%/峰值 99%，绝对值不可与干净 r4 对比。
   - 干净 r4 的 37.0 ms/对 相比 `perf_ab` 的 4K5x 纯 filter 结果（约 24.9–26.5 ms/对，189–201 输出 fps）多约 **10–12 ms/对**。差别在于 `perf_ab` 只跑 `vvfg` 的 `getFrame`，不含真实 mpv 的 `d3d11va` 硬解帧下载到 CPU、`vf_vapoursynth` 的 mp_image↔VSFrame 输入/5 个 4K 输出帧拷贝、gpu-next 5 帧上传渲染与 mpv 调度；这些 CPU 内存拷贝与跨 CPU/GPU 往返是主开销（单对 5 个 4K YUV420P8 输出约 62 MB 拷贝量，另有源帧 12.4 MB）。
   - 结论：要恢复完整 150 fps，先设 `Dup=0` 可回收约 1.3–2 ms/对（仍不足），根本方案是走 GPU 驻留/互操作路径（`Resident=1/2`，避免源帧下载、`vf_vapoursynth` 往返与回传上传）；仅调 VO 或 `vo=null` 无法解决。

3. **测试期间后台负载**：游戏 `StellaSora` 进程在跑，GPU 基线约 25–46%/3.4–4.3 GB；真实 mpv 诊断轮（`_scratch\vfg-mpv-vo-20261218\runs\diag-*`）绝对值偏慢，仅同窗口配对差值可用。测试结束无 mpv 残留；本轮只改诊断产物与文档，未改仓库源码，未提交/推送/部署。
