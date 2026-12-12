# vs-fg 目录改名、源文件拆分与 R82 加载验证（2026-12-12 晚）

本轮完成三件事：包目录改名、超长源文件按职责拆分、架构与日志规范落地；随后在 VapourSynth
**R82** 的 mpv playkit 环境里做了两条链的加载与运行验证。

## 1. 目录改名 `vs-dlssg` → `vs-fg`

- `git mv` 保留历史（171 个文件记为 rename）。
- 路径引用更新 125 个文件：所有 `.bat/.ps1/.sh/.py/.vpy/.lua/.c/.cpp/.h/.conf/.json`、`.gitignore`、
  `AGENT.md`/`README.md`/`THIRD_PARTY_NOTICES.md`、`bench/`、`test/`、`tools/`、`vk-interop/`，
  以及包内 `vs-fg/docs/` 与 `vs-fg/README.md`。
- **未改**根 `docs/` 与 `archive/` 下的日期化实验记录（146 个文件）：它们是历史日志，改路径会失真。
- 验证：改名后 `build.bat` 全量 7 目标 exit 0，`bin/` 全部重链。
- 提交：`54c4357 refactor: vs-dlssg 目录改名为 vs-fg，同步代码/脚本/构建路径`
- 前置：工作区原有三份半成品（`fg_filter.cpp` kFeedAhead、`fg_props.cpp` HDR 色彩键、
  `vsgpu_pilot.cpp` 244 行试验）先单独提交为 `d760483`，避免混进改名提交。

## 2. 超长源文件拆分

拆分前 500 行以上的源文件共 17 个；本轮处理 5 个，全部机械搬运、零行为变化。

| 原文件 | 改前 | 改后 | 拆出 | 提交 |
|---|---|---|---|---|
| `ngx_session.cpp` | 2904 | 529 | `ngx_engine` 494 / `ngx_math` 335 / `ngx_color_io` 529 / `ngx_generate` 840 + 3 个私有头 | `9ec4efe` |
| `d3d12_ctx.cpp` | 2990 | 768 | `d3d12_ctx_yuv` 574 / `_sr` 641 / `_shared` 333 / `_resident` 383 / `d3d12_shaders` 453 | `37a9211` |
| `sr_session.cpp` | 772 | 678 | `sr_ini` 109 | `8345979` |
| `vfg_session.cpp` | 1354 | 1088 | `vfg_plugin_pin` 174（镜像 pin + IAT 补丁）/ `vfg_row_pack` 78 / `vfg_internal.h` | `76ee9c1` |
| `anr_vk_session.cpp` | 1331 | 1157 | `vk_device` 164（Vulkan 资源 + 半精度）/ `anr_vk_internal.h` | `749b319` |
| `ngx_generate.cpp` | 840 | 633 | `ngx_sr_bridge` 104 / `ngx_resident` 129 | `82d7585` |

去重：`expand10To`、`expand8RowTo16`、`unpackRgba4`、`loadRgba2`、`invert4`、`perspectiveRH`、`mul4`
七个函数此前在 `ngx_session.cpp` 与 `fg_io.cpp` 各一份且逐字节相同，现统一到 `color_pack.h` /
`mat4.h`；`fg_io.cpp` 929 → 775 行。顺带补了 `fgZeroMotion` 的漏提交实现（`7f7c475`，HEAD 实际链接不过）。

未拆并说明原因：

- `vfg_bridge_gpu.cpp` 1021：`initMeasure`/`measurePair` 直接读写文件内私有 `Gpu`（9 个成员）与
  `CuApi`、`Memcpy2D`、内嵌 HLSL，拆要先把 220 行私有类型整体上提，属改结构而非搬运，收益不抵风险。
- `vsgpu_pilot.cpp` 1353：Vulkan 分支的实验性 pilot，只由 `build_pilot.bat` 构建，按用户意见先不动。

等效性校验方式：拆分前备份与「所有新 TU + 新头」做去空行行多重集比对，只允许 `inline` 前缀、
默认参数从定义移到声明、以及确实改写过的注释三类差异；成员定义数不重不漏。三次校验的
剩余差异分别为 0 / 2 / 0 行（anrvk 的两行是 `VkMemoryPropertyFlags prefer = 0) {` 的默认参数迁移）。

## 3. 架构与日志规范

新增 `vs-fg/docs/architecture.md`：交付目标表、五层分层（宿主边界 / 会话 / GPU 阶段 / 运行时资源 /
基础）、会话统一接口、NGX 进程级租约、导入借用纪律、线程模型、一帧数据流、文件地图、修改守则。

新增 `vs-fg/docs/logging.md` + `vs-fg/src/fg_log.h`：插件唯一日志出口，实现 `AGENT.md`
「Logging (global)」的既有契约（`[tag] subject: key=value`、`error:` 只进 stderr、debug 走
`fg_debug_log.h` 的 `debug_stream()`）。本轮同时：

- 旧标签 `[dlssg]` / `[fg]` / `[free]` 全部改成注册标签 + `key=value` 形式；
- `anr_session.cpp` 的 `logLine()`、`fg_filter.cpp` 的逐帧计时行改走 `fglog`；
- `AGENT.md` 注册 `[vxessfg]`（此前 XeSS-FG 没有标签）并指向 `fg_log.h`；
- 剩余 `fprintf(stderr, ...)` 158 处列为债务，按文件逐个迁移（`spike_nvof.cpp` 19 处最多）。

提交：`697ad6b docs+log(vs-fg): 架构文档与统一日志出口`

## 4. R82 加载与运行验证

环境：`vk-interop/dev/mpv-playkit-resident`（mpv + Python 3.15 + VapourSynth **R82 / API R4.3**）。
部署：`vs-fg/bin` 的 `vdlssg/vxessfg/vvfg/vfsr4` 覆盖到该包的 `vs-plugins/`（20:15）。

### 4.1 Python 侧加载（四插件）

R82 的 python 绑定下逐个 `LoadPlugin` 并建节点：

| 插件 | 加载 | FrameGen 节点 |
|---|---|---|
| `vdlssg` | OK | OK（6 帧源 → 12 帧输出） |
| `vvfg` | OK | OK（6 → 12） |
| `vxessfg` | OK | 未建节点（同批加载通过） |
| `vfsr4` | OK | 未建节点（同批加载通过） |

### 4.2 mpv 播放（`vfg-longplay.ps1`，60 秒窗口）

| 链 | 存活 | 崩溃签名 | 输出帧率 |
|---|---|---|---|
| `MEMC_DLSSG_NV.vpy`（DLSS-G） | 是 | 无 | 源 FPS 90.5 / display 90.7 |
| `MEMC_VFG_NV.vpy`（VFG） | 是 | 无 | 源 FPS 89.6 / display 91.4 |

这一轮两条链走的是 **GPU 常驻路径**（vpy 里 `Resident = 2`）：日志里出现
`vapoursynth GPU path: chroma interleave ready (NV12 8 bit, 460800 bytes per frame)`，
`r82-dlssg.log` 中 `export plane` 23298 行、`imports live` 7766 行。按 30fps 源计，
显示帧率约 90fps，即 3× 生成在工作。

### 4.3 CPU 帧路径（需要数据传输的形态）

常驻路径不是用户实际跑的形态。把两份链复制成 `_r82_cpu_dlssg.vpy` /
`_r82_cpu_vfg.vpy`，只改 `Resident = 2` → `Resident = 0`（不驻留：VapourSynth 给 CPU 帧，
插件自己上传），同样跑 60 秒：

| 链 | 存活 | 崩溃签名 | `export plane` / `imports live` | FPS |
|---|---|---|---|---|
| `_r82_cpu_dlssg.vpy`（DLSS-G） | 是 | 无 | 0 / 0（确认为 CPU 帧） | 源 88.7 / display 87.4 |
| `_r82_cpu_vfg.vpy`（VFG） | 是 | 无 | 0 / 0（确认为 CPU 帧） | 源 89.6 / display 91.4 |

对照：同一媒体的常驻运行 `export plane` 为 23298 行，CPU 帧运行整份日志里一次都没有，
说明两轮确实走了不同路径。CPU 帧下仍维持约 3× 输出，加载与运行正常。

插件自己的 stderr（`Log = True` 的 `_r82_cpu_dlssg_log.vpy`，mpv 跑 45 秒后强杀）给出直接证据：

```
[vdlssg] core API 4.3, args: gpu err=1 index=0 auto=1 log=1 force8bit=0
[vdlssg] built-in detection on the CPU path: scene=0.120 cadence=0.005
[vdlssg] adapter 0 follows the proxy (last install record): LUID 0x158b0, NVIDIA GeForce RTX 3080
[vdlssg] GPU YUV readback: 8-bit packed, 1382400 bytes/frame
[vdlssg] frame: n=1 src=0/1 slot=1/2 eval_ms=43.69 up_ms=5.36 rb_ms=0.37 gpu_ms=46.92 cp_ms=0.81 wall_ms=82.94
```

即：CPU 帧进入、插件上传到 GPU 生成、再回读 8-bit packed 帧给 VS。455 行插件输出里没有任何
`error:` / `warn:`，逐帧计时行也已经是新的 `key=value` 格式（`fg_filter.cpp` 的改造生效）。

测试用的三个变体脚本留在 `portable_config/vs/` 下：`_r82_cpu_dlssg.vpy`、
`_r82_cpu_vfg.vpy`、`_r82_cpu_dlssg_log.vpy`（前两个 `Resident = 0`，第三个另加 `Log = True`）。

日志与摘要：`vk-interop/results/r82-dlssg.log`、`r82-vfg.log` 与同名 `.summary.txt`。

### 4.4 优雅退出时 0xC0000005：已定位到 NVIDIA 后端，不是本插件的指针错误

本机没有 `cdb`（仓库根 `cdb.zip` 是 0 字节空文件），改用进程内 first-chance VEH 抓栈
（`C:%TEMP%\opencode\probe_exit_av.py`）：装 handler → 建节点/取帧 → `os._exit` 前用
toolhelp 刷新模块表 → 把异常地址与 `RtlCaptureStackBackTrace` 的返回地址解析成 `模块+偏移`。

| 试验 | 退出码 | 结果 |
|---|---|---|
| 只建 `FrameGen` 节点，不取帧 | `0` | 干净 |
| 取 4 帧后 `os._exit(0)` | `0xC0000005` | 异常地址 = **`sm86_backend.dll+0x2b042`** |
| 取 4 帧 → ctypes 调 `_nvngx.dll!NVSDK_NGX_D3D12_Shutdown()`（返回 `0x1`）→ 退出 | `0` | 干净 |

`sm86_backend.dll` 是 NVIDIA 的 sm86 DLSS-G 后端（由 `_nvngx.dll` 懒加载），栈上是 ntdll 的
DLL detach 链（`ntdll+0xc3c75` → `ntdll+0x165dee`，即 `LdrpCallInitRoutine` 一类）。同一 DLL、
同一帧数，唯一的差别是 detach 之前有没有调用 `Shutdown`。

结论：**NGX 仍处于已初始化状态时进程直接退出，NVIDIA 后端在自己的 `DllMain(DETACH)` 里踩到失效
状态**。插件侧的"宿主正常释放滤镜"路径本来就会关：`bridge.cpp:262` 走
`NgxSession::release(bridge->session, /*keep=*/false)` → `NVSDK_NGX_D3D12_Shutdown1`。AV 只出现在
宿主**不释放节点就退出**的进程里（python 脚本正如此）。

在 `vdlssg.dll` 内部修不掉：`sm86_backend.dll` 比我们晚加载、因而**先** detach，我们的
`DllMain(DETACH)` / DLL 级 atexit 都在它之后，抢不到；要抢在 detach 之前只能给宿主 IAT 打
`ExitProcess` 钩子，收益不抵风险，不做。

**mpv 侧另有一层独立问题**，本轮实测：

| 命令（`--vo=null`，`--frames=30`） | 退出码 | 事件日志出错模块 |
|---|---|---|
| 纯 VS 链（不加载任何插件） | `0xC0000409` | `ucrtbase.dll+0xa527e` |
| DLSS-G 链（`MEMC_DLSSG_NV.vpy`） | `0xC0000005` | `ucrtbase.dll+0xee2bb` |
| VFG 链（`MEMC_VFG_NV.vpy`） | `0xC0000005` | `ucrtbase.dll+0xee2bb` |

`--end=8` 自然播完后 **90 秒不退出（挂死）**，日志停在 VO 释放阶段。

更关键的是**对照组**：`mpv.exe --no-config --vo=null --ao=null --frames=5 <media>` 同样
**25 秒不退出**；带 `portable_config` 的同一命令也挂死。即这个 mpv 构建（`2.0.0.0`）
在本机的退出路径本身就是坏的，与 vapoursynth、与我们的插件都无关。所以 **mpv 的退出码/挂死都不
能当作插件健康信号**；优雅退出只能靠 python + VEH 这类受控宿主来研究，而那条结论已经明确（见上表）。
长播验收继续用 `taskkill`，宿主侧这两条单独成项、不算插件缺陷。

## 5. 改用官方 mpv 构建复验（2026-12-12 21:15）〔宿主已被污染，结论以第 7 节为准〕

本机自编译的 `2.0.0.0` 构建连退出都是坏的（`--no-config --vo=null --ao=null --frames=5`
25 秒不退出），不能当验收宿主。改用 GitHub 上 shinchiro 的发行版：

- 版本：`mpv v0.42.0-269-gafd386480`（release `20261210`，libplacebo `v7.414.0`，静态链接 123 MB）
- 目录：`vk-interop/dev/mpv-github/`（复制 resident 包的 `portable_config`、`vs-plugins`、
  `libvapoursynth*.dll`、`vsscript.dll`、`portable.vs`，只把 `mpv.exe` 换成官方版）
- 运行脚本：`vk-interop/test/official-mpv-longplay.ps1`

### 5.1 退出行为对照

| 命令（`--vo=null --ao=null`） | 官方 mpv 结果 |
|---|---|
| `--no-config --frames=5` | 正常退出 |
| 纯 VS 链 `_t_plain.vpy` | 正常退出（stderr 有 `libc++abi: terminating`） |
| 最小插帧链 `_t_fg_min.vpy`（`LoadPlugin(vdlssg)` + `BlankClip` + `FrameGen(multi=2)`） | 正常退出 |
| k7sfunc 链 `_r82_cpu_dlssg.vpy` / `MEMC_DLSSG_NV.vpy` / `MEMC_VFG_NV.vpy` / `_r82_cpu_vfg.vpy` | **播完不退出**（`--end=8`、`--frames=60`、`--vo=null`、`--vo=gpu-next` 都复现） |

所以退出挂死**不是插件单独引起的**：不经过 k7sfunc 的最小链路在官方 mpv 下退出干净；
只在 k7sfunc 链收尾时卡住。现场特征是：

- mpv 日志停在 VO 收尾（`vo/gpu-next/libplacebo` 分配 slab 之后不再前进），没有 `Exiting...`
- 插件侧没有 `close:` 轨迹：`PLAYKIT_DEBUG=0x40` 打开后仍无 `close: begin`，说明
  `bridge->close()` 根本没被调用（滤镜没被释放）
- 输出帧计数在 15 s 与 18 s 两次采样都是 `n=740` 不再增长，stdout 出现
  `[vapoursynth] Returning black dummy frame with 0 duration`
- 纯 VS 链也会打印 `libc++abi: terminating`（VS/libc++ 卸载期 abort），与本插件无关

结论：退出挂死先按"k7sfunc + 本插件"的组合问题单列，不再算插件缺陷；官方 mpv 的退出码
可以当插件健康信号（与 4.4 的结论相反，4.4 针对的是本机自编译构建）。

## 6. 10 分钟长播（CPU 帧路径）〔当时宿主混装，长播结论对插件仍有效，退出行为见第 7 节〕

vpy 均为 `Resident = 0`（VS 交 CPU 帧、插件上传生成再回读），`--loop-file=inf`，4000:3000 窗口，
`--vo=gpu-next --gpu-api=vulkan --hwdec=auto`，跑满 600 秒后由脚本 `taskkill` 收尾。

| 链 | 存活 | 崩溃签名 | 插件 error/warn | 驱动/系统事件 | 帧率 | 中途事件 |
|---|---|---|---|---|---|---|
| `_r82_cpu_dlssg.vpy`（DLSS-G CPU） | 600 s 全程 | 无 | 0 行 | 无 nvlddmkm / Display / Kernel-Power | 90/90 稳定 | 324.4 s 文件播完（5:20）自动 loop，滤镜链重建（`initialized.` 共 3 次） |
| `_r82_cpu_vfg.vpy`（VFG CPU） | 600 s 全程 | 无 | 0 行 | 同上，无 | 90/90 稳定 | 323.8 s 同样 loop，`vapoursynth uninitialized. → initialized.` 一次 |

日志：`vk-interop/results/off-dlssg-cpu-600.*`、`off-vfg-cpu-600.*`（mpv 日志 5.6 万行/条）。

两点值得单独记：

- 扫描器报的唯一 `Abort` 命中是 libplacebo 的 `VK_KHR_shader_abort` 扩展名，非崩溃；
  `official-mpv-longplay.ps1` 的签名表已从 `Abort` 改为 `abort()`，避免再误报。
- 两条链都在同一进程里经历了"滤镜链销毁 → 重新初始化"：VFG 链路明确打印
  `vapoursynth uninitialized. → initialized.`，DLSS-G 链路在同一个进程里重建 NGX 链
  （`initialized.` 3 次）也没有触发 `Shutdown1 → Init` 的 `0xbad0000b`。也就是说
  `release(keep=false)` 与进程级租约在真实 host 的重启路径上都被走过一遍。


## 7. 修正：之前的"官方 mpv"其实不是官方 mpv

5 节、6 节的宿主被污染过，结论要按这一节重读：

- `vk-interop/dev/mpv-github/` 那份 `mpv.exe` 在装配时被 **resident 包的 3,360,256 字节自编译 mpv
  覆盖**（它是 `2.0.0.0 / v0.41.0-946-g6b89b839a-dirty`，事件日志里的出错程序也一直是这个名字）。
  所以"官方 mpv 退出干净 / k7sfunc 链退出挂死 / 官方 mpv 下 10 分钟长播通过"这三条，实际测的都是
  resident 包的那份自编译 mpv，不是 shinchiro 的发行版。
- 容器里残留了 resident 包的 `libc++.dll` / `libunwind.dll`，覆盖了官方 mpv 静态链接的 libc++；
  `libc++abi: terminating` 与 `0xC0000409`（`ucrtbase.dll+0xa527e` = abort 的 fail-fast）来自这层混装。

修正后的装配与结果（`mpv v0.42.0-269-gafd386480`，123,271,680 字节，从 `mpv-github.7z` 重新取出）：

| 组合（`--vo=null --frames=30`） | 退出码 |
|---|---|
| DLSS-G CPU 主线 `_r82_cpu_dlssg.vpy` | `0x0` |
| DLSS-G VK 互操作 `MEMC_DLSSG_NV.vpy` | `0x0` |
| VFG CPU 主线 `_r82_cpu_vfg.vpy` | `0x0` |
| VFG VK 互操作 `MEMC_VFG_NV.vpy` | `0x0` |
| DLSS-G CPU 主线 + `--vo=gpu-next` | `0x0` |

即：**换回真正的官方 mpv 后，k7sfunc 链播完能正常退出**（5.1 节那条"不退出"是伪影），
`libc++abi: terminating` 也不再出现。装配规则：官方 `mpv.exe`/`mpv.com` 必须最后放，之后不许再让
任何包镜像覆盖它；`.gitignore` 已挡掉整个 `vk-interop/dev/`。


## 8. 待办

1. ~~优雅退出 AV~~：已定位为宿主退出时 NGX 未关闭导致的 NVIDIA 后端 detach 崩溃（见 4.4），
   插件侧正常释放滤镜时已会关闭；宿主侧（mpv 的 `0xC0000409`/挂死）另行处理。
2. `fprintf(stderr, ...)` 158 处按文件迁到 `fglog`。
3. 5–10 分钟长播回归（本轮只跑了 60 秒窗口）。
4. `vfg_bridge_gpu.cpp` 若要拆，先抽出 `vfg_bridge_internal.h`（私有 `Gpu`/`CuApi` 上提）。