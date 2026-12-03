# playkit 原生滤镜：异步取回与 OSD 超时提示

日期：2026-12-03
状态：已实现，720p / 4K 8× 实机验证通过
相关：`docs/mpv-native-filter-parallel-fetch-2026-12-02.md`、`docs/playkit-native-filter-integration.md`

## 1. 背景

滤镜原来的 `pk_process()` 在 `pk_ring_pop()` 里阻塞 `pk_bridge_wait()`，主线程等引擎 ticket 完成。
mpv 的解码线程虽然可以继续往前跑，但滤镜图的主线程被卡住，`pull` 下一帧、提交下一对都要等这次
推理结束。4K/8× 时每对 50–100 ms，解码和提交的 CPU 时间没有和 GPU 推理重叠。

mpv 的滤镜 API 不允许滤镜自己随便开线程去 `pull`（pin 是单帧队列，同一 parent tree 必须同线程），
但允许 `mp_filter_wakeup()` 从任意线程把图线程叫醒。因此采用「提交后立即返回 + 完成回调唤醒」：

```
filter thread:  pk_fill() 提交 ──> pk_ring_pop_ready()
                                      │ 未完成：arm watchdog, return
                                      ▼
DLL dispatch:   ticket Done ──> notify ──> mp_filter_wakeup(filter)
                                      │
filter thread:  pk_process() 重新进入 ──> poll 队首 ──> 取结果/输出
```

## 2. 改动

### 2.1 DLL 侧（`vs-dlssg`）

- `pk_abi.h`（两份，`mpv-src/video/filter` 与 `vs-dlssg/src` 必须逐字节一致）新增
  `typedef void (*vdlssg_wakeup_fn)(void* user);`。
- `dispatch.h/.cpp` 新增 `set_notify(cb, ud)`。`threadMain` 在槽位置为 `Done`、`SetEvent`、
  `notify_all` 之后，在锁外调用回调；回调不持有 dispatch 锁。
- `vfg_bridge.cpp`（vvfg）与 `bridge.cpp`（vdlssg）：
  - `Bridge` 增加 `wake_lock / wake_cb / wake_ud`；
  - 新增导出 `vdlssg_bridge_set_wakeup(handle, cb, ud)`（可选导出，旧滤镜不调用）；
  - `vdlssg_bridge_close` 先取 `wake_lock` 把回调置空，再停 dispatch，避免回调碰到已销毁的滤镜；
  - 打开 dispatcher 后 `set_notify(&bridge_wakeup, bridge)`。
- `bridge_pipeline.cpp`（vdlssg 的 open 路径）同样在 dispatcher `valid()` 后注册 notify。

### 2.2 滤镜侧（`mpv-src/video/filter`）

- `pk_bridge.c/h`：解析可选导出 `vdlssg_bridge_set_wakeup`；新增
  `pk_bridge_set_wakeup()`，DLL 没有该导出时返回 `PK_ERR_UNSUPPORTED`。
- `pk_ring.c/h`：新增 `pk_ring_pop_ready()`，与 `pk_ring_pop()` 共用后半段
  （status/frames_written 校验、切镜丢弃、`pk_slot_frame` 拷贝、trace、所有权移交），
  唯一区别是先用 `pk_bridge_poll()`；未完成返回 `PK_ERR_BUSY`。
- `vf_playkit.c`：
  - `priv` 增加 `async`、看门狗线程与 `mp_mutex/mp_cond`；
  - 桥打开后注册 `pk_wakeup_cb`（`mp_filter_wakeup(f)`），成功才置 `async`；
  - `pk_process()` 在 `async` 下用 `pk_ring_pop_ready()`，`PK_ERR_BUSY` 时武装 10 s 看门狗并返回；
  - 看门狗只负责在 deadline 唤醒图线程；是否超时由 `pk_process` 按代数（generation）判定，
    已经取到结果或已经为下一对重新武装的过期唤醒会被丢弃；
  - 超时走 `pk_timeout_drop()`：`MP_WARN` + OSD，取消在飞 ticket 并记入 zombie 列表，
    `pk_reap_zombies()` 在后续 `process()` 里 poll/result 回收 dispatcher 槽位；
    桥保持打开、不置 `bypass`，引擎恢复后下一对继续生成；
  - 不再打印/归类为 `device removed`；
  - `reset/destroy/bypass/close` 都会解除看门狗；destroy 顺序是「摘回调 → 停看门狗 → 关桥」。

### 2.3 OSD 提示

滤镜拿不到 `MPContext`，但 `mp_filter_find_stream_info(f)` 能拿到 `dr_vo`，进而拿到
`vo->input_ctx`。超时时执行：

```c
const char *cmd[] = {"show-text", "playkit: 帧生成超时（10 秒），已丢弃当前对", "3000", NULL};
mp_input_run_cmd(info->dr_vo->input_ctx, cmd);
```

`mp_input_run_cmd` 是线程安全的（加锁后入队，主循环执行），`show-text` 最终走
`player/osd.c` 的 `set_osd_msg()`。`MP_WARN` 保留作为控制台兜底。

## 3. 验证

统一命令（E:\code\dlssg-vfi）：

```
dev\mpv\mpv.com --no-config --vo=gpu-next --gpu-api=d3d11 --hwdec=d3d11va --ao=null ^
  --vf=playkit:dll=vs-plugins/vvfg.dll:proxy_dir=vs-plugins/vfg:multi=8 ^
  --frames=10 --msg-level=all=info,playkit=debug 测试数据\阿哈角~1.MKV
```

- 启动日志出现 `asynchronous result collection`（旧 DLL 则是 `blocking result collection`）。
- 4K 8×：`2 slots x (7 out)`、`max_multi=8`、`model tier: medium`；
  每对 `bridge pair` 60–102 ms（`gen` 42–52 ms），无超时、无 `device removed`，正常退出。
- 720p multi=2：每对 7–11 ms（首对 blit 约 40 ms），`source=8 generated=6 total=14`。
- 超时路径（临时把 `PK_WAIT_MS` 改成 1 ms 重编）：
  `[playkit] playkit: bridge timed out after 1 ms; dropping pair N`，随后帧继续输出
  （`frames out source=13 generated=2 total=15`），没有 `device removed`，也没有 `bypass`。
  正式值 10000 时超时提示为「10 秒」，只在引擎真正卡住/被占满时出现。
- 回归：`vdlssg.dll`（DLSS）720p multi=2 同样进入 `asynchronous result collection`，无错误。

## 4. 已知限制

- EOF/close 时在飞的最后一两对不会再输出（`pk_destroy` 直接 drop ring），生成帧数会比阻塞路径少 7 帧左右；
  播放中途不受影响。
- 超时不再永久旁路：只丢当前在飞的对，桥保持打开。代价是引擎调用本身不可中断，
  被 cancel 的 running ticket 仍占着 dispatcher 槽（容量 2）直到引擎返回；连续超时期间
  生成会暂停、只输出源帧，引擎恢复后自动接上。
- 引擎卡死时 `vdlssg_bridge_close` 仍可能等待 dispatch 线程；本次没有改 close 的等待策略。
- `set_wakeup` 是可选导出：只更新 mpv 而不更新 DLL 时，滤镜自动退回阻塞路径，不会坏。

## 5. 本地构建验证（2026-12-03）

`mpv-src` 在 `c084b26` 之后补了两个提交：

- `cf14bbf feat(playkit): 异步回收与超时丢对，ABI 5 设置下发`
- `d916710 fix(playkit): 跳过不存在的 version.dll，不再打印 error 126`

用 `python build_dev.py vsdlssg vs-aji --keep-stage --no-player --version 2026.12.03-localmpv2`
重编 mpv 与本地 DLL，产物：

| 包 | 大小 | SHA-256 |
|---|---|---|
| `mpv-playkit-pre-2026.12.03-localmpv2-windows-x64-vsdlssg.zip` | 612.5 MB | `312015f64e4d813fe97e225eab282fadc5f3d2f199b8c06fa22df4337cd8850f` |
| `mpv-playkit-pre-2026.12.03-localmpv2-windows-x64-vs-aji.zip` | 796.4 MB | `87e96929ccc5e16941b819365108bd499307ea04937ceb8f5d55146c58cb650a` |

`mpv.exe --version` 为 `v0.42.0-dev-gd916710bb-dirty`。VFG / DLSS 各跑 10 帧：
`bridge ABI 5 engine=3` / `engine=1`，均 `generated=5`；VFG/ANR 的
`version.dll not loaded (126)` 日志已消失。`BUILD_INFO.json` 的 `mpv.version` 仍记 lock 的
`2026.11.28-gc084b26`（`overridden: true`），以二进制 `--version` 为准。
