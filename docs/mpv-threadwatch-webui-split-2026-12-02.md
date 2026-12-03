# 调试器前端解耦 + 拖拽/浮层/设置落盘（2026-12-02）

面向 `tools/mpv_threadwatch`。这一轮只动"怎么画、怎么点、设置存哪"，不动打点与
采样。上与下游的契约（`lanes_model.GROUPS`、管道 JSONL、`Timeline` 的方法名）
全部保持不变。

## 为什么改

`timeline.js` 单文件涨到 919 行，把数据模型、布局、三套绘制、交互、表格、
localStorage 混在一起：

- 改一处拖拽要翻半个文件；
- 拖拽是 `mousemove` 里直接改数组，抖、每动一格写一次盘，没有"松手才生效"；
- 悬停只有一行 `textContent`，看 `pop` 的 `wall/gpu/eval` 得自己数；
- 设置散在 `mpvtw.laneOrder` / `mpvtw.mergeParallel` 两个键，且 localStorage 对
  桌面端（`setHtml` + 假 URL）本来就不是可靠存储。

## 结构

`tools/mpv_threadwatch/web/`，每个文件是一个 IIFE、挂到 `window.TW`，
`MANIFEST` 逐行给拼接顺序：

| 文件 | 行数 | 职责 |
|---|---|---|
| `core.js` | 181 | 几何常量、配色、`TW.S` 共享状态、坐标换算、`edges`、`laneOf` |
| `model.js` | 372 | 数据与视图状态：`mount/live/push/setTrace/setMetrics/setMergeParallel/setOrder/data`、跟随/播放/媒体 |
| `layout.js` | 198 | 分组布局、行排序、命中计算、`commitGroupOrder/commitRowOrder/toggleCollapse` |
| `rows.js` | 140 | trace / metric / thread 三种泳道行绘制 |
| `draw.js` | 241 | 时间刻度、并行度曲线、标记带、组头、播放游标、拖拽覆盖层 |
| `hover.js` | 282 | 卡片浮层：命中判定、四类内容、视口翻转、延迟隐藏 |
| `tables.js` | 100 | 底部线程表 + 按组分段的打点表 |
| `persist.js` | 166 | 双后端设置：snapshot/normalize/apply/load/迁移/touch/flush |
| `interact.js` | 224 | 拖拽重排、平移、缩放、双击、悬停分发、Esc |
| `entry.js` | 34 | 装配 `window.Timeline` |

拼接由 `web/inline.py` 做（`scripts()` 用 `"\n;\n"` 连接，防 IIFE 漏分号）；
`render_html.timeline_source()` 按路径加载它，找不到**直接抛错**而不是退回旧文件 ——
静默降级会让导出页悄悄用另一份代码，画法就漂移了。

### 为什么不用 ES module

导出的 HTML 要能 `file://` 双击打开，`import` 在 file:// 下被同源策略拦；也不引
构建工具和 CDN。所以拆解方式是"多个 IIFE + 拼接"，等价于原来那一个 `<script>`。

## 交互

- **拖拽松手提交**：拖动只算目标位置并画插入线（2 px `#4ec9b0`，两端三角，跟手
  标签），`mouseup` 才改顺序；3 px 阈值区分点击与拖动；拖出画布或 `Esc` 取消
  （指示线变红、标签写"（松开取消）"）。折叠的组不参与拖拽。
- **组头**：`▾/▸`（点折叠）+ `⋮⋮`（拖动把手）+ 组名；三角做了加粗放大，10px
  普通字重在这底色上读不出开合。
- **折叠**：只影响画布，组头显示"（N 行已折叠）"；底部表格仍列全部行（折叠是
  视图操作，不该把数据藏起来）。
- **悬停卡片**：泳道（次数/中位/合计/本格/最近一条）、瞬时事件（时刻/帧号/来源
  + args 表）、指标（当前值/峰值/单位）、线程（累计/占比/切上下文/等待原因）。
  右下不够就翻转；离开 120 ms 才收起，指针可以移进卡片选字；`Esc` 关闭。
- 顺手修掉一处从没生效过的高亮：旧版 `g.fillStyle = grp === dragGroup` 是拿对象
  比组名，恒 false；现在真正给悬停行描 2 px 边。

## 设置落盘

| 场景 | 后端 | 位置 |
|---|---|---|
| 桌面 GUI | 页面置 `window.TW_BRIDGE = true`，改动只进内存 + 置脏 | `%APPDATA%\mpv_threadwatch\settings.json` |
| 静态导出页 | `localStorage` | 键 `mpvtw.settings` |

Python 侧（`app/main.py`）：`settings_path()` / `load_settings()` / `save_settings()`，
写盘是"临时文件 + `os.replace`"原子替换；`QTimer` 每 700 ms 调
`Timeline.flushSettings()`（`runJavaScript` 单向，由宿主拉，省掉 WebChannel），
关窗时把最近一次已知状态再写一遍（异步回调在 `closeEvent` 里等不到）。

schema（`version` 固定为 1）：

```json
{"version":1,"groups":["codec","vpy","..."],"order":{"trace":[],"metric":[]},
 "merge":false,"collapsed":[],"spanMs":10000,"progress":"live",
 "panel":{"detailDelayMs":120}}
```

旧的 `mpvtw.laneOrder` / `mpvtw.mergeParallel` 只在静态页读到即迁移进新键。

## 验证

| 项 | 命令 | 结果 |
|---|---|---|
| 每模块语法 | `node --check tools/mpv_threadwatch/web/*.js` | 全通过 |
| 拼接后语法 | MANIFEST 拼接 → `node --check` | 通过（拼接即验收条件） |
| 导出链路 | `python tools/mpv_threadwatch/_smoke_lanes.py` | `out/smoke.html` 119890 B，分组/打点/指标与改前一致 |
| 端到端打点 | `python tools/mpv_threadwatch/_e2e_trace.py` | PASS，合并后原生滤镜 1 行 |
| 桌面桥注入 | 在 `out/smoke.html` 上换 prelude 为 `TW_BRIDGE=true` + `TW_SETTINGS` | 无 JS 报错；`spanMs/collapsed/merge` 在 `mount` 时就生效（截图 `out/bridge_probe.png`：GPU 组显示"3 行已折叠"、meta 带"同类合并"） |
| 拖拽/取消/折叠 | `python tools/mpv_threadwatch/web/_preview.py`（`?drag=`/`?hover=`/`?collapsed=`） | `out/preview*.png`，DOM 探针 `out/dom_*.html` 逐项确认顺序变化与取消 |
| GUI 装配 | `tools/mpv_threadwatch/app/_gui_probe.py`（需 Qt 环境） | 见下 |

## 已知限制

- 折叠组里的行不能拖（行不在画布上）。
- 浮层没有 `max-height` + 内部滚动；args 特别多时卡片会很高，靠"可移入卡片"兜底。
- 拖回原位仍会 commit + touch 一次，产生一次无意义写盘（无视觉影响）。
- 触屏手势、canvas 的键盘导航未做（与旧版一致）。
- `render.py`（matplotlib 静态泳道图）仍是旧视图，没跟新分组。

## 还没编译的

- mpv 侧 `pk_trace.{h,c}` + `vf_playkit.c` / `pk_ring.c` 打点、VS 侧
  `sr_session.cpp` 的 `sr/sr`、`sr/readback` span 都只做了语法检查，未进正式构建：
  - mpv：`cd mpv-src/build-msys && ninja`
  - VS：`vs-dlssg/src/build.bat`（vdlssg / sront 两个 DLL 含 `sr_session.cpp`）
