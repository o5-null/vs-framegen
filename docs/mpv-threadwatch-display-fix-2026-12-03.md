# threadwatch 显示修复（超框 / 空泳道 / 看不到 vfg 事件）

日期：2026-12-03
范围：`tools/mpv_threadwatch`（桌面端 + web 时间轴），以及本机 `dev/mpv` 插件副本。
原因结论按“用户截图里看到的三个现象”拆分，每条都给出验证方式。

## 现象

用户截图（1366×512 窗口）：

1. 顶部图例被右边缘裁掉，只剩“dup 去…”。
2. 只有「线程」组，列出一堆空白的 worker 行；vfg/编解码/VS 组全都不在。
3. 标记带为空，看不到 cut/dup；meta 显示“2406 格 × 10 ms = 155.48s”，
   但实际采样 155s / 2406 格 ≈ 64.6 ms/格，整段视图被压扁。

## 根因

### 1. 事件链路没数据（不是前端丢事件）

- `dev/mpv/vs-plugins/vxessfg.dll`（22:27）是上游 vs-framegen 发行版，**不含
  `mpv_threadwatch` 打点串**；本地 `vs-dlssg/bin`（22:53）才有。用户的 vpy 走
  xessfg，因此 vfg generate/pair/scene/cut/dup 一条都发不出来。
- `app/main.py` 的 `launch_and_sample()` 只用 `subprocess.Popen(argv)` 启动 mpv，
  没有把 `VDLSSG_TRACE=1` / `PLAYKIT_TRACE=1` 传进子进程。从 GUI 启动的 mpv
  即使插件带打点也不会连管道。
- 两处叠加 → 页面上没有 trace 组、没有标记带；metric 组同样没有数据时整组被跳过，
  用户只看到线程组。

### 2. “一堆空的 worker”有两层原因

- 后端 `SamplerThread._payload()` 每批只发当前段内占用 ≥0.5% 且总量前 28 的线程，
  **不发就等于已退出**；但 `web/model.js` 的 `TW.push` 只增不删，采样越久陈旧
  线程越多，全部变成空泳道。
- 进度选“跟随最新（Chrome 式）”时，`TW.applyPlayback` 在拿不到 mpv IPC 的
  `time-pos` 时直接 return，`applyFollow` 又因为 `S.follow=false` 不执行，视图
  停在整段 155s，所有柱子被压到亚像素 → 连活跃线程也看起来是空的。

### 3. meta 的“× 10 ms”是名义间隔

`SamplerThread` 只把构造参数（10ms）发给页面；实际 `Sampler.step` 间隔由
`dt_ms` 记录（实测 25–65ms）。指标折线还用 `s.samples * interval_ms` 当横坐标，
于是指标全挤在时间轴左侧。

### 4. 图例超框

`render_html.py` 的 header 是 `flex-wrap`，但 `.legend{margin-left:auto}` 自己
不换行、也没有 `max-width`；meta 文本也不允许断行。1366 宽时整行宽于视口，
图例右端被裁掉。

## 修改

### 桌面端 `app/main.py`

- 新增 `traceInfo` 信号与 `_on_trace_info`：状态栏直接显示“打点 N 条 pid … 坏行 …”、
  “打点管道未连接”或“已连接等待事件”，不再静默。
- `launch_and_sample()` 用 `env = os.environ.copy()`，对 `VDLSSG_TRACE`、
  `PLAYKIT_TRACE` 做 `setdefault("1")` 后再 `Popen(argv, env=env)`（用户已显式设
  0/2 时尊重原值）。
- `_emit_metrics` / `_codec_metric` 改用 `_wall_ms(s) = sum(dt_ms)` 作为时间轴，
  `ProcStats.step()` 的采样窗口也用两次指标之间的真实墙钟；CPU 占比不再被名义
  10ms 放大。

### 前端 `web/model.js`

- `TW.push` 给每条被后端带到的泳道记 `l._seen = D.samples`，并按实测格间隔
  `D.real_ms = totalMs / samples` 计算 `maxGap = max(20, ceil(keepMs / realMs))`，
  `keepMs = max(10000, spanMs * 1.5)`；超过 `maxGap` 没再出现的泳道直接删掉。
- 新增 `stepMs()`（真实格间隔，回退 `interval_ms`），视图最小窗宽、跟随窗宽都用它，
  不再假设 10ms/格。
- `TW.applyPlayback()` 拿不到 IPC 位置时退回 `follow`，不再停在整段全览。

### 前端 `web/draw.js`、`web/layout.js`

- meta 显示实测 `stepMs`（例如 26 ms），不再写死 10ms。
- `groupSeq` 把线程组永远排到最后：`groups:["thread","metric"]` 的旧设置不再让
  26 行线程占据首屏，vfg 组直接可见。

### 页面样式 `render_html.py`

- `.meta` 加 `min-width:0; overflow-wrap:anywhere`；
- `.legend` 加 `flex-wrap:wrap; justify-content:flex-end; row-gap:4px; max-width:100%`。

## 验证

真实链路（offscreen Qt + 真 mpv + 真 xessfg vpy，媒体 `media/sintel_trailer_1080p.mp4`）：

- 短测 90 格：trace 216 条，状态栏“打点 216 条 pid 16364 坏行 0”。
- 长测 510 格 / 13.18s：
  - `real_ms = 25.8`，`view = [3287, 13287]`（窗宽正好 10s 且跟随最新）；
  - 组顺序 `[metric(12 行折叠), vfg(3 行), thread(26 行)]`；
  - 标记 `cut ×1`、`dup ×34`；行名含 `vfg/generate`、`vfg/pair`、`vfg/scene`；
  - 1366 宽下图例 `right=1335 < innerWidth=1366`，`scrollWidth == innerWidth`。
- 窄窗 1366 / 1100 / 900：`documentElement.scrollWidth` 分别等于 1366 / 1100 / 900，
  900 宽时 header 自动换行（高度 41 → 73），图例右端 886，不再被裁。
- 截图：`C:\Users\benben\AppData\Local\Temp\opencode\live_long_window.png`
  （vfg 柱状行、cut/dup 标记带、未命名线程聚合行都有内容）。

## 遗留 / 待决定

1. `mpv-playkit/build/assemble.py:267` 的 `overlay_bridge_dlls()` 只用本机
   `vs-dlssg/bin` 覆盖 `vvfg.dll`、`vdlssg.dll`，不覆盖 `vxessfg.dll`、`vfsr4.dll`。
   dev 构建（`mpv-playkit-build.bat d`）后 xessfg/fsr4 会退回发行包里的上游版本，
   打点与切镜去重事件再次消失。是否把本地引擎 DLL 也纳入 overlay，需要产品决策：
   纳入 = 预览包发的是本地 fork 引擎；不纳入 = 只有桥版 DLL 带本地改动。
   本次为避免影响发布物，仅手工把四个 DLL 复制到 `dev/mpv/vs-plugins`。
2. 页面 JS 异常目前不会回传桌面端（`runJavaScript` 无回调），排查只能看
   Qt WebEngine 控制台；后续可加一个 `window.onerror` 上报。
