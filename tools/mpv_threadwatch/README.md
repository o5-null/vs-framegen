# mpv_threadwatch

采样 mpv 进程里**每个线程**的 CPU 占用率、运行状态和上下文切换，画成泳道时间线图
（静态 PNG + 单文件交互 HTML）。用途：看 mpv 到底把 CPU 花在哪些线程、并行度多少、
哪段时间在等。

完整背景与实测结论见 `docs/mpv-thread-timeline-tool-2026-11-29.md`。

## 快速开始

```powershell
$env:PATH="C:\msys64\clang64\bin;C:\msys64\usr\bin;$env:PATH"   # 若 mpv 来自 build-msys
$py = "C:\software\Python312\python.exe"

# 采一个已在跑的进程
& $py watch.py --process mpv.exe -t 8

# 自己拉起 mpv 并采样（-- 之后是完整命令）
& $py watch.py -t 6 -i 10 --warmup 6 -o out/a.png --html out/a.html `
    -- mpv.exe video.mkv --vo=gpu-next --no-config
```

产物：`out/a.png`（静态）、`out/a.html`（可缩放平移、悬停读数）、`a.json`、`a.csv`。

## 桌面界面

```powershell
& $py app/main.py                 # 打开窗口后在下拉框里选进程
& $py app/main.py --pid 12345     # 直接盯某个 pid
```

Qt 外壳（工具栏 / 进程下拉 / 启动并采样 / 导出）套一个 `QWebEngineView`，里面跑的
就是 `timeline.js` —— 和导出的静态 HTML 是**同一份渲染代码**，不会漂移。采样在
`QThread` 里跑、每 3 格推一次增量给页面（`runJavaScript`，不用 QWebChannel）。

界面上能做的事：

- 实时跟随最新（F5 开始 / Shift+F5 停止，窗宽 1–120 s，滚轮缩放、拖动平移、双击回跟随）
- 悬停任意一格：总体并行度、该线程 CPU% / 状态 / 等待原因 / 切换次数；打点行给本格命中的事件
- 导出 PNG（截窗口）、HTML（内嵌当前数据，可离线打开）、JSON
- 进程下拉按线程数排序，或直接在命令行框里写 `mpv.exe "x.mkv" ...` 由它拉起

**时间进度两种模式**（工具栏「进度」下拉）：

| 模式 | 行为 | 适合 |
|---|---|---|
| 跟随最新（Chrome 式） | 视窗一直贴在最新数据上往右滚，播放/暂停都照常刷 | 看"现在"在干什么、抓卡顿 |
| 跟随 mpv 播放位置 | 视窗跟着 mpv 的 `time-pos` 走，暂停时停住；只在这段视频有对应采样时才动 | 看某一秒画面当时发生了什么 |
| 手动 | 拖动/滚轮后自动进入，视窗不再动 | 回头细看某一段 |

"跟随 mpv 播放位置"需要 mpv 开启 JSON IPC：命令行里没写 `--input-ipc-server` 时
GUI 会自动追加 `--input-ipc-server=\\.\pipe\mpv-threadwatch-ipc`；盯一个**已经跑起来**的 mpv
则要它启动时带上这一项（注意它和打点管道 `\\.\pipe\mpv_threadwatch` 是两个不同的管道）。两种时间轴通过插件打点的锚点对齐，seek 会重新打锚点后继续跟随。

![桌面界面实拍](samples/gui_live.png)

上面这张是真实采集：1080p HEVC 硬解 + VFG 2x 补帧，8 s 窗宽、453 格 × 10 ms。顶部是总并行度
曲线（峰值 2.25 核、均值 1.00 核），下面是切镜/去重标记带（这一段的 6 次 `cut` 画成珊瑚色竖线，
本段没有出现 `dup`），再往下三行插件打点（`generate` 每次补帧 214 次中位 22.5 ms、`pair` 440 次
1.3 ms、`scene` 220 次 3.7 ms），然后是合并后的未命名线程（×6，5.63 s，峰值 2.93 核）、`vo`
（0.57 s，ctx 3454）和 VS 的 worker 线程。

## 参数

| 参数 | 说明 |
|---|---|
| `--pid N` / `--process mpv.exe` / `-- <命令>` | 监控对象三选一 |
| `-t` | 采样秒数（默认 8） |
| `-i` | 采样间隔 ms（默认 10） |
| `--warmup N` | 先等 N 秒再采样。**看播放负载必须加**，mpv 启动期有一次约 2.6 s 的固定开销 |
| `--state-period` | 状态/切换数快照周期 ms（默认 max(50, 5×间隔)） |
| `--merge-anon` / `--no-merge-anon` | 无名线程是否合并成一条泳道（默认合并） |
| `--trace-pipe NAME` / `--no-trace` | 接收插件打点的命名管道（默认 `mpv_threadwatch`；`--no-trace` 关闭） |
| `-o` `--json` `--csv` `--html` `--title` `--no-png` | 输出 |

## 插件打点（vs-dlssg 侧）

线程图只知道"某个无名线程吃了 CPU"，不知道它在跑哪一步。`vs-dlssg/src/vtrace.h` 让插件把
每个阶段（pair / scene / generate）的起止时间写进命名管道，watch.py 接到后画在线程泳道下方，
于是"这段时间这条线程在干什么"就对上了。

打点分两类：

- **区间**：`pair`（一次内部帧请求全程）、`scene`（场景/重复检测）、`generate`（推理+上传+回读）
  —— 画成泳道里的横条，带各自的耗时。
- **瞬时**：`cut`（切镜回退）、`dup`（去重回退）—— 是一次判定而不是一段时间，画在泳道上方
  单独的标记带里（竖线）。悬停能看到判定依据：`cut` 给 hog 距离与内外检测器来源，`dup` 给
  `block_max` 与是否"全部视为重复"。

```powershell
$env:VDLSSG_TRACE="1"      # 空或 0 = 完全空操作；也可以给管道名或完整 \\.\pipe\xxx
& $py watch.py -t 5 --warmup 3 -o out/a.png --html out/a.html `
    -- ..\mpv.exe video.mkv --vf=vapoursynth=~~/vs/MEMC_VFG_NV.vpy
```

要点：

- 管道必须在 mpv 启动**之前**建好；GUI 在窗口构造时就 `TracePipe().start()`，
  `watch.py` 在 `Popen` 之前建。
- 插件侧连接是惰性、可重试的（每 250 ms 试一次），所以对**已经在运行**的 mpv 开始采样也能接上；
  写失败会退回未连接继续重试，中途重启读端不用重开播放。
- 时间戳是 `QueryPerformanceCounter`，与 `time.perf_counter_ns()` 是同一条时钟，只差一个
  常数偏移（watch.py 启动时实测中位数）。
- `--no-config` 会让 `~~` 失效（变成相对当前目录的路径），此时要么把 `--vf` 写成相对
  `portable_config` 的 `vs/xxx.vpy` 并从该目录启动，要么别加 `--no-config`。

## 文件

| 文件 | 作用 |
|---|---|
| `sampler.py` | 采样核心：CPU 时间 + 状态快照 + 泳道推导 + 无名线程合并 |
| `ntquery.py` | `NtQuerySystemInformation(SystemProcessInformation)` 封装，一次拿全系统线程状态 |
| `timeline.js` | 时间线渲染器（canvas）：静态 HTML 与桌面 GUI 共用同一份 |
| `render.py` | matplotlib 静态泳道图 |
| `render_html.py` | 单文件交互 HTML（内联 `timeline.js`） |
| `app/main.py` | 桌面界面：Qt 外壳 + QWebEngineView + 采样线程 |
| `app/procs.py` | 进程枚举（psutil），按线程数排序 |
| `vgtrace.py` | 命名管道服务端：收插件 JSONL、按 QPC 换算成绝对时间、分组汇总 |
| `mpvipc.py` | mpv JSON IPC 客户端：`observe_property` 读 time-pos/pause/speed，供"跟随播放位置"用 |
| `_tracetest.py` | 自测：直接连自己的管道发样本，校验间隔/时长换算 |
| `_livetest.py` | 联调：起管道 + 拉起 mpv（带 VFG 插件与 IPC）+ 采一段，看 cut/dup 是否到齐 |
| `watch.py` | CLI |
| `whois.py` | 排查用：按 CPU 排序列出线程与其所属模块（入口地址 → 模块+偏移） |
| `verify.py` | 校验：各线程 CPU 之和 vs `GetProcessTimes` 进程 CPU |
| `_selftest.py` | 自测：自旋 / ticker / 锁竞争线程 |
| `_waitcal.py` | 校准：不同等待场景下 Windows 报的等待原因 |
| `_whois3.py` | `NtQueryInformationThread` 取真实入口地址（`whois.py` 依赖它） |

## 无名线程怎么归属

入口地址这条路不通（所有 `std::thread` 的入口都在 `ucrtbase.dll+0x2CD00` 这个 CRT thunk 上）。
可行的是**开关对照法**：改一个参数，看哪组线程的线程数和 CPU 跟着变。

例（已实测）：`--vf=scale` 的线程数恒为 `52 + threads`，`threads=1/4/16` 分别对应
53/56/68 个线程、0.45/0.53/0.83 核 → 那批无名线程就是 libavfilter `scale` 的 libswscale
切片线程。详见 `docs/mpv-thread-timeline-tool-2026-11-29.md` 第 3 节。

## 已知限制

- 仅 Windows。
- 线程归属只到 DLL 类别：无名 `std::thread` 的入口几乎全在 `ucrtbase.dll` 的同一个 thunk，
  要定位到函数得看调用栈（WPA / ETW）。
- Windows 的 `KWAIT_REASON` 区分不了用户态的"等事件 / 等锁"，只做粗分。
