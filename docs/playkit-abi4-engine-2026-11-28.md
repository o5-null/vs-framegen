# playkit bridge ABI 4 —— 引擎侧实现记录（2026-11-28）

本文记录 `vs-dlssg` 侧把 bridge 从 ABI 3 升到 ABI 4 的最终形态、与设计文档的偏差、以及联调中定位并修复的一个既有崩溃。
设计权威文档：`docs/playkit-rewrite-design-2026-11-28.md`；ABI 头 `vs-dlssg/src/pk_abi.h` 与 `mpv-src/video/filter/pk_abi.h` 已冻结（两侧 SHA256 均为 `ABD744F93751C25661E1975491CEE722949FFD428F196E984C2CFEF15159C064`）。
最终产物：`vs-dlssg/bin/vdlssg.dll`，284160 字节，SHA256 `7ECD10B35827FF8DCB1AA307E363CCCCE989F8FE6A1006B40F65123CD08D975E`。

---

## 1. 最终形态

### 1.1 文件划分与行数

| 文件 | 行数 | 职责 |
|---|---|---|
| `vs-dlssg/src/bridge.cpp` | 405 | 17 个导出、ABI 3 兼容壳、参数翻译 |
| `vs-dlssg/src/bridge_internal.h` | 69 | `br::Bridge` 状态、caps/格式常量、内部函数声明 |
| `vs-dlssg/src/bridge_pipeline.cpp` | 390 | 校验、fence 缓存、open 实现、ticket 执行 |
| `vs-dlssg/src/dispatch.h` | 85 | `vdlssg::Dispatcher` 接口、`WorkItem`/`TicketResult` |
| `vs-dlssg/src/dispatch.cpp` | 233 | 单 dispatch 线程、FIFO、事件、cancel 三态、drain/close |
| `vs-dlssg/src/ngx_session.{h,cpp}` | 94 / 1980 | 新增 `device()/queue()/resetHistory()/releaseSharedResources()`、`release(keep)`、GPU 计时回填 |
| `vs-dlssg/src/d3d12_ctx.{h,cpp}` | 299 / 1600 | 新增 `Gpu::dropSharedResources()`（`d3d12_ctx.cpp:1418`） |

全部新增 `.cpp` 均 <500 行（"单文件 <500 行"硬约束），`build.bat:24` 的 vdlssg 源列表加入 `bridge_pipeline.cpp dispatch.cpp`。

### 1.2 十七个导出（`bridge.cpp`）

ABI 4（`bridge.cpp:43-240`）：

| 导出 | 行 | 语义（一句话） |
|---|---|---|
| `vdlssg_bridge_abi()` | 43 | 返回 4（旧滤镜的 `abi>=2` 判定仍成立）。 |
| `_query(want, caps, size)` | 45 | ABI 不匹配返回 `E_ABI`，但仍填 `caps->abi/struct_size`；caps 不足只写前 8 字节。 |
| `_open(desc, caps_out, err, cap)` | 58 | 校验 desc、按 LUID 选卡、`NgxSession::acquire`、建 `Bridge`+`Dispatcher(2)`；失败返回 NULL + UTF-8 错误文本。 |
| `_configure(h, in, out, err, cap)` | 67 | 同宽高同像素布局返回 0（只允许原地更新颜色编码）；改尺寸/格式返回 `E_UNSUPPORTED`。 |
| `_submit(h, in, &ticket, err, cap)` | 96 | 校验全部句柄与参数后只入队立即返回；队列满/排空中返回 `E_BUSY`。 |
| `_poll(h, ticket)` | 122 | 1 完成 / 0 未完成 / <0 错误；只读状态，不消费完成事件。 |
| `_wait(h, ticket, ms, err, cap)` | 127 | 等到 ticket 完成即返回 `VDLSSG_OK`；超时返回 `E_TIMEOUT` 且 ticket 与事件保留。 |
| `_result(h, ticket, res)` | 144 | 仅已完成可取（否则 `E_BUSY`），填 48 字节结果并返回 ticket 自身 status，取走即回收事件。 |
| `_cancel(h, ticket)` | 169 | 三态：未开始→墓碑 `E_CANCELLED` 并置事件；执行中→标记，结果改 `E_CANCELLED`；已完成→幂等 0。 |
| `_reset(h, err, cap)` | 174 | 排空 FIFO、等在执行的（5 s 上限）、清引擎配对历史、递增 stream、恢复提交；不销毁会话。 |
| `_stream(h, &id)` | 198 | 取新流号并推进内部 stream（不清历史，供切镜后强制重播种）。 |
| `_last_error(h)` | 206 | 最近一次失败文本；NULL 句柄返回 `""`。 |
| `_close(h)` | 211 | 幂等；释放共享资源→销毁会话→释放 dispatcher/fence 缓存；线程 5 s 不退则标 abandoned 并故意泄漏。 |

ABI 3 兼容壳（`bridge.cpp:274-441`）：

| 导出 | 行 | 语义 |
|---|---|---|
| `_create(luid_low, luid_high, w, h, bits, matrix, full_range, proxy_dir, err, cap)` | 274 | 合成 ABI 4 desc 后只调用一次 `_open`（兼容壳自行 open 并复用，禁止每对重开）。 |
| `_process(h, prev, cur, outs, out_count, multi_count, stats, err, cap)` | 317 | `++pair` → submit → wait(60 s) → result；成功返回 0，失败返回 1/2 并写 `VdlssgBridgeStats`。 |
| `_scene_cut(h, &diff)` | 430 | 返回上一对的切镜判定与 `cut_diff`。 |
| `_destroy(h)` | 440 | 等于 `_close`。 |

### 1.3 dispatch 线程模型（`dispatch.cpp`）

- 单个线程（`_beginthreadex`，`threadMain` @ `dispatch.cpp:88`），FIFO 容量 `max_outstanding`（caps 报 2），每 ticket 一个 auto-reset 事件（`submit` @ :129 创建）。
- `runGuarded`（:39）用 `__try/__except` 把引擎侧的 SEH 转成 `VDLSSG_E_ENGINE` + `"engine call raised a structured exception"`，线程不会被打死。
- `poll` @ :147 只查状态（不 Wait 事件），所以 poll 与 wait 可以混用且 poll 不消费完成信号。
- `result` @ :171 只在 Done 状态可读，读完 `CloseHandle(event)` 并从 `slots_` 移除，重复调用返回 `E_BUSY`。
- `cancel` @ :190：Queued 从 `pending_` 摘除并按三态语义写成 `E_CANCELLED` + `SetEvent`；Running 只置 `cancel_requested`，线程结束时结果改写为 `E_CANCELLED`（事件照常置位）；Done 幂等返回 0。
- `drain` @ :211（reset 用）：置 `draining_`（新 submit 直接 `E_BUSY`，不建事件）→ 丢弃 FIFO 中未开始的 → `cv_.wait_until` 等 `running_ == nullptr`，超时返回 `E_TIMEOUT`；`resume` @ :236 恢复。
- `close` @ :241：置 stop → 唤醒线程 → `WaitForSingleObject(thread, 5000)`；超时把 `abandoned_=true`，打印 `dispatch: abandoned`（`PLAYKIT_DEBUG=0x80`），**不 join、不 TerminateThread**，保留会话对象不释放。

### 1.4 共享 fence 的归属与降级

- fence 对象与 NT 句柄由滤镜创建和持有；bridge 只在 `ensure_fence`（`bridge_pipeline.cpp:227`）里按 `fence_handle` 缓存 `ID3D12Fence`（`OpenSharedHandle`）并记录已见最大值，要求 `fence_value` 严格递增，否则 `E_FORMAT`。
- 每个 ticket 在 `exec_ticket`（`bridge_pipeline.cpp:291`）里、**自己的输入拷贝/转换 pass 之前**执行 `queue->Wait(fence12, fence_value)`；等待失败按 `E_DEVICE_REMOVED` 上报。
- `_close` 只 `Release` 缓存的 fence，不 `CloseHandle`（句柄归滤镜）。
- 没有"降级成 `Flush`"的路径：ABI 4 `_submit` 要求 `flags & VDLSSG_IN_FENCE` 且 fence 合法；只有 ABI 3 兼容壳（老滤镜没有 fence）不要求 fence。

### 1.5 LUID 选卡

- `adapter_index_for_luid`（`bridge_pipeline.cpp:109`）用 `IDXGIFactory1::EnumAdapters1` + `AdapterLuid` 解析；`configure_cfg`（:63）设 `cfg.adapterAuto=false; cfg.adapterIndex=index`。
- `desc.adapter_index != 0xFFFFFFFF` 时直接用它，否则按 LUID；解析失败 `E_ADAPTER: no DXGI adapter matches the D3D11 device LUID`。
- 唯一例外（设计 §3.9 允许）：ABI 3 兼容壳收到 `luid_low==0 && luid_high==0` 时退回 `adapterAuto=true; adapterIndex=0`，进程内只告警一次 `playkit: bridge_create without LUID, falling back to auto adapter`；非零但解析不到仍 `E_ADAPTER`。

---

## 2. 接受的偏差 1–8

1. **输出句柄不校验 D3D12 Flags**
   设计（§3.5）：`OpenSharedHandle` 后要求 `D3D12_RESOURCE_DESC.Flags` 含 `ALLOW_RENDER_TARGET|ALLOW_UNORDERED_ACCESS`。
   实现：`check_out_handles`（`bridge_pipeline.cpp:18`）只严格校验 `Format/Width/Height`，并拒绝 `ALLOW_DEPTH_STENCIL`。
   原因：D3D11 创建的共享纹理在 D3D12 侧 `Flags` 恒为 `NONE`，照字面执行会拒绝所有合法输出。

2. **compat 分支放行 RGBA8 输出**
   设计：out 格式由 `configure` 声明，YUV（NV12/P010）为唯一支持。
   实现：`bridge_pipeline.cpp:40-41` `const bool legacy_rgba = bridge->compat && desc.Format == DXGI_FORMAT_R8G8B8A8_UNORM;`，ABI 4 路径不受影响。
   原因：老滤镜 `vf_playkit.c`（265df7e）把输出纹理固定建成 RGBA8（实测 `fmt=28`，声明 P010 为 `fmt=104`）；旧引擎从不校验输出格式，`Gpu::openSharedOutput`（`d3d12_ctx.cpp:969`）按真实 desc 走 RGBA8 分支。

3. **MultiFrameCount = multi-1**
   设计/上游：`docs/vdlssg-multiframe.md:12-16`（`multiFrameCount = m` 把 (prev,cur) 等分 m+1 段，index 1..m）、`docs/vdlssg-presets.md:59`（"For 4x, this is 3. For 2x, this is 1."）。
   实现：`exec_ticket`（`bridge_pipeline.cpp:321-331`）传 `mf_count = work.multi > 1 ? work.multi - 1 : 1`；ABI 4 的 `multi` 是"含 cur 的总帧数"。
   原因：原实现把 `multi` 直接当 MultiFrameCount，`multi=2` 会按 count=2/index=1 取 1/3 处画面（节奏错误）；老引擎 b9294b9 也是把滤镜传入的 `multi-1` 直接下传。

4. **close 销毁会话，reset 保活**
   设计（§3.8 / 行 589）：reset 不销毁会话与 NGX 上下文（冷启动 2.0 s vs 复用 13 ms）。
   实现：`_reset`（`bridge.cpp:174`）调 `NgxSession::resetHistory()`（`ngx_session.cpp:1728`，清 `lastPairIndex/lastPairValid/seededPairIndex/pairSeeded`）并递增 stream，**不销毁**；`_close`（`bridge.cpp:211`）先 `releaseSharedResources()` 再 `NgxSession::release(session, keep=false)`（`ngx_session.cpp:1702`，默认 `keep=true` 保住 VS 插件路径）。
   原因：见 §3 的退出期崩溃；`close` 是滤镜生命周期结束，不是 seek。

5. **`_open` 失败用 NULL + 文本**
   设计（§7）：失败降级表里以 `E_ENGINE` 表达。
   实现：`void*` 返回 NULL，错误写 UTF-8 文本（`desc is null or struct_size is too small`、`E_ADAPTER: ...`、`proxy version.dll not found in the plugin directory` 等）。
   原因：ABI 是 `void*`，没有错误码通道；错误码只能体现在 `_last_error`/文本上。

6. **`_wait` 只回答完成与否**
   设计（§3.11）：wait/poll 负责完成态，成败由 result 给。
   实现：完成返回 `VDLSSG_OK`，超时 `E_TIMEOUT`（ticket 与事件保留），ticket 自身 status 只在 `_result` 返回。
   原因：与设计一致，但与旧 dispatch 直接返回 status 的行为不同，滤镜侧需按 result 判成败。

7. **文件行数**
   设计（§2.5）预算 dispatch.h 60 / dispatch.cpp 250 / bridge.cpp 400；实际 85 / 233 / 405，另拆出 `bridge_internal.h`(69) 与 `bridge_pipeline.cpp`(390)。
   原因：守住"单文件 <500 行"，并把校验/执行从导出层分离。

8. **`VDLSSG_INLINE` 诊断开关**
   实现：`bridge.cpp:353-355`，置位时在调用线程直接 `br::exec_ticket`，绕过 dispatch 线程；默认不生效。
   原因：用于判定退出期崩溃是否与 dispatch 线程亲和性有关（结论：无关）。保留为诊断入口，不参与正常路径。

`PLAYKIT_DEBUG` 位：`0x40` 打印 open/exec/process/close 调试行（含 `luid=... adapter=...`），`0x80` 打印 `dispatch: abandoned`。

---

## 3. 退出期崩溃：已修复的老 bug

**现象**：老 `mpv.exe` + 老滤镜 + 引擎播放到一定对数后，进程在收尾阶段 `exit=0xC0000005`（`-1073741819`），WER dump 显示异常地址落在 `dlssg_sm86\backend\sm86_backend.dll+0x2b027`、被访问地址 `0x1ad375ab49f`；我们自己的 `_close` 日志（begin / dispatcher stopped / releasing session / session released / done）**已全部打印完**，崩溃发生在 bridge 返回之后、mpv 销毁 D3D11 设备阶段。

**二分（真跑）**：
- `git archive b9294b9 vs-dlssg/src` 原样导出到 `work/bisect2`，只改 build 脚本里的 SDK 绝对路径，编出的旧引擎：frames=16 exit=0，frames=40/80 崩 → **重写前就存在**。
- `VSFG_KEEP=0`（`fg_types.h` 的 `keepSessionAcrossFilters()`）→ frames=40 exit=0 → 与"跨滤镜保留 `NgxSession`"强相关。
- `VDLSSG_INLINE=1`（绕开 dispatch 线程）同样崩 → 与线程亲和性无关。
- frames=12（7 对）不崩、16（9 对）起崩，说明与累积打开的共享资源数量耦合。

**根因**：`_close` 之后仍保留 D3D12 设备 + NGX feature + 从宿主 D3D11 共享句柄打开的纹理；宿主随即销毁 D3D11 设备，proxy 后端在进程退出阶段访问了已失效的共享资源。

**修复**：
- `NgxSession::release(NgxSession*, bool keep = true)`（`ngx_session.h:43` / `ngx_session.cpp:1702`），`keep=false` 时立即 `delete`。
- 新增 `NgxSession::releaseSharedResources()`（`ngx_session.cpp:1737`）→ `Gpu::dropSharedResources()`（`d3d12_ctx.cpp:1418`）：`Signal`+等 fence 5 s 后清 `shareInputCache_/shareOutputCache_`、Reset 共享/中间纹理并回 COMMON。
- `bridge.cpp:234` 的 `_close` 调 `release(session, /*keep=*/false)`；`_reset` 仍只清历史、不销毁。

**修后结果**：frames=16 / 40 / 120 / 180 / 600 全部 `exit=0`；180 帧时 `convertOutput` 91 次（90 插帧 + 当前帧），600 帧 301 次。

---

## 4. `gpu_ms` / `evaluate_ms` 语义

填充位置：`ngx_session.cpp:2103-2104`（`result.evaluateMs = gpuEvalMs; result.gpuMs = gpuTotalMs;`），数据来源 `ngx_session.cpp:1646-1647`（每次 pass 后取 `gpu->timings()`）与 `:2066-2067`（按输出帧累加）。

- `evaluate_ms`：本 ticket 所有输出帧 **NGX 推理本身**的 GPU 时间之和（timestamp query mark(1)→mark(2)），单位毫秒。
- `gpu_ms`：同一批 pass 的**整段** GPU 时间之和（mark(0)→mark(3)，含颜色转换、推理、写回共享纹理），因此 `gpu_ms >= evaluate_ms`。
- 两者都是**整 ticket 累计值**，与 `wall_ms`（CPU 墙钟）同口径；单帧值 = 除以 `frames_written`。
- 不含 reset pass、也不含输入转换 pass（`recordConvertInput`）。
- 拿不到的量：没有单独的 CPU 提交/驱动开销、没有"每帧插值分项"；未填任何估算值。
- 实测样例（multi=2、outCount=1，`PLAYKIT_DEBUG=0x40`）：`wall=14.70 eval=1.25 gpu=1.27` … `wall=20.35 eval=3.12 gpu=3.14`。
- `suppressed` 取引擎 `GenerateResult.suppressed`，原样透传。

---

## 5. 已知残留与不覆盖项

- **ABI 4 真实共享纹理全链路未跑**：`_submit`/`_wait`/`_result` 在真实 P010 共享纹理上的出帧尚无滤镜调用方；已验证的是 `_open/_configure/_stream/_reset/_close`（真机 P010 1080p）与 ABI 3 兼容壳的真实出帧。
- `_create` 零 LUID 时退回 auto adapter 是一次性告警的已知降级（设计 §3.9 明确允许）。
- `work/abi4-mpv/vs-plugins/vdlssg_old.dll` 是联调时保留的**控制组**（旧发布插件，仅三个导出），不是产品产物，不要把它的行为当成本实现。
- `work/` 下的 `vdlssg2..9.dll` 副本已清理，只保留 `vdlssg.dll`（最终构建）与 `vdlssg_old.dll`（控制组）。
- 老滤镜路径下 `_create` 每次 open 一次并在 `_destroy` 关闭；seek 由滤镜重建 bridge 时会有一次冷启动，这是 ABI 3 兼容壳的既有行为（ABI 4 的 reset 保活不受影响）。

---

## 6. 如何验证

```bat
:: 1) 编译（四个 DLL，日志重定向，不要用管道）
cd /d E:\code\dlssg-vfi\vs-dlssg\src
build.bat > E:\code\dlssg-vfi\work\log\implA-build.log 2>&1
:: 期望 exit 0，日志含 [build] vdlssg / vxessfg / vvfg / vfsr4
```

```bat
:: 2) 导出（必须 17 个 vdlssg_bridge_*）
dumpbin /exports E:\code\dlssg-vfi\vs-dlssg\bin\vdlssg.dll
```

```bat
:: 3) ABI 4 冒烟（无 GPU、无真实帧）
cd /d E:\code\dlssg-vfi\work\implA
call C:\software\msvc\VC\Auxiliary\Build\vcvars64.bat
cl /nologo /W4 /std:c11 /utf-8 /I E:\code\dlssg-vfi\vs-dlssg\src abi4_smoke.c /Fe:abi4_smoke.exe
abi4_smoke.exe            :: 期望 RESULT OK，exit 0

:: 4) 真机 open（需要可用的 DLSS-G proxy 目录）
cl /nologo /std:c++17 /W4 /utf-8 /I E:\code\dlssg-vfi\vs-dlssg\src open_abi4.cpp dxgi.lib /Fe:open_abi4.exe
open_abi4.exe             :: 期望 RESULT OK：P010 1080p 会话、caps、configure、reset、close
```

```powershell
# 5) 老滤镜真实出帧（ABI 3 兼容壳）
cd E:\code\dlssg-vfi\work\abi4-mpv
$a = @('--no-config','--no-audio','--vo=gpu','--gpu-api=d3d11','--gpu-context=d3d11',
       '--hwdec=d3d11va',
       '--vf=playkit:multi=2:dll=vs-plugins/vdlssg.dll:proxy_dir=vs-plugins/dlss45',
       '--frames=180','..\..\测试数据\test_60fps.mp4')
$p = Start-Process .\mpv_old.exe -ArgumentList $a -NoNewWindow -Wait -PassThru `
       -RedirectStandardOutput ..\log\run.out -RedirectStandardError ..\log\run.err
$p.ExitCode                       # 期望 0
(Select-String ..\log\run.err -Pattern 'convertOutput share=').Count   # 180 帧约 91
```

环境坑：
- `cl` 必须在 vcvars64 环境里运行（PowerShell 直接调 `cl` 会报 `stdio.h: No such file`）；`/std:c11` 必需，否则 `pk_abi.h` 的 `_Static_assert` 不识别。
- 目标 DLL 被正在运行的 mpv 占用时 `Copy-Item -Force` 会失败（`The process cannot access the file`）；先确认占用进程结束，或换文件名测试，不要强杀他人进程。
- proxy 目录必须含 `version.dll`，否则 `_open` 失败于 `proxy version.dll not found in the plugin directory`。
