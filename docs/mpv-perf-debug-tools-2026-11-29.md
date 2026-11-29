# mpv 性能调试工具清单（线程开销 / 并行情况）

2026-11-29。起因：想找一个像 Chrome DevTools 性能面板那样、能一眼看到"各线程开销和并行情况"的工具。
结论先说：**mpv 自身没有线程时间线可视化**，最接近的是 `--dump-stats` + `TOOLS/stats-conv.py`；
**真正的每线程时间线要用 Windows 侧的采样器（WPR/WPA、Superluminal）**。

行号均指 `mpv-src/`。

## 1. 内置 stats 脚本（按键 `i` / `0`）

`player/lua/stats.lua`，文档 `DOCS/man/stats.rst`。

| 操作 | 效果 |
| --- | --- |
| `i` | 按 `duration`（默认 4s）显示一屏后自动关 |
| `I` | 常驻开关 |
| 显示中 `0` | **Internal Performance Info**（page 0，`stats.lua:1611` `perf_stats()`） |
| 显示中 `2` | 帧时序（`vo-passes`，每 pass last/avg/peak + 曲线） |
| 显示中 `6` | 同步（vsync ratio / jitter / mistimed / delayed） |

page 0 的数据链：`mp.get_property_native("perf-info")`（`stats.lua:863`
`append_general_perfdata`）→ `player/command.c:4823` `{"perf-info", mp_property_perf_info}`
→ `player/command.c:3139` → `common/stats.c` `stats_global_query()`。

配置：`script-opts/stats.conf`。关键项 `plot_perfdata=yes` 会给每条 perf 数据画 50 点曲线
（`stats.lua:866-874`）。

**重要限制**

- page 0 首次打开才开始采集（`common/stats.c:117` `atomic_store(&stats->active, true)`），
  在此之前所有埋点都因 `IS_ACTIVE(ctx)` 为假而直接返回；页面本身也很吃 CPU/GPU。
- 关掉页面后若 poll 间隔 > 2000ms，`stats.c:147-158` 会把计数清零，曲线从头再来。

## 2. 每线程 CPU 时间（Windows 上是准的）

文档说"pthread 每线程时间只有 Linux 准"，但 win32 实现已经换成了 TSC：

- `osdep/timer-win32.c:228` `int64_t mp_thread_cpu_time_ns(mp_thread_id)`
  → `OpenThread` + **`QueryThreadCycleTime`**（TSC 换算），
  拿不到才退回 `GetThreadTimes`（100ns，真实分辨率只有 ~15.6ms，注释里写明了）。
- POSIX 版 `osdep/threads-posix.h:243`：`pthread_getcpuclockid` + `clock_gettime`。

所以 `perf-info` 里的 `.../cpu` 字段在 Windows 上可信。

`common/stats.c` 的类型：

| 类型 | 输出 |
| --- | --- |
| `VAL_TIME` | `<name>/cpu` 与 `<name>/time` 两项（`stats.c:179-193`），cpu = 线程 CPU 时间，time = 墙钟 |
| `VAL_THREAD_CPU_TIME` | 单值，累积线程 CPU 时间（`stats.c:195-204`），即"这个线程总共吃了多少 CPU" |

注册方式：`stats_register_thread_cputime(ctx, name)`（`stats.c:332`）。

## 3. 目前谁被埋了点（也是最大缺口）

`stats_ctx_create` 的前缀：`main`（`player/main.c:308`）、`demuxer`（`demux/demux.c:3590`）、
`vo`（`video/out/vo.c:337`）、`vo/gpu-next`（`video/out/gpu_next/video.c:2415`）、
`osd`（`sub/osd.c:168`）、以及各 lua/js 脚本。

`stats_register_thread_cputime`：`demux/demux.c:2752`（`"thread"`）、
`player/loadfile.c:2282`（`"thread"`，播放主循环）、`player/lua.c:434/438`、
`player/javascript.c:517/521`。

`stats_time_start`：`sub/osd.c`（`draw`/`draw-bmp`/`stat_type_render`）、
`video/out/gpu_next/video.c:783/1006/1650/1727/1756`
（`hwdec-map`/`swdec-upload`/`osd-update`/`osd-blend-update`/`render`）、
`video/out/vo.c:1335/1343`（`video-draw`/`video-flip`）。

> **`video/filter/` 完全没有埋点**（含本项目 `video/filter/vf_playkit.c`）。
> 所以补帧滤镜的耗时在 stats 页 0/2 里看不到，这是想观测 playkit 时最先要补的洞。

## 4. `--dump-stats` + stats-conv.py（最接近截图的东西）

```bash
mpv input.mkv --dump-stats=stats.log
python mpv-src/TOOLS/stats-conv.py stats.log            # 全部事件
python mpv-src/TOOLS/stats-conv.py stats.log "video"    # 正则过滤
```

- 选项：`options/options.c:532`。`common/msg.c:953` 打开文件，`dump_stats()`
  （`common/msg.c:510`）按 `"%"PRId64" %.*s\n"` 每行写一次；有 `stats_file` 时
  `msg.c:161-162` 自动把日志级别抬到 `MSGL_STATS`。
- 行格式：`<单调时钟 ns> <事件文本> #<模块前缀>`，前缀即 `verbose_prefix`
  （`msg.c:756`，如 `main` / `video` / `vo` / `ao` / `demuxer`）。
- 事件类型：`signal`（瞬时）、`start`/`end`（区间）、`value <f>`、
  `event-timed <ts>`、`value-timed <ts> <f>`、`range-timed <ts1> <ts2>`。
- `TOOLS/stats-conv.py`：pyqtgraph + PyQt6，**每类事件一条泳道、横向铺时间轴**，
  value 类走下面第二个子图 —— 这正是截图那种"多条重叠时间线"。缺点是它只画
  `MP_STATS` 里已有的点，没有的模块就是空白。
- 依赖：`pip install pyqtgraph PyQt6`。

已有 `MP_STATS` 埋点（27 处）里与播放流畅度最相关的：

| 位置 | 事件 |
| --- | --- |
| `player/playloop.c:62/69` | `sleep`（主循环等待时长，直接等于 CPU 空转程度） |
| `player/video.c:677/855/923/961/1003/1004/1078/1079` | `audio-diff` `adrift` `avdiff` `mistimed` `aspeed` `vspeed` `frame-duration` `frame-duration-approx` |
| `video/out/vo.c:510/581/603/604/1399` | `vo-delayed` `jitter` `vsync-diff` `drop-vo` |
| `audio/out/buffer.c:676/679/742/744` | AO 缓冲水位 |
| `filters/f_decoder_wrapper.c:885` | `audio-pts-err` |
| `player/main.c:422/454` | 启动阶段 |

## 5. Windows 侧真正的线程时间线

mpv 没有内置线程甘特图，要"各线程并行情况"只能用系统采样器挂上去：

| 工具 | 用途 | 备注 |
| --- | --- | --- |
| **WPR / WPA** | `wpr -start CPU` → 播一会儿 → `wpr -stop x.etl`；WPA 看 **CPU Usage (Sampled)** 按 Thread 展开，或 **Thread 甘特图** | 本机 `wpr.exe` 已在 `C:\Windows\system32`；WPA 在 Windows Performance Toolkit（WADK）里，未安装时需装 |
| **UIforETW** | WPR 的图形壳，录制/符号更方便 | 第三方，免费 |
| **GPUView** | GPU 队列 / present 时序，看补帧后 GPU 是否排长队 | WADK 自带 |
| **Superluminal** | 实时采样 + 线程时间线，体验最接近截图 | 商业，有试用 |
| **Visual Studio 并行堆栈 / Concurrency Visualizer** | 采样 + 线程泳道 | 需 pdb；mpv 是 C，符号可用 |
| **Tracy** | 若要函数级 zone 图，得自己给 mpv 加 `ZoneScoped` 和 meson 集成 | 上游 **没有** tracy/profiler 选项（已核对完整 `meson.options`） |

mpv 的线程都有 `SetThreadDescription` 命名（`osdep/threads-win32.h:161` 起，
`mp_thread_set_name`），所以 WPA / Superluminal 里线程名直接可读，这点很省事：

```
main / core / demux / vo / window / ao / ao/wasapi / audio
opener / input / ipc/* / terminal/input / worker / log / curl / dnd
filters/f_decoder_wrapper.c:1225（解码线程，名字按轨道生成）
```

补帧链路里 playkit 的提交发生在 **vo 线程**（滤镜在 VO 之前的 film 链上，
`pk_process` 由 vo 线程的 filter 图驱动），所以 WPA 里看 `vo` 线程的 CPU 占用 +
D3D11 的 GPU 队列即可判断是 CPU 侧提交慢还是 GPU 侧排队。

## 6. playkit 自己的诊断（比 mpv stats 更直接）

`video/filter/pk_diag.h` 的位掩码，环境变量 `PLAYKIT_DEBUG=0x...`（十六进制，可逗号分隔）：

| 位 | 名称 | 内容 |
| --- | --- | --- |
| `0x001` | `PK_DBG_TRACE` | 每对提交/取回的流水线轨迹（配合 `PLAYKIT_TRACE`） |
| `0x002` | `PK_DBG_TIMING` | `playkit: pair N result ok frames=… wall=… gpu=… eval=… stream=… fence=…`（`pk_diag.c:343`），配合 `PLAYKIT_TIMING` |
| `0x004` | `PK_DBG_COLOUR` | 颜色契约 |
| `0x008` | `PK_DBG_STATS` | 纹理 luma/chroma 统计（`PLAYKIT_DSTSTAT`） |
| `0x010` | `PK_DBG_HASH` | 纹理 FNV 哈希（`PLAYKIT_LOG`） |
| `0x020` | `PK_DBG_DUMP` | 写 PPM |
| `0x040` | `PK_DBG_ABI` | ABI 协商 |
| `0x080` | `PK_DBG_LIFE` | open/configure/reset/close |

`0x002` 的 `wall` / `gpu` / `eval` 三个数（`res->wall_ms` / `gpu_ms` / `evaluate_ms`）
就是"这一对补帧花了多久"，是目前观测 playkit 的主途径。

## 7. 建议的落地顺序

1. **先看是不是 playkit 的锅**：`PLAYKIT_TIMING=1`，日志里 `wall/gpu/eval` 是否接近帧间隔。
2. **要看并行/线程**：`wpr -start CPU -start GPU` 录 10s，WPA 里按线程看 `vo` / `demux` / 解码线程的占用与重叠。
3. **要看时间线曲线**：`--dump-stats` + `stats-conv.py`，但先补埋点（下面第 8 节）。
4. **长期**：给 `video/filter/` 加 stats 上下文，才能让 `i`+`0` 页面也看到滤镜耗时。

## 8. 如果要给 vf_playkit 补埋点

`video/filter/filter.c` 的 filter 图跑在驱动它的线程上，所以：

- 在 `pk_process` 前后包 `stats_time_start` / `stats_time_end`（需要该 filter 自己
  `stats_ctx_create(f, global, "vf/playkit")`），得到 `<prefix>/process/{cpu,time}`。
- `pk_ring_pop` 里的 `pk_bridge_wait()` 是最可能阻塞的点，单独再包一个
  `"pop-wait"` 就能把"等 GPU"和"CPU 干活"分开。
- `mpv_global` 直接从 `f->global` 拿（`filters/filter_internal.h:137`；
  `mp_filter_create_with_params()` 在 `filters/filter.c:806/829` 填入，所有滤镜都有）。

> 注意 `stats_time_start` 会把 `thread_id` 记为**当前线程**，所以播放期滤镜统计的是
> vo 线程的 CPU 时间；这正好回答"vo 线程有多少时间花在补帧上"。
