# mpv_threadwatch

看 **滤镜管线** 一帧一帧把钱花在哪里：VS 脚本 / VS 插件的耗时、原生滤镜（vf_playkit）
的提交与等待、主线程被阻塞多久、GPU 利用率、显存与内存、PCIe 读写，以及 VS 内部线程
的占用。mpv 自身的编解码按用户要求收成**一条泳道**，只显示节拍（帧间隔）与编码器，
真正的解码负载去看指标组里的 NVDEC %。

完整背景见 `docs/mpv-thread-timeline-tool-2026-11-29.md`，本版改版记录见
`docs/mpv-threadwatch-filter-timeline-2026-12-02.md`。

## 版式

从上到下默认是八个组（顺序、组内泳道都可以拖）：

| 组 | 键 | 内容 |
|---|---|---|
| 编解码 | `codec` | 一条泳道：帧间隔折线（= 单帧节拍），副标题给编码器名、fps、丢帧数 |
| VS 脚本 | `vpy` | `cat=vpy` 的打点（VS 脚本 / 通用 VS 节点） |
| VS 帧生成 | `vfg` | `cat=vfg`：`scene`（场景判定）、`pair`（一次内部帧请求）、`generate`（推理+上传+回读） |
| VS 超分 | `vsr` | `cat=sr` |
| 原生滤镜 | `native` | `cat=pk`：`submit`、`wait`（**主线程阻塞点**）、`pop`、`emit`、`copy` |
| 其它打点 | `other` | 上面没认领的 `cat` |
| GPU/显存/PCIe | `metric` | SM%、显存带宽、NVENC、**NVDEC**、显存占用、PCIe 读/写、进程 CPU/内存/读写盘 |
| 线程 | `thread` | VS 内部线程的占用柱（旧视图保留） |

顶部另有两条与组无关的东西：**并行度曲线**（线程占用之和）和 **标记带**（`cut` / `dup`
这类瞬时判定，画成竖线，悬停给判定依据）。

## 两个拖拽维度 + 合并开关

- **组**：拖动组头（左边那条 `⋮⋮ 组名`）整块上下移动。
- **组内泳道**：在左侧标签区按下拖动，在同类型的行之间换序。
- 位置记在 `localStorage`（`mpvtw.laneOrder`），下次打开还是你排的样子；导出的 HTML
  用同一份代码，所以排好的顺序在导出页里也是对的。
- **同类合并**（工具栏勾选框，或 `--merge-parallel`）：把同一组里的所有打点按时间做
  区间着色，互不重叠的落同一行 —— 所以**合并后这一组有几条泳道，就说明同时有几路在跑**。
  `vf_playkit` 是单线程滤镜，合并后原生滤镜组应该恒为 1 条；如果出现 2 条，说明提交
  与上一对的等待真的重叠了（`pipe=depth` 起作用）。合并行按打点名分色，图例在悬停提示里。

## 数据从哪来

| 来源 | 进哪个组 | 说明 |
|---|---|---|
| `vs-dlssg/src/vtrace.h` 写的 `cat=vfg/vsr/vpy` 区间与瞬时 | `vfg`/`vsr`/`vpy` | 环境变量 `VDLSSG_TRACE` |
| `mpv-src/video/filter/pk_trace.c` 写的 `cat=pk` 区间与瞬时 | `native` | 环境变量 `PLAYKIT_TRACE` |
| mpv JSON IPC：`container-fps`、`video-codec`、`decoder-frame-drop-count` | `codec` | GUI 自动补 `--input-ipc-server` |
| `nvidia-smi dmon -s umt`（1 s 一行） | `metric` | 无 N 卡自动跳过 |
| `GetProcessTimes/IoCounters/GetProcessMemoryInfo` | `metric` | 跟随目标进程 |

两个插件打点走**同一个命名管道、同一份 JSONL、同一个 QPC 时钟**，所以 VS 与原生滤镜
的事件天然在同一条时间轴上（记录里带 `tid`，能区分线程）。

```powershell
$env:VDLSSG_TRACE="1"      # VS 插件侧打点
$env:PLAYKIT_TRACE="1"     # 原生滤镜打点
& $py watch.py -t 6 --warmup 4 -o out/a.png --html out/a.html `
    -- mpv.exe video.mkv --vf=vapoursynth=~~/vs/MEMC_VFG_NV.vpy
```

- 管道必须在 mpv 启动**之前**建好（GUI 在窗口构造时就开始监听，`watch.py` 在 `Popen` 之前）。
- 从 GUI「启动并采样」拉起 mpv 时，`launch_and_sample()` 会自动把上面两个变量补进子进程
  环境（已有值时尊重原值）；手动启动的 mpv 仍需自己设。
- 插件必须是带打点的本地构建：`vs-dlssg/bin` 里 `vxessfg/vfsr4/vvfg/vdlssg` 都含
  `mpv_threadwatch` 串；发行包里的上游 xessfg/fsr4 没有打点，换成它们会看不到 vfg 事件。
- 两边的连接都是惰性 + 250 ms 限速重试：对已经在跑的 mpv 开始采样也能接上，调试器中途
  重启也不用重开播放。
- 时间戳是 `QueryPerformanceCounter`，与 `time.perf_counter_ns()` 同一条时钟，只差常数偏移
  （启动时实测中位数）。

## 每段打点代表什么（原生滤镜）

`vf_playkit` 单线程跑，一次 `pk_process()` 依次是：

| 打点 | 区间含义 | 读法 |
|---|---|---|
| `submit` | 两次 `CopySubresourceRegion` + fence Signal + 引擎 submit | 主线程为"喂数据"付的钱，含 PCIe/拷贝 |
| `wait` | `pk_bridge_wait(ticket, 2000)` | **主线程纯等待**；这一条长 = 引擎跟不上，`wall-gpu` 的差就在这 |
| `pop` | `pk_ring_pop` 全程：wait + 取结果 + 拷出各帧 | args 里带引擎自报的 `wall_ms/gpu_ms/eval_ms`、`frames`、`cut`、`inflight` |
| `copy` | 结果纹理 → 可呈现帧的全画面拷贝 | 每帧一次，纯 GPU 提交 |
| `emit` | `pk_out_emit` 把帧送进队列 | 应该很短；长说明 outq 满了在打转 |
| `done`（瞬时） | 一对帧从 submit 到 pop 完成的总延迟 | `lat_ms`，看吞吐够不够一帧时间 |
| `cut` / `dup`（瞬时，VS 侧） | 切镜 / 去重判定 | 画在标记带里 |

## 参数

| 参数 | 说明 |
|---|---|
| `--pid N` / `--process mpv.exe` / `-- <命令>` | 监控对象三选一 |
| `-t` | 采样秒数（默认 8） |
| `-i` | 采样间隔 ms（默认 10） |
| `--warmup N` | 先等 N 秒再采样。**看播放负载必须加**，mpv 启动期有一次约 2.6 s 的固定开销 |
| `--state-period` | 状态/切换数快照周期 ms（默认 max(50, 5×间隔)） |
| `--merge-anon` / `--no-merge-anon` | 无名线程是否合并成一条泳道（默认合并） |
| `--trace-pipe NAME` / `--no-trace` | 打点管道名（默认 `mpv_threadwatch`） |
| `--merge-parallel` | 同组合并：行数 = 并行度 |
| `--no-gpu` | 不跑 `nvidia-smi dmon`（只留进程指标） |
| `-o` `--json` `--csv` `--html` `--title` `--no-png` | 输出 |

## 桌面界面

```powershell
& $py app/main.py                 # 打开就自动选上正在跑的 mpv
& $py app/main.py --pid 12345     # 直接盯某个 pid
```

目标进程下拉**只列 mpv**，显示成 `mpv[标题]`（标题取窗口文字，也就是正在播的
文件名；没窗口时退回命令行里的片子，再不行是 `mpv[pid N]`）。列表按"有窗口 →
线程多"排序，**默认自动选中第一个**；调试器先开、mpv 后开也能接上（没有 mpv 时
每 3 s 扫一次，找到就停）。

工具栏：F5 开始 / Shift+F5 停止、采样间隔 5–100 ms、窗宽 1–120 s、**同类合并**、
进度模式、导出 PNG/HTML/JSON。底部一行是 mpv 下拉 + 命令行启动（自动补
`--input-ipc-server`）。

进度三种模式：

| 模式 | 行为 | 适合 |
|---|---|---|
| 跟随最新（Chrome 式） | 视窗贴在最新数据上往右滚 | 看"现在"在干什么、抓卡顿 |
| 跟随 mpv 播放位置 | 视窗跟着 `time-pos`，暂停就停 | 看某一秒画面当时发生了什么 |
| 手动 | 拖动/滚轮后自动进入 | 回头细看某一段 |

![桌面界面实拍](samples/gui_live.png)

上面这张是旧版实拍（当时以线程泳道为主），新版把打点组放到上面、编解码压成一条、
指标组插在打点与线程之间；具体样式用 `python _smoke_lanes.py` 生成
`out/smoke.html` 直接看。

## 交互

- **拖拽重排**：拖组头（`⋮⋮` 那条）整组上下移动，拖左侧标签区的行在同类型内换序。
  拖动时画一条插入线，**松手才提交**；拖出画布或按 `Esc` 取消（指示线变红）。
  折叠起来的组没法拖（组内行不画）。
- **折叠**：点组头左侧的 `▾/▸` 收起整组，组头留一行"（N 行已折叠）"。折叠只影响
  画布，底部表格仍然列全部行。
- **悬停详情**：移到泳道/标记/指标行上弹出卡片（次数、中位、合计、最近一条、
  args 字段表）；靠近右下边缘会翻转，指针可以移进卡片里选字复制，离开 120 ms 后收起，`Esc` 立即关闭。
- 滚轮缩放、拖动平移、双击回到最新、锚定指针所在时刻 —— 与旧版一致。

## 设置存哪

| 场景 | 后端 | 位置 |
|---|---|---|
| 桌面 GUI | Python 每 700 ms 拉一次 `Timeline.flushSettings()` 写盘 | `%APPDATA%\mpv_threadwatch\settings.json`（临时文件 + `os.replace` 原子写） |
| 导出的静态 HTML | `localStorage` | 浏览器里，键 `mpvtw.settings` |

两者 schema 相同（`version/groups/order/merge/collapsed/spanMs/progress/panel`），
旧的 `mpvtw.laneOrder`、`mpvtw.mergeParallel` 读到就迁移进新键。桌面端不碰
localStorage：页面前置脚本置 `window.TW_BRIDGE = true` 并注入 `window.TW_SETTINGS`，
设置改动只进内存、置脏，等宿主来取。

## 文件

| 文件 | 作用 |
|---|---|
| `lanes_model.py` | 打点分组模型：`cat` → 组、排序、`merge_parallel` 区间着色合并 |
| `metrics_gpu.py` | `nvidia-smi dmon` 采样（SM/显存带宽/NVENC/NVDEC/显存占用/PCIe 读写） |
| `metrics_win.py` | 进程级 CPU / 内存 / 读写盘 |
| `metrics_rows.py` | 指标行（进程 / GPU / 编解码）的统一构造：GUI 与 CLI 共用 |
| `vgtrace.py` | 命名管道服务端：收两边插件的 JSONL、按 QPC 换算、按 name 汇总 |
| `mpvipc.py` | mpv JSON IPC：`container-fps`、`video-codec`、`decoder-frame-drop-count` |
| `sampler.py` | 线程采样核心（CPU 时间 + 状态快照 + 无名线程合并） |
| `ntquery.py` | `NtQuerySystemInformation` 封装，一次拿全系统线程状态 |
| `web/*.js` | 渲染器（canvas）：按 `web/MANIFEST` 顺序拼接，静态 HTML 与桌面 GUI 共用同一份 |
| `web/inline.py` | 拼接 MANIFEST 里的模块，给 `render_html` / GUI 内联 |
| `web/_preview.py` | 开发预览：假数据 + 可选 `?hover=` / `?drag=` 参数，出 `out/preview.html` |
| `render_html.py` | 单文件交互 HTML（内联拼好的渲染器） |
| `render.py` | matplotlib 静态泳道图（旧视图） |
| `app/main.py` | 桌面界面：Qt 外壳 + QWebEngineView + 采样线程 |
| `app/_gui_probe.py` | GUI 冒烟：真起窗口、等页面加载、校验 `Timeline` 的 18 个方法、截一张图 |
| `app/procs.py` | 只列 mpv 进程 + 窗口标题（`mpv[标题]`）；无窗口时退回命令行里的文件名 |
| `watch.py` | CLI |
| `_e2e_trace.py` | 端到端自测：模拟插件写管道 → 分组 → 出 HTML，断言事件数与分组 |
| `_smoke_lanes.py` | 版式冒烟：假数据直接渲一张图看布局 |
| `_tracetest.py` | 协议自测：校验间隔/时长换算 |
| `_livetest.py` | 联调：起管道 + 拉起 mpv（带 VFG 插件与 IPC）+ 采一段 |
| `whois.py` / `_whois3.py` | 排查用：线程入口地址 → 模块+偏移 |
| `verify.py` | 校验：各线程 CPU 之和 vs `GetProcessTimes` 进程 CPU |
| `_selftest.py` / `_waitcal.py` | 自测线程 / 校准等待原因 |

## 无名线程怎么归属

入口地址这条路不通（所有 `std::thread` 的入口都在 `ucrtbase.dll+0x2CD00` 这个 CRT thunk 上）。
可行的是**开关对照法**：改一个参数，看哪组线程的线程数和 CPU 跟着变。

例（已实测）：`--vf=scale` 的线程数恒为 `52 + threads`，`threads=1/4/16` 分别对应
53/56/68 个线程、0.45/0.53/0.83 核 → 那批无名线程就是 libavfilter `scale` 的 libswscale
切片线程。

## 已知限制

- 仅 Windows。
- **mpv 不暴露单帧解码耗时**：IPC 没有这个属性（`decoder-frame-drop-count` 只有丢帧数），
  所以编解码泳道画的是帧间隔（`1000/fps`）当节拍，真实解码负载看 NVDEC %。想要真正的
  解码耗时得开 mpv 的 `--stats` 或改 mpv 源码打点。
- `nvidia-smi dmon` 最快 100 ms 一行，默认 1 s；指标曲线的时间分辨率就是这个量级。
- 线程归属只到 DLL 类别：无名 `std::thread` 的入口几乎全在 `ucrtbase.dll` 的同一个 thunk，
  要定位到函数得看调用栈（WPA / ETW）。
- Windows 的 `KWAIT_REASON` 区分不了用户态的"等事件 / 等锁"，只做粗分。
