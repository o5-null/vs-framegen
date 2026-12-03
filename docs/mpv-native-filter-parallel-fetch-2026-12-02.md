# mpv 原生滤镜能不能并行取帧

2026-12-02。取证的源码是本地 fork `mpv-src`（`o5-null/mpv`，HEAD `4170d4c`
"vf_playkit: find engine and proxy under vs-plugins"）。这个版本已经没有旧的
`vf.h`/`vf->priv` 滤镜接口，全部走 `mp_filter` 图。

## 结论

**不能。** mpv 的 filter API 没有“一次请求 N 帧”的接口，也没有让同一个
filter graph 多线程跑的手段。一个图就是一条单线程、pull 驱动、串行 `process()`
的流水线，每次 `process()` 只处理一帧。

想在 mpv 里做帧级并发，只有三条合法路径：

| 路径 | 并发发生在哪 | 代表实现 |
| --- | --- | --- |
| 自写 async filter | 滤镜内部线程请求下游引擎，`mp_filter_wakeup` 唤回图线程 | `vf_vapoursynth` |
| 多张 filter graph + `mp_async_queue` | 两条线程各跑一张图，队列是唯一跨界通道 | 解码器 `dec_thread` |
| 单线程内的“提交/预取”流水线 | GPU 执行或下游计算重叠，取帧调用仍串行 | `vf_playkit`、`f_enhancement_pair` |

## 硬约束（源码）

1. **pin 是 1 帧队列。**
   `filters/filter.h:11-19`：`mp_pin` "Effectively, this is a 1-frame queue.
   The data flow rules have the goal to reduce the number of buffered frames"。
   一个输出 pin 上最多挂一帧，转瞬就被下游拿走。

2. **pull 冒泡，一次一帧。**
   `filters/filter.h:205-219`：从最后一个 filter 请求输出，请求逐级向上
   "bubble up"，每级 `process()` 处理一帧再交给下一级。没有批量请求的概念。

3. **同一棵 parent tree 必须同线程驱动。**
   `filters/filter_internal.h:123-124`："All filters in the same parent tree
   must be driven in the same thread (or be explicitly synchronized
   otherwise)." `filters/filter.h:229-235` 进一步说明：线程想自己跑滤镜就必须
   用**不同的 filter graph**，图之间只能用 `mp_async_queue` 这类异步助手连接，
   不能拿 pin 直接跨线程接。

4. **图循环不可重入。**
   `filters/filter.c:211-224`：`mp_filter_graph_run()` 只允许在 root 上调用，
   并且 `mp_assert(!r->filtering)` 明确禁止同一张图并发/重入；
   `filters/filter.c:230-267` 的驱动循环是一个单线程 while，逐个调用
   `process()`。所以在某个 filter 的 `process()` 里再去“拉第二帧”，上游根本
   没有机会运行。

5. **API 只有单帧语义。**
   `filters/filter.h:33-73`：`mp_pin_in_write()` / `mp_pin_out_request_data()` /
   `mp_pin_out_read()` 全部是单帧；而且 `read()` 取到帧后**不会**自动续请求
   （line 66-69），注释还特意说这是为了避免多余缓冲。没有 `request_frames(n)`。

## 三条合法路径

### A. 自写 async filter —— `vf_vapoursynth` 就是现成范例

- `video/filter/vf_vapoursynth.c:767-770`：`max_requests = concurrent-frames`，
  选项 `-1`（默认）时取 `av_cpu_count()`。日志会打印
  "using %d concurrent requests"。
- `video/filter/vf_vapoursynth.c:809-812`：`buffered-frames` 默认 4，
  `concurrent-frames` 默认 auto。
- `video/filter/vf_vapoursynth.c:429-443`：一次 `process()` 里对
  `out_frameno + n` 循环 `getFrameAsync()`，让 N 个请求同时在飞，然后立刻返回；
  完成帧由 `vs_frame_done`（line 265-321）在 VS 的工作线程回调，加锁写
  `requested[]`、`mp_cond_broadcast`、`mp_filter_wakeup(p->f)`。
- `mp_filter_wakeup()` 是显式线程安全的（`filters/filter.c:708-733`，
  `filters/filter.h:446,463-465`）：它只登记 pending，`process()` 仍然回到
  用户线程执行。
- 输入侧：`video/filter/vf_vapoursynth.c:643-644` 把 mpv 输入节点注册成
  `fmParallel`，允许 VS 回调并发调用 `infiltGetFrame`；该函数（line 449-534）
  用 mutex/cond 把并发取帧串行化，并在 `buffered-frames` 窗口内支持前向拉帧、
  超窗丢最老帧。
- 代价与边界写在 `DOCS/man/vf.rst:469-593`：mpv 是流式播放，滤镜只能按播放
  方向顺序取帧，不能乱序/seek；`concurrent-frames` 的实际并发还受解码喂帧速度
  和下游消费速度限制。

### B. 多张图 + `mp_async_queue`

`filters/f_async_queue.h:6-11` 说得很直接：filter graph 不能跨线程共用，所以
队列提供两个 filter（生产端/消费端），各自留在自己的线程。

现成例子是解码器：`filters/f_decoder_wrapper.c:1425-1472` 起独立 `dec_thread`
（`mp_thread_create` line 1469），两端用 `mp_async_queue` 连接，线程内跑
`mp_filter_graph_run(p->dec_root_filter)`（line 1228），队列容量可配
`max_bytes/max_samples/max_duration`（line 1190-1202）。

这条路能得到真正的帧级并行，但每张图仍是单线程串行取帧；并行度等于图的条数，
帧的顺序/同步要自己用队列语义保证。

### C. 单线程流水线 —— 不是并行取帧

`video/filter/vf_playkit.c:324-355` 的 `pk_fill` 在一个 `process()` 里连续
`submit` 非阻塞任务，直到环满；真正阻塞等 fence 的只有 `pk_ring_pop`
（line 357-444 的 `pk_process`）。环深度由 `pipe` 选项控制，上限
`PK_MAX_DEPTH = 4`（`video/filter/pk_device.h:22`，
`video/filter/vf_playkit.c:502-513`，默认 `{multi=2, pipe=2}`）。

`filters/f_enhancement_pair.h:24-25` 的 `MP_ENHANCEMENT_PAIR_QUEUE_MAX = 8`
是同类思路：在图线程内缓冲最多 8 帧供成对匹配。

两者重叠的是 GPU 执行和 fence 等待，**不是**取帧调用本身：pull 永远是一帧一帧，
只是提交完不必立刻等结果，可以先把下一帧拉进来。

## 对 VFG / playkit 的意义

- 在一个同步原生滤镜里“一次拿 8 帧、并行喂 N 路 VFG effect”做不到。能做的上限
  是：取一帧 → 非阻塞提交 → 再取下一帧，让引擎在后台跑。
- 要真并行，三条路按成本排序：
  1. 走 VapourSynth 侧：`concurrent-frames` 默认就是逻辑核数，VS 自己负责
     并行请求（瓶颈通常在解码喂帧和下游读取，不在请求侧）。
  2. 自写 async 原生滤镜：内部线程 + N 个在飞请求 + `mp_filter_wakeup`，
     参考 `vf_vapoursynth`。
  3. 多图 + `mp_async_queue`：把 N 路 effect 拆到 N 条线程/图上。
- 附带澄清：解码层确实有线程。`common/av_common.c:205-223`
  `mp_set_avcodec_threads()` 把 `avctx->thread_count` 设为逻辑核数 +1、上限 16，
  这是 libavcodec 的帧级解码并行；`f_decoder_wrapper.c` 还有独立的 `dec_thread`。
  但这些都是解码侧，滤镜链拿到的仍是有序帧流，取帧节奏不变。

## 证据索引

| 结论 | 位置 |
| --- | --- |
| pin = 1 帧队列 | `filters/filter.h:11-19` |
| pull 冒泡、逐帧 process | `filters/filter.h:205-219` |
| 同 parent tree 同线程 | `filters/filter_internal.h:123-124`、`filters/filter.h:229-235` |
| 图循环不可重入、串行 | `filters/filter.c:211-224`、`filters/filter.c:230-267` |
| 单帧 API、read 不续请求 | `filters/filter.h:33-73`（66-69） |
| async filter 规则 | `filters/filter.h:265-276`、`filters/filter.c:708-733` |
| VS 并发请求实现 | `video/filter/vf_vapoursynth.c:429-443`、`265-321`、`643-644` |
| 流式取帧限制（官方文档） | `DOCS/man/vf.rst:469-593` |
| 跨线程只能走队列 | `filters/f_async_queue.h:6-11`、`filters/f_decoder_wrapper.c:1425-1472` |
| playkit 非阻塞流水线 | `video/filter/vf_playkit.c:324-355`、`357-444`、`pk_device.h:22` |
| 解码线程配置 | `common/av_common.c:205-223` |
