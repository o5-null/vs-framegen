# mpv 线程时间线采样器（mpv_threadwatch）

日期：2026-11-29
工具位置：`tools/mpv_threadwatch/`

## 为什么自建

用户想要一张"像 Chrome DevTools 性能面板"的图：能看到 mpv 当前并发状态、每个线程耗时多少、
线程之间怎么叠加。mpv 自身没有这种东西：

- `stats.lua` 的性能页（显示中按 `0`）只给**按阶段聚合**的耗时（`perf-info`：demux / decode /
  video-draw / osd 等），且 `video/filter/` 目录（含 `vf_playkit.c`）**完全没有 stats 埋点**，
  看不到 playkit 的开销。
- `--dump-stats` + `TOOLS/stats-conv.py` 能给事件时间线，但只有源码里那 27 处 `MP_STATS`
  的事件（sleep、frame-duration、vsync 等），**不是线程维度**，也没有 CPU 占用率。
- WPA / GPUView 能做到，但本机没装 Windows Performance Toolkit，且门槛高。

所以写了一个采样器：直接读 Windows 内核的每线程 CPU 周期计数与状态，出泳道图。

## 原理

| 数据 | 来源 | 精度 |
|---|---|---|
| 每线程 CPU 时间 | `OpenThread` + `QueryThreadCycleTime`（TSC 换算成 ns） | 每格 10 ms 采一次，差值 / 实际 dt = 占用率 |
| 线程名 | `GetThreadDescription`（mpv 每个线程都 `SetThreadDescription`，见 `mpv-src/osdep/threads-win32.h:161`） | 真实名字 main / vo / demux / ao… |
| 状态 / 等待原因 / 上下文切换 | `NtQuerySystemInformation(SystemProcessInformation)` 全系统快照 | 50 ms 一次，后台线程异步采 |

几个关键设计决定：

1. **状态快照与 CPU 采样分离**。全系统快照一次约 30 ms，若与 10 ms 的 CPU 采样串行，会把
   采样周期撑成 10/30 ms 交替（实测 dt = `[0, 32.6, 10.4, 10.5, 29.5, ...]`），占用率曲线被压扁。
   现在快照跑在后台 daemon 线程里，主循环只读 `QueryThreadCycleTime`（约 0.002 ms）。
2. **状态以占用率为准**。快照精度只有 50 ms 而占用率精确到 10 ms，所以 `lanes()` 里重新推导：
   `u ≥ 0.5 → RUNNING`、`0 < u < 0.5 → ACTIVE`、`u == 0 且快照为 Running/Other → READY`（可运行
   没抢到 CPU）、否则 `WAITING`。旧做法直接用快照会出现"vo 有 55 格 RUNNING，其中 32 格实测
   util < 0.1"的假象。
3. **时间轴用实测 dt 累加**，不用"格号 × 间隔"。采样抖动就不会把柱子画歪。
4. **无名线程合并**。mpv 里几十个线程没设名字（ffmpeg 的 slice 线程、GLib、NVIDIA 驱动起的），
   逐个画满屏反而看不清主线，合并成一条 `未命名线程 ×N`，柱子画该组**合计**占用率。

## 用法

```powershell
# mpv build-msys 需要 msys2 DLL
$env:PATH="C:\msys64\clang64\bin;C:\msys64\usr\bin;$env:PATH"
$py = "C:\software\Python312\python.exe"   # 必须显式路径，msys64 的 python 没有 matplotlib

cd tools\mpv_threadwatch
& $py watch.py -t 6 -i 10 --warmup 6 `
    -o out/threads.png --json out/threads.json --csv out/threads.csv --html out/threads.html `
    --title "阿哈PV 1080p" `
    -- E:\code\dlssg-vfi\mpv-src\build-msys\mpv.exe "E:\...\阿哈角色PV 1080p.mkv" `
       --vo=gpu-next --loop-file=inf --no-config --really-quiet
```

参数：

- `--pid` / `--process mpv.exe` / `-- <命令>`：三选一，最后一种会自己 Popen 拉起 mpv。
- `-t` 采样秒数，`-i` 采样间隔 ms（默认 10），`--state-period` 状态快照周期 ms。
- `--warmup N`：**先等 N 秒再采样**。不加的话 mpv 启动期约 2.6 s 的一次性开销会把占比完全带偏
  （见下节）。
- `--merge-anon`（默认开）/ `--no-merge-anon`。
- 产物：matplotlib 静态 PNG、单文件交互 HTML（滚轮缩放 / 拖动平移 / 双击复位 / 悬停看该格）、
  JSON、CSV。

## 桌面界面

```powershell
cd tools\mpv_threadwatch
& $py app\main.py                  # 打开窗口，在底部下拉框里选进程
& $py app\main.py --pid 12345      # 直接盯某个 pid
```

外壳是 PySide6（工具栏 / 进程下拉 / 启动并采样 / 导出），中间嵌一个 `QWebEngineView`
跑 `timeline.js` —— **和导出的静态 HTML 是同一份渲染代码**，所以界面与导出不会漂移。

- 数据通路：采样跑在 `QThread`（`SamplerThread`），每攒 3 格推一次增量；投递用
  `runJavaScript` 而不是 `QWebChannel`（后者每格一次往返，太重）。
- 增量只传**这一段**新增的 `dt` 和每线程 `u/s/w/c`，前端按绝对下标写入，随长度补 0；
  这样中途才出现的线程不会把已有泳道挤歪。
- 界面里还做了两件 CLI 没有的事：`_payload()` 先 `merge_anonymous()` 合并无名线程，
  再按"本段占用 ≥ 0.5%"过滤、最多保留 28 条，`meta` 行注明"另有 N 条线程占比过低未画"；
  泳道排序每 50 格才重排一次，避免实时刷新时泳道乱跳。
- 打点行画在**最上面**（实时调试时插件阶段比次要线程更值得看），CLI 的静态图里打点行在下面。
- 导出：PNG 是截窗口，HTML/JSON 从页面里 `JSON.stringify(Timeline.data())` 取回来再落盘。

## 可信度

- `verify.py` 用 `GetProcessTimes` 的进程 CPU 时间对照各线程之和：**4.772 s vs 4.766 s，比值
  1.001，PASS**（差值来自窗口两端的亚毫秒对齐；`cpu0` 必须在 `prepare()` 之后取，否则 TSC
  校准期间的 CPU 会被算进窗口，比值掉到 0.95）。
- `_selftest.py`（2 个自旋线程 + 4 ms 周期 ticker + 锁竞争）：两自旋线程各 2.56 s，并行度
  1.03~1.23 核，符合预期。
- 采样器自身开销已排除：用 Sampler 采一个纯 python 自旋进程 2 s，该进程仅 0.23 s / ctx 154。

## 实测得到的 mpv 结论

### 1. 启动期有一笔约 2.5 s 的固定 CPU 开销，与播放无关

所有构建（`.work/mpvnightly`、`dev/mpv`、`mpv-src/build-msys`，版本 v0.42.0-dev 的三个 commit）
都一样：`mpv --idle --vo=null --ao=null` 跑起来，t=2 s 时进程 CPU 已 2.02 s，t=4 s 到 2.66 s，
之后 4~20 s 完全持平 —— 启动后约 3 秒内烧掉 2.6 s，然后归零。

归因排除矩阵（每次记录 head 线程累计 CPU）：

| 变体 | pool-0 累计 |
|---|---|
| 默认 | 2.45 s |
| `--vo=null` | 2.40 s |
| `--hwdec=no` | 2.50 s |
| `--no-video` | 2.51 s |
| `--vo=null --ao=null` | 2.53 s |
| `--idle`（不加载文件） | 2.50~2.65 s |
| `--idle --load-scripts=no` | 2.52 s |
| `--idle --osd-font-provider=none` | 2.48 s |
| `--sub-auto=no` | 2.41 s |
| 自定义 `FONTCONFIG_FILE`（最小配置 / 空字体目录） | 2.43~3.2 s |
| `--force-window=no` | 2.78 s |
| `--gpu-api=d3d11` | 3.33 s |

→ 与解码、VO、音频、脚本、OSD、字幕自动加载、fontconfig 缓存全部无关；`mpv --version` 只 0.09 s
（不进入这条路径）。

**归属**：该线程名为 `pool-0`。字符串检索确认 `"pool-%d"` 只存在于
`C:\msys64\clang64\bin\libglib-2.0-0.dll`（相邻符号 `g_thread_pool_free_internal`），mpv.exe /
avcodec-63 / avformat-63 / avfilter-12 / libplacebo-387 / libass-9 都没有。GLib 的引入链（PE
导入表）是 `libass-9 → libharfbuzz-0 → libglib-2.0-0`（`libfontconfig-1` 不依赖 glib）。
所以 `pool-0` 是 GLib 的 `GThreadPool` 工作线程，mpv 通过 libass/harfbuzz 间接拉进来，
开销发生在首次深层初始化（最可能是 harfbuzz/libass 的字体子系统）。

**实践含义**：这是进程启动的一次性成本，不是每帧成本。采样必须加 `--warmup`（≥3 s），否则
一张 4~6 s 的图里它会占到 60~98%，把真实负载完全掩盖 —— 早期"pool-0 占 76%"就是这么来的。

### 2. 1080p HEVC 硬解播放几乎不吃 CPU

阿哈角色PV 1080p（`--warmup 6`，10 ms × 8 s）：**并行度均值只有 0.31 核**。
头号是 16 个 `av:hevc:dfN`，每个 0.12~0.17 s（约 6~7%），vo 0.15 s / ctx 1632，demux 0.03 s。
硬解把解码摊到 16 个 slice 线程上，每个都很轻。

### 3. 加 CPU 滤镜后并行度 2.6 倍，无名线程组 = lavfi scale 的切片线程

`--vf=scale=3840:2160:flags=lanczos`：并行度均值 **0.80 核**（约 2.6 倍）。但头部变成
`未命名线程 ×46`，合计 2.92 s（60.7%），峰值 1.90 核 —— 能看出"有东西在吃 CPU、且确实并行"，
但**看不出是哪个模块**。

**归属已确定：这批线程是 lavfi `scale` 的 libswscale 切片线程。** 三条证据：

1. `--vf=scale` 在 mpv 里没有原生滤镜（`filters/user_filters.c:85-109` 的 vf 列表里没有 scale，
   只有 `vf_format` / `vf_lavfi` / …；`filters/f_swscale.c` 的 `sws_filter.name` 是 `"swscale"`，
   而 `--vf=swscale=...` 会报未知滤镜）。`--vf=scale` 走的是 **libavfilter 桥**（`filters/f_lavfi.c`），
   即 ffmpeg 的 `scale` 滤镜。
2. `scale` 的 `threads` 选项直接线性控制线程数（阿哈 1080p → 4K lanczos，`--vo=null`）：

   | 参数 | 进程线程数 | 并行度均值 | 头部线程 |
   |---|---|---|---|
   | 无滤镜 | 38 | 0.30 核 | 16 个 `av:hevc:dfN` 各 0.08~0.11 s |
   | `threads=1` | 53 | 0.45 核 | 1 个无名线程 0.67 s（独占，单线程串行） |
   | `threads=4` | 56 | 0.53 核 | 4 个无名线程各 0.22~0.27 s |
   | `threads=16`（默认） | 68 | 0.83 核 | 16 个无名线程各 0.13~0.20 s |
   | `threads=24` | 76 | — | — |

   线程数恒等于 `52 + N`（多出的 14~15 个是 lavfi 图自身的开销，`--vf=lavfi=[null]` 也有）。
3. 线程入口地址全部落在 `ucrtbase.dll+0x2CD00`（MSVC CRT 的 thread start thunk），所以
   **入口地址这条路分不出来**——那是所有 std::thread / CRT 线程共用的入口。

→ 想定位到"哪个函数在吃 CPU"必须看调用栈，那是 WPA/ETW 或 Superluminal 的活，本工具不做。
本工具能做的是：**用开关对照法归属无名线程组**（加/不加某个滤镜、改某个 `threads=` 参数，
看哪一组的线程数与 CPU 跟着变），上表就是这么得出的。

顺带一条可用的调参结论：`--vf=scale` 默认按 CPU 核数开 16 个切片线程，但对 1080p→2160p
lanczos 这种每帧工作量，`threads=4` 已经能拿到 0.53/0.83 ≈ 64% 的并行收益，线程数却是 1/4。
机器上同时有别的活时，`--vf=scale=...:threads=4` 或更少更划算。

## 插件打点：把引擎内部阶段叠加到时间线

线程图能告诉你"某个无名线程吃了 2.65 s CPU"，但说不出它在跑哪一步。`vs-dlssg/src/vtrace.h`
提供了一条实时通道：插件把每个阶段的起止时刻写进命名管道 `\\.\pipe\mpv_threadwatch`，
`vgtrace.py` 收下来画在线程泳道下方。

### 通道设计

| 项 | 取值 |
|---|---|
| 开关 | 环境变量 `VDLSSG_TRACE`：空/`0` = 完全空操作（连 `QueryPerformanceCounter` 都不调）；`1` = 默认管道；含 `\` = 完整路径；其它 = `\\.\pipe\<名字>` |
| 时基 | `QueryPerformanceCounter` / `QueryPerformanceFrequency`。与 Python 的 `time.perf_counter_ns()` 是同一条时钟，只差常数偏移（`_clock_offset_ns()` 取 7 次采样中位数） |
| 行格式 | JSONL。`{"t":<QPC>,"tid":...,"cat":"vfg","name":"generate","d":<QPC 差>,"args":{...}}`，首行 meta `{"ph":"M","qpc_freq":...,"pid":...}` |
| 收端 | `CreateNamedPipeW` + 阻塞 `ConnectNamedPipe`；一段连接断开后回到等待，下一次播放还能接上 |
| 发送失败 | 关句柄、置 `INVALID_HANDLE_VALUE`，之后丢弃本段并每 250 ms 限速重连（最初只重试 20×10 ms 就永久放弃，导致对已运行进程收不到） |

`t` 和 `d` **都是 QPC 周期数，不是纳秒**（读端除以 `qpc_freq` 换算）。这一点最初搞错过，
自测里 5 条 3 ms 的事件全被读成 0.03 ms —— `_tracetest.py` 就是为守住这个换算写的。

### 埋的点

| 名字 | 位置 | 含义 |
|---|---|---|
| `pair` (RAII `Span`) | `fg_filter.cpp` 的 `getFrame()`，`arAllFramesReady` 之后到函数返回 | 一次 VS 请求的总时长，任何退出路径都会 emit |
| `scene` (`Span`) | `measureScene` 外面 | 切镜检测耗时，`Scene=0` 时不出现 |
| `generate` (`emit`) | `session->generate()` 前后 | 补帧引擎调用，args 里带 `eval_ms` / `upload_ms` / `readback_ms` / `gpu_ms` / `copy_ms` / `wall_ms` / `suppressed` / `scene_cut` |

注意 VFG 引擎只填 `eval_ms`，其余字段是 0（那是 NGX 路径才填的）。

### 实测（阿哈PV 1080p，VFG 2×，`--warmup 3`，5 s）

```
generate  212 次  中位 14.47 ms  p90 17.92 ms  合计 5.18 s  线程 24
pair      459 次  中位  0.14 ms  p90 18.92 ms  合计 5.68 s  线程 24
scene     229 次  中位  2.18 ms  p90  2.86 ms  合计 0.48 s  线程 24
并行度均值 1.02 核；未命名线程 ×72 占 51.9%（2.65 s）
```

三点结论：

1. **generate 是主要成本**，中位 14.5 ms，与 `MEMC_VFG_NV.vpy` 注释里"medium 档每张内插约
   3 ms"不符 —— 那是纯引擎时间，这里多出的是每条 CUDA lane 的同步与拷贝。
2. **pair 的中位只有 0.14 ms 而 p90 是 18.9 ms**：slot 0（源帧直通）几乎瞬时返回，slot 1 才是
   真正的补帧请求。图上 `pair` 那条泳道因此呈"一密一疏"的交替，不是采样抖动。
3. 24 条并发请求（`vapoursynth` 打出的 `using 24 concurrent requests`）把工作摊在 24 个 VS
   worker 线程上，这些线程全无名，所以线程图里是合并泳道；打点让它们各自的工作量第一次可见。
   第一个 generate 有 2023 ms 的离群值（发生在 warmup 期，`t` 为负），是引擎/CUDA lane 的
   首次初始化，与 pool-0 那笔 2.6 s 属同一类"启动一次性开销"。

### 踩过的坑（照抄会浪费时间）

- **`--no-config` 会让 `~~` 失效**。`~~/vs/MEMC_VFG_NV.vpy` 变成相对当前目录的
  `vs/MEMC_VFG_NV.vpy`，插件根本没加载，表现为"管道收不到任何数据"。修法：去掉 `--no-config`，
  或写成相对 `portable_config` 的 `vs/xxx.vpy` 并从该目录启动 mpv。
- **mpv 的 vf 参数里不能直接写 `E:\...`**：`:` 是参数分隔符，会报
  `The buffered-frames option must be an integer: /code/...`。`E\:/...` 转义在 vf 里也不认。
- **PowerShell 内联中文路径必炸**（"表达式或语句中包含意外的标记"），一律用 Python
  `subprocess.run(cmd_list)` 起进程。
- 管道必须在 mpv 启动前建好：`TracePipe.start()` 要放在 `Popen` 之前。插件侧改为惰性、
  每 250 ms 限速重连后，对已在运行的 mpv 开始采样也能接上，但启动前建好仍然最稳。
- **GUI 里打点行一度完全不出现**：最初是 `TracePipe` 在 `SamplerThread.run()` 里才建（太晚），
  提到 `MainWindow._ensure_tracer()` 后仍不通；真正的原因还是插件的 200 ms 单次重试。改成
  限速重连后立刻好了。

## 判定的瞬时事件：切镜与去重

`pair`/`scene`/`generate` 是"一段时间"，而插件里有两类**一次性判定**，占不满一格采样：

| 名字 | 位置 | args |
|---|---|---|
| `cut` | `fg_filter.cpp` 的 `if (decision.sceneCut)` 分支，在 `makeHold` 之前 | `n` `src` `slot` `by`（`ext`/`builtin`）`hog` `next` `prev` |
| `dup` | `if (decision.duplicate)` 分支，同样在拷贝之前 | `n` `src` `slot` `by`（`all`/`threshold`）`block_max` `all` |

两者都用 `vtrace::instant()` 发送（**没有 `d` 字段**）。这带来三个连锁改动：

1. `vgtrace.summary()` 给每条事件加 `"instant": d is None`，泳道级 `instant` 用
   `all(e["instant"] for e in ...)` 汇总 —— 注意不能用 `e["dur_ns"]`，out 里键名是 `dur_ms`。
2. `render.py` / `timeline.js` 把 instant 行从泳道区挪到曲线下方的**标记带**（16 px 高，
   `cut` 珊瑚色 `#f48771`、`dup` 米黄 `#d7ba7d`，竖线用 `Math.round(x)+0.5` 保证 1 px 不发虚）。
   悬停标记给判定依据：`cut` 显示 hog 距离与内外检测器来源，`dup` 显示 `block_max` 与是否"全部视为重复"。
3. `report()` 对 instant 行改印「（瞬时，画成标记带）」，不再印中位/合计（它们恒为 0）。

去重很常见（本片源 8 s 里 7 次），切镜则稀疏（同一段 7～19 次）。`--vf=vapoursynth=...:user-data=duplicate=1`
能把阈值设成"全算重复"，专门用来验证 `dup` 打点：实测 104 条，`block_max` 恒为 0。

## 时间轴的两种进度模式

工具栏「进度」下拉，机制不同：

| 模式 | 数据来源 | 行为 |
|---|---|---|
| 跟随最新（Chrome 式） | 无 | 视窗贴在最新采样点往右滚，播放/暂停都照常刷新 |
| 跟随 mpv 播放位置 | mpv JSON IPC 的 `time-pos` | 视窗跟着画面走，暂停即停 |
| 手动 | —— | 拖动/滚轮后自动进入 |

`mpvipc.py` 是一个最小 IPC 客户端：`observe_property` 订阅 `time-pos`/`pause`/`speed`/`duration`/`path`
（id 1–5），每条通知记下 `since = perf_counter()`。`timeline.js` 把它换成录像时间的公式是

```
wall = since_perf - t_start_ns          # 事件时间戳就是 perf_counter_ns 域
mediaToWall(pos) = 该 pos 附近两个锚点之间线性插值（越界用 a.wall + (pos-a.pos)*1000/speed）
```

锚点在每次 `setMedia()` 时压入（`[{pos, wall, speed}]`，最多 240 条），所以 seek 之后重新打锚点即可
继续跟随，不需要重启采样。

**踩坑**：`DEFAULT_PIPE` 一度也叫 `mpv-threadwatch`，和打点管道重名，mpv 报
`[ipc] Couldn't create first pipe instance: 0x800700e7`（名字被占用），IPC 完全不通。现在 IPC 用
`mpv-threadwatch-ipc`，两个管道分开。

## Windows 等待原因的局限

实测校准（`_waitcal.py`：sleep / Event.wait / 锁 / pipe read 五种场景）：
`sleep`、`Event.wait`、mutex 等待**全部**报 `Waiting + UserRequest(6)`，只有 pipe read 报
`Executive(0)`。即 `KWAIT_REASON` 在用户态同步上无法区分"等事件 / 等锁 / 等 IO"。
所以等待原因只做粗分（用户态同步 / 内核 IO / 已挂起），真正的区分靠占用率 + 上下文切换数。

## 已知限制

- 只支持 Windows（依赖 `NtQuerySystemInformation`、`QueryThreadCycleTime`）。
- 线程归属只到"DLL 类别"，不到函数（见上）。要定位到函数得看调用栈（WPA/ETW、Superluminal），
  本工具用"开关对照法"间接归属。
- 采样间隔 10 ms 是下限：再密会让 `QueryThreadCycleTime` 本身成为可观开销；短于 10 ms 的
  线程唤醒看不到（会表现为 util≈0 的 WAITING/READY 格）。
- 只有运行中才能采到状态；mpv 退出后 `pid` 失效。
- `render.py` 里合并泳道按自身峰值归一化画柱，视觉高度不等于绝对核数，读数看标签里的
  "峰值 X 核"。
- 早期 `_whois.py` 已废弃（`EnumProcessModulesEx` 缺 argtypes 会 OverflowError，
  `ntquery` 的 `StartAddress` 在 Win10/11 恒为 0）；可用版本是 `whois.py`（内部用
  `_whois3.py` 的 `NtQueryInformationThread(ThreadQuerySetWin32StartAddress=9)`）。
