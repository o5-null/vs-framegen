# vs-fg 架构说明

本文是 `vs-fg` 插件包的结构性说明：分层、模块边界、生命周期契约、线程模型、错误与日志约定，
以及"新代码该放在哪一层"的判据。模块内部实现细节留在各文件头注释里，这里只写跨模块的约定。

维护约定：改动模块边界、所有权或线程模型时同步更新本文；只改实现细节不用改。

---

## 1. 交付物与构建目标

一次 `build.bat` 产出 7 个 DLL，分别对应不同的引擎与宿主入口。它们共用同一批源文件，靠宏选择引擎。

| 目标 | 引擎宏 | 用途 | 常驻路径 |
|---|---|---|---|
| `vdlssg` | `FG_PLUGIN_VDLSSG` | DLSS-G 插帧（含 DLSS-SR 协同） | 是（`/DFG_RESIDENT_BUILD`，带 `dlssg_gpu`） |
| `vdlssg`（第二次链接） | 同上 | 非常驻的 VS 纯滤镜形态 | 否 |
| `vxessfg` | `FG_PLUGIN_VXESSFG` | XeSS-FG 插帧 | 是/否各一次 |
| `vvfg` | `FG_PLUGIN_VVFG` | 自有 VFG 引擎（Vulkan/CUDA 转换 + 自有插帧） | 是/否各一次 |
| `vlsfg` | `FG_PLUGIN_VLSFG` | Lossless Scaling LSFG 3.1（Vulkan compute 管线） | 是/否各一次 |
| `vfsr4` | `FG_PLUGIN_VFSR4` | FSR4 超分（Vulkan） | 否 |
| `vanr` | `FG_PLUGIN_VANR` | ANR 插帧（D3D12 路径，NVOF 光流） | 否 |
| `vanrvk` | `FG_PLUGIN_VANRVK` | ANR 插帧（Vulkan 路径） | 否 |
| `sront` | `FG_PLUGIN_VDLSSG` + `FG_SR_ONLY` | 只做 DLSS-SR 的探针/测试入口 | 否 |

宏的作用域：`FG_PLUGIN_*` 决定 `fg_create.cpp` 暴露哪个滤镜与默认参数；`FG_RESIDENT_BUILD`
决定是否把 GPU 常驻链路（`*_gpu_filter.cpp`、`dispatch.cpp`、`bridge*.cpp`）链进来。

## 2. 分层

调用方向只能自上而下；下层不得 include 上层。

```
宿主（mpv vf_vapoursynth / vspipe / 播放器 playkit）
│
├── 宿主边界层（common/）
│   ├ fg_create / fg_filter / fg_pair / fg_props / fg_scene   VS 节点：创建、getFrame、帧对取用与判定、帧属性、场景测量
│   ├ fg_schedule                                    CPU/GPU 共用的帧调度：节奏组解析、取帧窗口、repeat/hold 帧、输出收尾、cut/dup trace
│   ├ bridge / bridge_pipeline / dispatch            playkit ABI4：C ABI、常驻线程、ticket 队列
│   └ frame_gen                                      滤镜实例与参数的公共外壳
│
├── 会话层（engines/<引擎>/，每个引擎一个会话类，负责"这一次播放怎么用引擎"）
│   ├ VfgSession        自有 VFG：D3D11/D3D12 输入 → CUDA 转换 → 自有插帧引擎
│   ├ AnrSession        ANR（D3D12）：NVOF 光流 + 引擎 D3D12 资源
│   ├ AnrVkSession      ANR（Vulkan）：instance/device/内存全自管
│   ├ NgxSession        DLSS-G：帧生成 + 可选 DLSS-SR（经 SrSession）
│   ├ SrSession         DLSS-SR：独立的 NGX feature，与 NgxSession 共用进程租约
│   └ Fsr4Session       FSR4：Vulkan 上下文 + 引擎资源
│
├── GPU 阶段层（gpu/，不关心宿主，只关心资源与队列）
│   ├ gpu_stage                             StageBase：上下文/流/时间线、导入借用与延迟归还、输出发布、D2D 拷贝
│   ├ gpu_filter                            GPU 驻留调度（requestResidentFrames / fetchPairForExport / holdResidentFrame）
│   ├ vsgpu_cu                             CUDA 内核与显存导入/借用
│   ├ d3d12_ctx::Gpu                       D3D12 设备/队列/围栏/纹理/探针（含 YUV、SR、共享、常驻四组成员）
│   ├ vfg_gpu / vfg_gpu_stage              自有 VFG 的 D3D12→CUDA 阶段
│   ├ dlssg_gpu / dlssg_gpu_stage          DLSS-G 的 D3D12→CUDA 阶段
│   ├ fsr4_gpu / fsr4_vk / fsr4_vk_device  FSR4 的 Vulkan 资源与命令
│   └ nvof/、flow/                          光流：NVOF 与 CUDA 两条后端
│
├── 运行时资源层
│   ├ ngx_lease        NGX 的进程级生命周期（Init/Shutdown 只能一次）、引擎槽位占用
│   └ dispatch         常驻线程与 FIFO（ABI4 的唯一引擎调用线程）
│
└── 基础层
    fg_types / yuv / color_pack / mat4 / row_pool / transfer / fg_log / vtrace
```

判据：

- **只碰一个引擎、又需要跨帧状态** → 会话层。
- **只碰资源、不读配置** → GPU 阶段层。
- **纯函数/无状态** → 基础层（`color_pack.h`、`mat4.h` 这类头文件，必须 `inline`）。
- **宿主协议（帧、属性、C ABI）** → 宿主边界层，不得反向被下层 include。

## 3. 生命周期契约

### 3.1 会话的统一接口

所有会话类保持同一形状，宿主层因此不需要按引擎分支：

| 成员 | 语义 |
|---|---|
| `static X* acquire(const Config&, std::string& error, ...)` | 取会话；内部做进程级单例/引用计数，失败返回 nullptr 并写 error |
| `static void release(X*, bool keep)` | 归还；`keep=true` 表示跨 seek 保留（下次 acquire 命中同一实例） |
| `bool generate(...)` | 生成一对之间的帧；失败返回 false，error 里是用户可读原因 |
| `void resetHistory()` | 丢弃跨帧历史（seek、场景切换、参数变更后调用） |
| `uint64_t newStream()` | 分配一次流式编号，用于给引擎区分"同一次播放" |
| `uint32_t width() / height()` | 会话使用的目标尺寸 |
| `void* device() / queue()` | 供宿主判断能否零拷贝；不支持的引擎返回 nullptr |

新增引擎时：照抄这张表，**不要**给某个会话加只有它才需要的公开成员；那类能力放在 GPU 阶段层。

### 3.2 单例与引用计数

会话的进程级单例由各 `*.cpp` 自己的 `g_session` / `g_refCount` 维护，并在 `*_impl.h` 里暴露
`extern std::mutex g_lock` 供各 TU 共用。规则：

- `acquire`/`release`/`generate` 全部持 `g_lock`（VapourSynth 会多线程调 `getFrame`）。
- `release(keep=true)` 只减引用计数，不销毁 GPU 资源；计数归零才真正 shutdown。
- 单例的键是"设备 + 尺寸 + 引擎 + 关键参数"；不匹配时旧实例先 shutdown。
- **换参数就重建，不拒绝**（2026-12-12 的约定）：键不匹配时宿主的正确动作是拆掉旧会话、
  按新参数重新 `acquire`，而不是返回 "restart with a single preset" / "only one source size ...
  per process is supported" 这类要求重启进程的 error。重建顺序固定：
  `SrSession::release` → `NgxSession` 析构（feature → params → capabilities → `ngxLeaseRelease`
  → `Gpu`）→ 重新 `acquire`；反过来会先放掉补帧会话的 `Gpu`，SR 输出纹理指向已释放资源。
- 重建要重读的能力值（`multiFrameCountMax`、SR 的 `SuperSampling.Available`、色彩格式）
  必须跟着新会话重新查询，不能沿用旧实例持有的那份。
- 重建是一次 `Shutdown1` + `Init`（含引擎包 ini 重写），属于低频事件：`set` 滤镜、跳段、
  换预设可以承受；逐帧参数（`multi`、`scene_threshold`、`cadence_threshold`、`duplicate_threshold`）
  走帧属性，不触发重建。

### 3.3 NGX 的进程级租约

NGX runtime 在同一进程里 **Shutdown1 之后再 Init 永远不返回**（2026-12-09 实测，失败码
`0xbad0000b`）；两个 D3D12 device 各 Init 一次也会让 SR evaluate 报
`NvAPI_D3D12_LaunchCuKernelChain status -1`。因此：

- NGX 的 Init/Shutdown 只由 `ngx_lease.cpp` 持有，`NgxSession` 与 `SrSession` 都通过
  `ngxLeaseAcquire/ngxLeaseRelease` 借同一份；
- 租约记录 device 与引擎槽位（`ngxLeaseClaimSlot`），槽位冲突在 acquire 阶段就报错，不要等到 evaluate；
- 任何新增的 NGX feature（SR、FG、未来的 RR）都走租约，禁止自己调 `nvngx_Init`。

### 3.4 导入与借用

D3D12 纹理进 CUDA 是**借用**，不是拷贝：

- 平面基址必须是 `imported.ptr + e.offset`（`vsgpu_cu.cpp` 的 `bd.offset` 是相对整块的对齐偏移）；
- 每个 `addBorrow` 必须配对一次 `finishImports`，包括所有失败出口；
- 内核读写完要 `streamSynchronize` 后才能归还，否则驱动端着失效指针（历史上表现为
  `CUDA_ERROR_ILLEGAL_ADDRESS` 与 `vvfg.dll+0xda76` 的 `c0000005`）。

### 3.5 常驻资源

`d3d12_ctx` 的常驻组（shared/resident）持有 NT 句柄与共享纹理，生命周期与设备同长：

- `enableResident` 失败必须回滚（`Gpu::releaseResident`），否则句柄泄漏；
- 析构走 `releaseResident(false)`（不再建 CUDA 导入），显式关停走 `releaseResident(true)`；
- 排空用围栏（`queue_->Signal` + `SetEventOnCompletion`），`ID3D12CommandQueue` 没有事件等待成员。

## 4. 线程模型

| 线程 | 做什么 | 同步 |
|---|---|---|
| VS `getFrame` 调用线程（多个） | 参数校验、会话 `generate`、帧属性 | 会话 `g_lock` 串行化整段引擎调用 |
| 常驻线程（`dispatch.cpp`） | ABI4 的 ticket FIFO，一次一个引擎调用 | 每 ticket 一个事件；`close` 超时后标记 abandoned，不 join、不强杀 |
| 行打包线程池（`row_pool.h`） | `parallelRows` 把行切给工作线程 | 函数内 static 池，全进程一个 |
| vtrace 消费端（外部工具） | 读命名管道画线程时间线 | `vtrace.h`，未开 `VDLSSG_TRACE` 时为空操作 |

约定：

- 引擎调用是**同步阻塞**的（`d3d12_ctx` 的 `endAndWait`），所以不要从多个线程并发进引擎；
  ABI4 的 submit 只入队，真正的调用由常驻线程串行执行。
- 任何跨线程传递的句柄都按值拷贝，所有权留在滤镜，直到 `TicketResult` 返回。
- 拆文件时不要新建第二个线程池或第二把全局锁。

## 5. 错误模型

- 内部接口一律 `bool` + `std::string& error`（构造/初始化）或 `TicketResult{status, error[240]}`
  （常驻路径）。不用异常跨模块：`cl` 的异常只在 dispatch 线程入口与插件入口两处兜底。
- `error` 文案是给用户看的（会进 OSD / 播放器日志），必须写清"哪个阶段、什么失败"，
  例如 `"import prev frame failed (CUDA 0x0000021b)"`，不要只写 `"failed"`。
- 所有错误同时经 `fg_log.h` 落到 stderr；见 `logging.md`。

## 6. 一帧的数据流

1. `fg_filter::getFrame(n)` 取相邻两帧（`fg_pair`），必要时准备上一帧的副本；
2. `fg_scene` 做场景切换/重复帧判定，命中时不进引擎，直接拷贝并打时间轴标记；
3. 选定会话，把颜色/运动平面按 `PlaneView` 交给 `generate`；
4. 会话内部的 GPU 阶段做格式转换与引擎调用，结果回到输出纹理；
5. `fg_props::applyTimelineProps` 写 `_Duration*` 与从源帧复制的色彩键，
   帧生成画面才能和源一起被 VO 当成同一个 HDR/SDR 信号；
6. 帧返回给宿主；时间轴与统计经 `vtrace` / `TicketResult` 外送。

## 7. 文件地图

| 层 | 文件 |
|---|---|
| 宿主边界 | `fg_create.cpp` `fg_filter.cpp` `fg_props.cpp` `fg_io.cpp` `frame_gen.cpp` `bridge.cpp` `bridge_pipeline.cpp` `dispatch.cpp` `vfg_bridge_gpu.cpp`（bridge 自带 D3D11/CUDA 互操作与场景测量，因私有 `Gpu`/`CuApi` 强耦合暂不拆分） |
| 会话 | `vfg_session.cpp`（+ `vfg_plugin_pin.cpp` `vfg_row_pack.cpp`）`anr_session.cpp` `anr_vk_session.cpp`（+ `vk_device.cpp`）`ngx_session.cpp` `ngx_engine.cpp` `ngx_math.cpp` `ngx_color_io.cpp` `ngx_generate.cpp`（+ `ngx_sr_bridge.cpp` `ngx_resident.cpp`）`sr_session.cpp` `sr_ini.cpp` `fsr4_session.cpp` |
| GPU 阶段 | `d3d12_ctx.cpp` `d3d12_ctx_yuv.cpp` `d3d12_ctx_sr.cpp` `d3d12_ctx_shared.cpp` `d3d12_ctx_resident.cpp` `d3d12_shaders.cpp` `gpu_stage.cpp` `gpu_filter.cpp` `vfg_gpu.cpp` `vfg_gpu_filter.cpp` `dlssg_gpu.cpp` `dlssg_gpu_filter.cpp` `lsfg_gpu.cpp` `lsfg_gpu_filter.cpp` `vsgpu_cu.cpp` `fsr4_gpu.cpp` `fsr4_vk.cpp` `fsr4_vk_device.cpp` `vector_field.cpp` `nvof_motion.cpp` |
| 运行时资源 | `ngx_lease.cpp` `dispatch.cpp` |
| 基础 | `fg_types.h` `yuv.h` `color_pack.h` `mat4.h` `row_pool.h` `transfer.h` `fg_log.h` `fg_debug_log.h` `vtrace.h` |
| 私有接口头 | `d3d12_internal.h` `d3d12_shaders.h` `ngx_internal.h` `ngx_session_impl.h` `vfg_internal.h` `anr_vk_internal.h` `bridge_internal.h` `*_impl.h` |

"私有接口头"只给同一模块的多个 TU 共用，不进公开 API，也不被上层 include。

## 8. 修改守则

1. 单文件超过 ~500 行就按本节第 2 条的分层判断能否拆；拆出来的 TU 必须整块搬运，不做顺带重构。
2. 新增 TU 时同步改 `src\CMakeLists.txt` 里**原文件出现的每一处**目标源列表（9 个目标，`fg_plugin` 调用）。
3. 头文件里给函数体必须 `inline`；带状态的 static 只放 .cpp（`row_pool` 的线程池是唯一例外，见其头注释）。
4. 共享的纯函数放基础层头文件（`color_pack.h`、`mat4.h`），禁止在两个 .cpp 里各留一份。
5. 不要在 `.cpp` 里写 `static` 全局引擎对象；引擎状态属于会话，进程级资源属于租约。
6. 新增日志只用 `fg_log.h`，不要直接 `fprintf(stderr, ...)`。

## 9. 相关文档

- `logging.md`：日志等级、前缀、落盘策略与迁移状态。
- 仓库根 `docs/`：按日期记录的设计与事故分析（历史原文，路径以当时为准）。
