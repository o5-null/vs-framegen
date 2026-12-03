# mpv_threadwatch 改版：以 VS 与原生滤镜为主轴的滤镜管线时间线

日期：2026-12-02

## 1. 为什么改

原来的 `tools/mpv_threadwatch` 是**按线程**看的：每个线程一条泳道，回答"mpv 把 CPU 花在哪
些线程"。但补帧链路的瓶颈不在线程占用，而在**一帧在管线里怎么走**：VS 脚本多久、VS 插件
多久、原生滤镜（`vf_playkit`）在主线程上喂数据和等引擎各花多久、GPU 和 PCIe 有没有满、
显存有没有爆。

用户要求（原话）：

> 这个调试器应该是注重 vs 和原生滤镜的 耗时 主线程等待时长 gpu占用 显存内存占用
> pcie传输和调度的，不要注重在 mpv 编解码，只显示编解码耗时就行，把 mpv 收到单泳道
> 就行，注重在 vs 和原生滤镜

随后追加的四条设计约束：

1. 原生滤镜不要旁路解析日志，改 **mpv 滤镜直连管道**打点；
2. **编解码放最上面**；
3. 允许**拖拽并记忆**不同类型泳道的位置；
4. 加开关允许**同一类型泳道合并**，合并后有多少条泳道就意味着有多少并行；
   GPU / 显存 / PCIe **做成普通泳道**（不做固定指标带）。

## 2. 版式

从上到下八个组，`编解码` 固定在最上面（默认顺序，拖过之后以拖动结果为准）：

| 组键 | 标题 | 内容 |
|---|---|---|
| `codec` | 编解码 | 一条泳道：帧间隔折线 + 编码器 / fps / 丢帧 |
| `vpy` | VS 脚本 | `cat=vpy` |
| `vfg` | VS 帧生成 | `cat=vfg`：`scene` / `pair` / `generate`（+ 瞬时 `cut` / `dup`） |
| `vsr` | VS 超分 | `cat=sr` |
| `native` | 原生滤镜 | `cat=pk`：`submit` / `wait` / `pop` / `emit` / `copy` |
| `other` | 其它打点 | 未认领的 `cat` |
| `metric` | GPU/显存/PCIe | SM%、显存带宽、NVENC、NVDEC、显存占用、PCIe 读/写、进程 CPU/内存/读写盘 |
| `thread` | 线程 | 旧视图：VS 内部线程占用柱 |

顶部两条固定元素：并行度曲线（线程占用之和，回答"是不是吃满了"）与标记带（`cut` / `dup`
这类瞬时判定）。标记带从原来的最顶移到了曲线下方、组之上，避免和刻度抢位置。

分组规则集中在 `tools/mpv_threadwatch/lanes_model.py`：

```python
GROUPS = [("codec","编解码"), ("vpy","VS 脚本"), ("vfg","VS 帧生成"), ("vsr","VS 超分"),
          ("native","原生滤镜"), ("other","其它打点"), ("metric","GPU/显存/PCIe"), ("thread","线程")]
CATEGORY = {"mpv":"codec", "vpy":"vpy", "vs":"vpy", "vapoursynth":"vpy",
            "vfg":"vfg", "sr":"vsr", "pk":"native",
            "gpu":"metric", "vram":"metric", "pcie":"metric"}
```

`group_of(cat, name)` 先看 name 有没有 `"pk/submit"` 这种前缀，再退回 cat。

## 3. 合并开关的语义（用户问的那句）

"合并后有多少条泳道意味着有多少并行吧？" —— 是，而且是这次实现的核心：

`build_trace(..., merge_parallel=True)` 把**同一组**里所有打点的区间拿去跑区间图着色
（`lanes_model._merge_parallel`）：互不重叠的事件落同一行，能分开的才新开一行。所以

- 原生滤镜组合并后恒为 1 条 → `vf_playkit` 确实是单线程串行（submit→wait→pop→emit）；
- 如果出现 2 条，说明第 N 对的 `wait` 与第 N+1 对的 `submit` 真的重叠了（`pipe=depth` 生效）；
- VS 帧生成组合并后出现 2 条 → 两个 `generate` 同时在飞。

合并行带 `parts`（按打点名分段），前端用 `PART_COLS` 固定配色，所以在一条泳道里仍能
分出 submit / wait / pop / emit 各占哪段。

## 4. 数据源

### 4.1 原生滤镜直接写管道（新增）

新建 `mpv-src/video/filter/pk_trace.{h,c}`，与 `vs-dlssg/src/vtrace.h` **同协议、同管道、
同 QPC 时钟**：

```json
{"t":<QPC ticks>,"tid":<线程号>,"cat":"pk","name":"pop","d":<ticks>,"args":{"pair":12,"wall_ms":15.0,"gpu_ms":11.0,...}}
{"ph":"M","qpc_freq":<频率>,"pid":<pid>}          // 连上后先发这一行
```

- 环境变量 `PLAYKIT_TRACE`：`1` → `\\.\pipe\mpv_threadwatch`；`\.\` 开头 → 全路径；
  其它 → `\\.\pipe\<名>`；未设或 `0` → 整个模块空操作（连时间戳都不取）。
- 惰性连接 + 250 ms 限速重试；写失败立即关句柄重连。管道在临界区里整行写出，多线程不交错。
- 打点位置：

| 文件:行 | 打点 | 内容 |
|---|---|---|
| `mpv-src/video/filter/vf_playkit.c:346` | `submit` | 两次 `CopySubresourceRegion` + fence Signal + 引擎 submit，args 带 `pair/slot/inflight` |
| `mpv-src/video/filter/pk_ring.c:139` | `wait` | `pk_bridge_wait(ticket, 2000)` —— **主线程纯等待** |
| `mpv-src/video/filter/vf_playkit.c:420` | `pop` | 整个 `pk_ring_pop`，args 带引擎自报的 `wall_ms/gpu_ms/eval_ms`、`frames/cut/out/inflight` |
| `mpv-src/video/filter/pk_ring.c:56` | `copy` | 结果纹理 → 呈现帧的全画面拷贝 |
| `mpv-src/video/filter/vf_playkit.c:442` | `emit` | `pk_out_emit` 入队 |
| `mpv-src/video/filter/pk_ring.c:170` | `done`（瞬时） | 一对帧 submit→pop 的总延迟 `lat_ms` |

`mpv-src/meson.build:1447` 已把 `video/filter/pk_trace.c` 加进 `d3d-hwaccel` 源列表。

### 4.2 编解码：一条泳道，只有节拍

mpv 的 IPC **不暴露单帧解码耗时**（`decoder-frame-drop-count` 只有丢帧数），所以编解码组
画的是 `1000/container-fps` 的帧间隔曲线，副标题给 `video-codec` 与 fps；真实解码负载去
指标组看 **NVDEC %**（`nvidia-smi dmon` 的 `dec` 列）。`mpvipc.py` 的订阅改成
`container-fps` / `video-codec` / `decoder-frame-drop-count`（不再拉整个 `video-params`）。

### 4.3 GPU / 显存 / PCIe / 进程

- `metrics_gpu.py`：后台跑 `nvidia-smi dmon -s umt -d N`（默认 1 s），按表头动态取列，
  `COLUMNS` 保留 `sm/mem/enc/dec/fb/rxpci/txpci` 七条；
- `metrics_win.py`：`GetProcessTimes` → 核数、`GetProcessMemoryInfo` → 工作集 MiB、
  `GetProcessIoCounters` → 读写 MB/s；
- 两者都以 `[[t_ms, 值], ...]` 的 track 形式进 `metric` 组，前端画折线，不与 10 ms 的
  采样格对齐（频率本来就不同）。

## 5. 界面行为

- 拖**组头**（`⋮⋮ 组名`）整组上下移动；拖左侧标签区的**行**在同类型内换序；
  其他位置拖动是平移时间轴。
- 顺序与合并开关记在 `localStorage`：`mpvtw.laneOrder` / `mpvtw.mergeParallel`。
- 工具栏新增 **同类合并** 勾选框（`QAction`，可勾选），切换时立刻重算一次打点行，
  不等下一个 0.2 s 周期。
- 打点表按组插入分组标题行，指标行混在自己组的下面，顺序与画布一致。
- 悬停：`pop` 显示 `对 N 槽 S wall W gpu G 主线程等 idle ms 帧 F 在飞 I`，
  `wait` 显示 `对 N ok`，`generate` 显示槽位与各段耗时。

## 6. 验证证据

| 检查 | 命令 | 结果 |
|---|---|---|
| JS 语法 | `node --check tools/mpv_threadwatch/timeline.js` | 通过（无输出） |
| Python 语法 | 对 `tools/mpv_threadwatch/**/*.py` 逐个 `ast.parse` | `py ok` |
| 模块导入 | `python -c "import main"`（含 PySide6/QtWebEngine） | `app ok` |
| CLI | `python tools/mpv_threadwatch/watch.py --help` | 出现 `--merge-parallel` / `--no-gpu` |
| 端到端打点链路 | `python tools/mpv_threadwatch/_e2e_trace.py` | `PASS`：53 个事件全部到齐，分组为 `vfg/cut`、`vfg/generate`、`native/{emit,pop,submit,wait}`，合并后原生滤镜 1 条、事件数不丢 |
| 版式冒烟 | `python tools/mpv_threadwatch/_smoke_lanes.py` + chromium headless 截图 | 编解码在最上、标记带在曲线下方、原生滤镜/指标/线程依次排列、表格按组分组 |
| mpv 侧语法 | `clang -fsyntax-only -std=c11 -DCOBJMACROS -include stdbool.h -Impv-src -Impv-src/build-msys ...` 对 `pk_trace.c` / `pk_ring.c` / `vf_playkit.c` | 三个文件均无输出（通过） |

> 语法检查要点：`ID3D11DeviceContext_CopySubresourceRegion` 这类 C 助手在 mingw 的
> `d3d11.h` 里被 `#ifdef COBJMACROS` 包住，`-fsyntax-only` 必须带 `-DCOBJMACROS`，
> 否则会报"undeclared function"（那是检查参数的问题，不是源码问题）。

## 7. 还没做的

1. **mpv 需要重编**（用户规则：长耗时编译不由代理执行）：

   ```bash
   cd mpv-src/build-msys && ninja
   ```

   编完确认 `pk_trace.o` 出现在 `video/filter/` 的构建产物里，并用
   `PLAYKIT_TRACE=1 mpv.exe ...` 验证打点能进管道。

2. VS 侧目前只有 `fg_filter.cpp` 有打点（`vfg`）。要在 "VS 脚本" 组看到内容，还需要
   `sr_session.cpp`（`cat=sr`）与 vpy 侧（`cat=vpy`）加打点；`_vpy_debug.py` 现在只写
   stderr，`[vpy-debug]` 那些行可以改成同时写管道。
3. mpv 若想给出**真正的**单帧解码耗时，得在 mpv 的 decoder / vd_lavc 里加打点
   （`cat=mpv`，name 如 `decode`），现在的帧间隔只是节拍。
4. `render.py`（matplotlib 静态图）仍是旧视图，没跟新的分组走；要看静态图请用
   `render_html.py` 导出的 HTML。
