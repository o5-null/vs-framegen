# 原生滤镜接入指南：把帧生成引擎接进 mpv（PlayKit ABI 4）

2026-12-02 · 适用代码：
`mpv-src/video/filter/vf_playkit.c`、`mpv-src/video/filter/pk_*.c`、
`vs-dlssg/src/pk_abi.h`（canonical）、`vs-dlssg/src/bridge*.cpp`、
`mpv-playkit/manifests/config.yml`。

本文回答两个问题：**新引擎要满足什么才能被 `playkit` 滤镜调用**；**VFG 这种只吃 CPU 平面的引擎具体怎么接**。
现状是：滤镜已经能跑 DLSS-G / XeSS-FG（`vdlssg.dll`、`vxessfg.dll` 走同一份 bridge 代码），VFG 还不能——
`vvfg.dll` 没有 bridge 导出，且现有 bridge 假定引擎直写 D3D12 共享纹理。

---

## 0. 一页结论

1. 滤镜只认一个契约：`vdlssg_bridge_*`，ABI 4，x64 C ABI。**接引擎 = 让一个 DLL 导出这组符号**，滤镜侧不用改。
2. 两条接入形态：
   - **A. 引擎能直接写 NV12/P010 共享纹理**（DLSS-G、XeSS-FG）：照 `bridge_pipeline.cpp` 抄，量最小。
   - **B. 引擎只吃 CPU 平面**（VFG）：在引擎 DLL 里加一层 `D3D11 共享纹理 → 读回 → planar 平面 → VfgSession::generate → planar 平面 → 上传 → 共享纹理` 的桥。
3. VFG 的桥**不需要改滤镜、不需要改 ABI、不需要改 `vfg_session.cpp`**：桥内部用 planar（I420 / P010 planar）中转，
   `VfgSession::generate` 本来就接受平面指针 + stride（`PlaneView` / `PlaneSink`）。
4. 先做 CPU 中转（简单、可验证）；GPU 侧转换 / CUDA–D3D11 互操作是第二阶段优化，不是接入前提。
5. 预算：1080p、multi=2 时每对约 5–7 ms（VFG 2.6 ms/张是宿主侧实测，见 `vs-dlssg/docs/engines.md`），
   60 fps 输入（16.7 ms/对）有余量；multi=6 会接近或超过预算，上不上 8× 要用实测说话。

---

## 1. 架构与线程模型

```
mpv filter graph（单线程 pull）
        │  vf_playkit.c
        │   reinit/configure → 提交（D3D11 拷贝 + fence Signal + bridge submit）
        │   → 等最早的那对（bridge wait）→ 输出排序
        ▼
   pk_bridge.c ── 动态加载 DLL、协商能力、状态码翻译 ──┐
        │                                              │
        ▼                                              ▼
  vdlssg.dll / vxessfg.dll / (待做) vvfg.dll
   ├ ABI 4 导出层：参数校验、ticket、错误文本
   └ 引擎执行体（dispatch 单线程）：等输入 fence → 推理 → 写输出纹理
```

两条硬事实，决定了引擎实现能假设什么：

- **滤镜提交是主线程同步的**：两次 `CopySubresourceRegion`（prev/cur 进滤镜自己的共享纹理）→ 共享 fence `Signal`
  → `vdlssg_bridge_submit` 返回 ticket。真正的推理在引擎的 dispatch 线程里。
- **引擎侧一次只执行一个 ticket**（`Dispatcher` 容量 2 只是排队，见 `vs-dlssg/src/dispatch.h`）。
  所以执行体可以当串行代码写，不用自己加锁；但**必须自己完成跨 API 同步**（见 §2.4）。

`pipe`（滤镜选项，1..4）是滤镜侧「同时在飞的对数」，与引擎无关。VFG 的 `VfgSession` 自带批处理
（`VFG_BATCH`）：同一对按 index 1..count 顺序调用 `generate` 时，它会把下一张的 issue 与上一张的下载重叠。
桥不需要自己并发，只要保持「同一对、从 1 到 count」的调用顺序，就能吃到这部分重叠。

---

## 2. 契约：ABI 4

### 2.1 导出符号

`pk_bridge.c` 解析 12 个必需导出（`abi` 只用于日志，可省，但建议一并导出）：

| 导出 | 语义 |
| --- | --- |
| `int vdlssg_bridge_abi(void)` | 返回 4，诊断用 |
| `int vdlssg_bridge_query(uint32_t want_abi, caps*, uint32_t caps_size)` | 协商；`want_abi != 4` 返回 `E_ABI` |
| `void* vdlssg_bridge_open(const desc*, caps*, char* error, uint32_t cap)` | 建会话；失败返回 NULL 并写 `error` |
| `int vdlssg_bridge_configure(void*, const format* in, const format* out, char*, uint32_t)` | 只允许改颜色元数据；尺寸/位深变化必须 `E_UNSUPPORTED`，由滤镜 close+open |
| `int vdlssg_bridge_submit(void*, const input*, uint64_t* ticket, char*, uint32_t)` | 入队；`E_BUSY` 表示队列满 |
| `int vdlssg_bridge_poll(void*, uint64_t ticket)` | 非阻塞查询 |
| `int vdlssg_bridge_wait(void*, uint64_t ticket, uint32_t timeout_ms, char*, uint32_t)` | 阻塞等待；超时返回 `E_TIMEOUT` |
| `int vdlssg_bridge_result(void*, uint64_t ticket, result*)` | 取结果并结束 ticket |
| `int vdlssg_bridge_cancel(void*, uint64_t ticket)` | 作废未开始的 ticket |
| `int vdlssg_bridge_reset(void*, char*, uint32_t)` | seek：停入队、作废未开始、等执行中返回（≤5 s）、清历史、`stream++` |
| `int vdlssg_bridge_stream(void*, uint64_t* stream_id)` | 新 stream 号 |
| `const char* vdlssg_bridge_last_error(void*)` | 最近一次失败文本（仅诊断，不参与判定） |
| `void vdlssg_bridge_close(void*)` | 释放；不得 `CloseHandle` 滤镜的句柄 |

### 2.2 能力协商：滤镜的最低要求

`pk_bridge.c:283-300` 实际只检查三件事：

```
caps.abi == 4 && caps.struct_size >= sizeof(caps)
(caps.flags & (VDLSSG_CAP_ASYNC | VDLSSG_CAP_FENCE)) == 两者
caps.out_format_mask & （输入位深对应位：8bit→NV12，10bit→P010）
```

`max_multi < 2` 时滤镜直接旁路（`vf_playkit.c:201-203`）；`2 <= max_multi < 用户 multi` 时把 multi 夹到
`max_multi`（`vf_playkit.c:198-199`）。`CAP_SCENE_CUT` **不是**必需位，但置了就该填对 `result.scene_cut`。

### 2.3 结构体（尺寸与关键字段）

| 结构 | sizeof | 关键字段 |
| --- | --- | --- |
| `caps` | 48 | `engine`（1 DLSS / 2 XeSS / 3 **VFG** / 4 FSR4）、`max_multi`（含源帧）、`max_outstanding`、`out_format_mask`、`flags` |
| `format` | 56 | `width/height`、`dxgi_format`（NV12=103 / P010=104）、`bits`、`sub_w/sub_h`=2、`full_range`、`matrix`（1/5/6/7/9/10）、`primaries/transfer/chroma_location` |
| `desc` | 168 | `abi`、`proxy_dir`、`luid_low/high`、`adapter_index`（0xFFFFFFFF=按 LUID）、`in`、`out`、`max_multi` |
| `input` | 80 | `prev_handle`、`cur_handle`、`out_handles`、`out_count = multi-1`、`multi`、`pair_index`、`stream_id`、`flags`（ABI 4 必含 `VDLSSG_IN_FENCE`）、`fence_handle`、`fence_value` |
| `result` | 48 | `status`、`frames_written`、`scene_cut`、`cut_diff`、`wall_ms/gpu_ms/evaluate_ms` |

所有结构体首字段是 `struct_size`，`reserved` 必须为 0；声明在 `pk_abi.h`，两侧各一份、**逐字节一致**
（`vs-dlssg/src/pk_abi.h` ↔ `mpv-src/video/filter/pk_abi.h`），改必须同步改并两侧编译。

### 2.4 fence 与跨 API 同步（最容易做错的一条）

- 滤镜在 `submit` **之前**已把 prev/cur 拷进共享纹理，并在 `ID3D11Fence` 上 `Signal(fence_value)`；
  同一个 fence 以 NT 句柄传出。
- 引擎必须在自己执行的队列/上下文里 **`Wait(fence, fence_value)`**，不能用 CPU 睡眠、轮询或「大概已经好了」。
  共享纹理在 D3D11 拷贝与引擎读取之间没有隐式排序。
- `fence_value` 必须严格单调递增；重复值应判 `E_FORMAT`（`bridge_pipeline.cpp:240-243` 的做法）。
- **反向没有 fence**：ABI 4 不给输出加完成信号。**`result` 返回时，输出纹理必须已经写完且对滤镜可见**——
  滤镜紧接着用 D3D11 `CopySubresourceRegion` 把它们拷进池帧，中间没有任何等待。
  DLSS-G 靠 `runPass(..., sync)` 同步；CPU 引擎必须在 `result` 之前把上传也同步完（见 §5.4）。

### 2.5 结果与错误码

- `frames_written` 成功时必须等于 `out_count`；`scene_cut=1` 时滤镜丢弃全部生成帧、只发源帧。
- 滤镜把错误码分成三类（`vf_playkit.c:123-144`）：

| 返回 | 滤镜行为 |
| --- | --- |
| `E_ABI` / `E_FORMAT` / `E_ADAPTER` | 立刻永久旁路（配置性问题，重试无意义） |
| `E_DEVICE_REMOVED` / `E_TIMEOUT` | 永久旁路 + 关 bridge（设备级故障） |
| 其他（如 `E_ENGINE`、`E_UNSUPPORTED`、`E_OOM`） | 这一对失败、发源帧；连续 8 次后永久旁路 |

- 引擎内部失败要区分设备丢失与推理失败（`bridge_pipeline.cpp:336-343` 用 `GetDeviceRemovedReason()` 判断）。
- `E_BUSY` 不算失败：滤镜在 `pk_fill` 里看到它就停止本轮提交，等下一轮再试（`vf_playkit.c:346-347`）。
  队列容量由 `caps.max_outstanding` 决定，滤镜按 `pipe` 控制同时在飞的对数，两者不必相等。

---

## 3. 滤镜侧的固定假设（接入时不要试图改变）

1. **只吃 D3D11 硬件帧**：`hwdec=d3d11va`（或 copy-back 后重新上传）。`hwdec=auto-copy` 时滤镜静默直通，
   没有倍帧也不报错——这是配置问题，不是 bug。
2. **in 格式 == out 格式**：`pk_configure` 传的是同一个 `&nf`（`vf_playkit.c:275、288`）。
   输出纹理由滤镜创建、每对轮换，属主是滤镜，引擎只能写，不能 `CloseHandle`、不能释放。
3. 格式固定为 4:2:0 NV12 / P010；`matrix` 只接受 1/5/6/7/9/10。其他 metadata（primaries/transfer）只做透传。
4. `multi` 是**含 cur 的总帧数**，`out_count = multi-1`；`pair_index` 单调递增。
   seek 触发 reset：滤镜作废在飞的对、`pair_next` 归零、换新 `stream`，引擎必须清掉配对/缓存历史。
5. 输出 pts / nominal_fps 由滤镜计算（`step=(cur.pts-prev.pts)/multi`，`pk_out.c`），引擎只填像素。
6. 尺寸或位深变化 = close + 重新 open；只有颜色元数据可以 `configure` 原地改。
7. 滤镜带一层环形窗口（`refqueue`）和输出排序队列（`pk_outq`），引擎**不需要**处理乱序，只需按 ticket 如实返回。

---

## 4. 形态 A：引擎直写共享纹理（现成路径）

适用于能在 D3D12 设备上 `OpenSharedHandle` 并直接写 NV12/P010 的引擎。参考实现就是
`vs-dlssg/src/bridge_pipeline.cpp`：

```
open_impl:  desc 校验 → LUID 选 adapter → NgxSession::acquire(cfg) → Dispatcher(exec_ticket)
exec:       queue->Wait(fence, value)
            session->generateTexturesMulti(prev, cur, stream, pair, multi-1, outs...)  // 同步
            成功 → frames_written = outs.size()，填 scene_cut / 计时
```

要点：`multi - 1` 才是「要插的中间帧数」；引擎的 `openSharedOutput` 在每张输出上做格式/尺寸校验
（`bridge_pipeline.cpp:check_out_handles`），不符就 `E_FORMAT`。这条路径不需要 CPU 读回。

---

## 5. 形态 B：CPU 引擎（VFG 的具体接入）

### 5.1 现在的四个缺口

| 缺口 | 证据 |
| --- | --- |
| `vvfg.dll` 没有 ABI 4 导出 | `vs-dlssg/src/build.bat:28` 的 vvfg 只编 `frame_gen fg_create fg_filter fg_props fg_scene vfg_session`，不含 `bridge*.cpp` / `dispatch.cpp` |
| bridge 的会话字段写死 `NgxSession*` | `vs-dlssg/src/bridge_internal.h` 的 `struct Bridge { vdlssg::NgxSession* session; ... }` |
| 执行体假定 D3D12 直写 | `bridge_pipeline.cpp:330-332` 调 `generateTexturesMulti(...)`；VFG 只有 `VfgSession::generate(PlaneView, PlaneSink)` |
| VFG 不产出 scene cut | `vfg_session.cpp:1171-1172` 只填 `suppressed/evaluateMs`，`sceneCut/valid` 留空 |

### 5.2 推荐代码结构：把导出层与执行体分开

不要复制一份 442 行的导出层再慢慢漂移。建议：

```
vs-dlssg/src/
  bridge_base.h/.cpp    ← 现 bridge.cpp 的导出层 + Bridge 通用字段（dispatch/stream/in/out/error）
                          会话相关全部走一个 ops 接口，导出层不再看到 NgxSession
  bridge_dlss.cpp       ← 现 bridge_pipeline.cpp：D3D12 打开句柄、fence 缓存、generateTexturesMulti
  bridge_vfg.cpp        ← 新增：D3D11 打开句柄、读回/打包、VfgSession::generate、上传
  dispatch.h            ← 不变（纯 ticket 队列，无引擎依赖）
```

`ops` 的最小面（导出层只调这几处）：

```cpp
struct BridgeOps {
  virtual int  configure(const vdlssg_bridge_format& in, const vdlssg_bridge_format& out,
                         std::string& err) = 0;
  virtual int  validate(const vdlssg_bridge_input& in, WorkItem& work, std::string& err) = 0;
  virtual void execute(const WorkItem& work, TicketResult& out) = 0;   // dispatch 线程
  virtual int  reset(std::string& err) = 0;                            // 清引擎历史
  virtual void release() = 0;
};
```

`build.bat` 改成两条产物各带自己的执行体：

```
call :build_one vdlssg FG_PLUGIN_VDLSSG "... bridge_base.cpp bridge_dlss.cpp dispatch.cpp"
call :build_one vvfg   FG_PLUGIN_VVFG   "... bridge_base.cpp bridge_vfg.cpp  dispatch.cpp"
```

保守备选（不改 vdlssg，风险最低）：新写一个自包含的 `vfg_bridge.cpp`，自己实现 12 个必需导出（外加可选的 `abi`）。
代价是两份 ABI 参数校验代码需要同步维护；只在时间紧、且明确不打算继续演进入口层时选它。

### 5.3 桥用 D3D11，不要引入 D3D12

滤镜的共享纹理是 **D3D11** 资源（`D3D11_RESOURCE_MISC_SHARED_NTHANDLE | SHARED`，`pk_device.c:51-52`），
fence 是 `ID3D11Fence`（`pk_device.c:217-221`）。VFG 侧不需要 D3D12 队列，所以桥自建一个同 adapter 的
D3D11 设备最省事：

```
DXGI:  EnumAdapters1 → 比较 desc.luid_low/high 选 adapter
D3D11: D3D11CreateDevice(adapter, D3D_DRIVER_TYPE_UNKNOWN, nullptr,
                          D3D11_CREATE_DEVICE_BGRA_SUPPORT, ...) → device5/context4
输入:  device1->OpenSharedResource1(prev_handle / cur_handle) → Texture2D
同步:  device5->OpenSharedFence(fence_handle) → context4->Wait(fence, fence_value)
暂存:  D3D11_USAGE_STAGING + CPU_ACCESS_READ（读回）/ CPU_ACCESS_WRITE（上传）
输出:  device1->OpenSharedResource1(out_handles[i]) → Texture2D
完成:  自建 ID3D11Fence：context4->Signal → fence->SetEventOnCompletion → WaitForSingleObject
```

零 LUID 只可能来自旧 ABI 3 调用方；ABI 4 必须按 LUID 选卡，跨卡打开共享句柄正是双卡机 device removed 的根因
（`bridge_pipeline.cpp:373-386` 的注释）。

### 5.4 每对的数据路径

```
execute(work):
  context4->Wait(共享 fence, work.fence_value)          // 输入拷贝已完成

  for role in {prev, cur}:                               // 解包成 planar
      CopyResource(共享纹理 → staging_read)
      Map(staging_read) → deinterleave NV12/P010 → PlaneView（I420/P010 planar）
      Unmap

  for i in 1 .. multi-1:                                 // 一张一张出
      VfgSession::generate(prevView, curView, nullptr, nullptr,
                           work.stream_id, work.pair_index,
                           /*multiFrameCount=*/multi-1, /*multiFrameIndex=*/i,
                           planarFormat, sinkView, result, err)
      interleave(sinkView) → staging_write; Unmap
      CopyResource(staging_write → out_handles[i-1])

  context4->Signal(自有 fence, ++v); fence->SetEventOnCompletion(v, evt); Wait(evt)
  out.frames_written = multi-1; out.status = OK
```

关键点：

- **planar 中转**：`VfgSession` 的 unpack 走 `fg::YuvRowWriter`，upload 走 `fg::yuvRowToRgb`，两者都只支持
  planar（每平面独立指针 + stride）。NV12/P010 是**交错 UV**，桥必须在进入/离开 VFG 时做
  deinterleave / interleave。`ColorFormat` 传 `{space=Yuv, bits=8|10, subW=2, subH=2, fullRange, matrix,
  chromaLocation}` 原样透传即可。这样 `vfg_session.cpp` 一行都不用改。
- **`multiFrameCount = multi-1`、`multiFrameIndex = 1..multi-1`**：与 `NgxSession::generateTexturesMulti`
  的 `mf_count = multi-1`、`runPass(..., i+1)` 完全同构；VFG 的 `tween` 校验 index ∈ [1, count]。
- **输出完成**：上载后必须 CPU 侧确认完成（§5.3 的自有 fence），否则滤镜会拷到半成品。
  v1 每对同步一次是刻意选择：滤镜本来就在 `pk_ring_pop` 阻塞等这一对，多一次 GPU 同步换正确性。
- 内存/帧率取舍：暂存纹理按角色复用（一次执行是串行的），不要每对新建。

### 5.5 scene cut

两条路，选一条写清楚：

1. **不声明 `CAP_SCENE_CUT`、恒返回 0**：最省事；代价是切镜时会把两个镜头混合 1 对，肉眼可见。
2. **桥内算帧差**：解包时顺手算 `mean|ΔY|`（Y 平面已经在手），阈值沿用 `ngx_session.cpp:2624-2629`
   的 `0.10`，允许 `VDLSSG_CUT` 环境变量覆盖；置 caps 位并填 `scene_cut/cut_diff`。
   成本可忽略，建议 v1 就做。

### 5.6 multi 上限

| 侧 | 现值 | 位置 |
| --- | --- | --- |
| VFG 引擎 | 8 | `fg_types.h: engineMaxMulti(Vfg)=8`（FrameMultiplier 硬上限） |
| 滤镜 | 6 | `vf_playkit.c:505-506` |
| 输出纹理槽 | `PK_MAX_OUT = 5`（multi≤6） | `pk_device.h` |
| 菜单 | 2..6 | `mpv-playkit/manifests/config.yml` 的 `multi.entries` |

`caps.max_multi` 报 `min(8, desc.max_multi)` 即可；要真上 8×，必须同时改滤镜钳位、`PK_MAX_OUT`、
`pk_device` 的 `out[4][5]` 尺寸和菜单，而且 8 张/对的 CPU 成本大概率超预算——**不建议作为接入前提**。

### 5.7 会话与内存

- `VfgSession::acquire` 是进程级单例：一进程只允许一种尺寸/布局/quality，不同会直接报
  `"vvfg: only one frame size, pixel layout and model tier per process is supported"`（`vfg_session.cpp:1060`）。
  所以滤镜的「跨布局」路径必须是 close + open，而不是 configure（与 ABI 契约一致）。
- mpv seek 会重建滤镜，但 `VfgSession::release` 默认 `keep`（`VSFG_KEEP`），会话复用；桥 close 时按需
  `release(..., keep=false)` 并处理 DLL 卸载：**静态单例必须在 `DLL_PROCESS_DETACH` 里兜底释放**，
  否则 vvfg.dll 卸载后 CUDA context 泄漏/悬空。
- 内存：`frameBytes = w*h*4`。lane 内有 2 个 source 表面、8 个 dst、2 个 pinned pack + host 输出，
  合计约 13×frameBytes；1080p≈110 MB，4K≈440 MB。桥再加输入/输出暂存与 planar 缓冲，
  按 2×frameBytes 估。**不要为每对再开 lane。**
- 同一进程里若同时存在 VS 插件 `vvfg.dll`（`Lib/site-packages/vapoursynth/plugins`）和桥加载的
  `vs-plugins/vvfg.dll`，是两个模块、两套单例/CUDA context。原生滤镜与 VS 的 VFG 预设不要同时开。

### 5.8 性能预算（1080p，先估算、上线前实测）

| 阶段 | 估算/实测 | 说明 |
| --- | --- | --- |
| VFG 出 1 张 | 2.6 ms（实测，`vs-dlssg/docs/engines.md`） | 1080p medium 稳态 |
| 读回 2 张输入 + 解包 planar | 1–2 ms/对（估算） | PCIe + AVX2 deinterleave，待实测 |
| 打包 + 上传 1 张 | 0.5–1 ms/张（估算） | interleave + CopyResource，待实测 |
| 同步（自有 fence 等待） | 0.1–0.5 ms/对（估算） | 与拷贝延迟相关 |

每对合计 ≈ `2×(读回解包) + (multi-1)×(2.6 + 打包上传) + 同步`。换算到帧预算：

| multi | 每对估算 | 60 fps 输入预算 16.7 ms | 120 fps 输入预算 8.3 ms |
| --- | --- | --- | --- |
| 2 | 6–8 ms | 有余量 | 接近上限 |
| 4 | 11–14 ms | 接近上限 | 超 |
| 6 | 16–21 ms | 超 | 明显超 |

结论：CPU 路径在 1080p/60 的 2–4× 可用；更高倍率/分辨率要靠第二阶段优化或接受掉帧（滤镜会退化为按输入帧率输出）。
优化顺序：交错 UV 的 AVX2 读写 → staging 环复用 → `cudaGraphicsD3D11RegisterResource` +
`cudaMemcpy2DFromArray` 做 GPU 侧拷贝 → D3D11 compute 做 NV12→RGB10A2（最后再考虑）。

### 5.9 最小实现顺序（里程碑）

| 步骤 | 内容 | 验证 |
| --- | --- | --- |
| M0 | `bridge_base` 拆分 + vvfg 导出空壳（query 报 VFG 能力，open 成功、submit 返回 `E_UNSUPPORTED`） | `dumpbin /exports`；mpv 日志出现 `bridge ABI 4 engine=3` 后旁路 |
| M1 | D3D11 打开 prev/cur，读回并正确 deinterleave；输出填纯色 | 与 VS 预设逐帧对比（同参数） |
| M2 | 接 `VfgSession::generate`，multi=2 全链路 | 帧数 = 2×，pts 单调，无花屏 |
| M3 | multi 3–6、P010、matrix 5/6/9、seek/reset、切镜 | 验收清单（§8） |
| M4 | 打包进 mpv-playkit、regress `--gpu`、性能记录 | zip 冒烟 |

---

## 6. 形态 C：独立桥 DLL

只在不方便改引擎构建时选：新 DLL 导出 ABI 4，内部 `LoadLibrary` 引擎并调它的入口，自己实现 D3D11 侧。
代价：多一层进程内加载、参数/日志/生命周期全自己管；如果引擎只有 VapourSynth 入口，还会丢掉
`VfgSession` 的会话复用与 sm86 IAT 补丁（需要复制其加载逻辑）。**不推荐**，除非引擎是第三方二进制。

---

## 7. 打包与配置（mpv-playkit）

1. `vs-dlssg/src/build.bat`：给 vvfg 加 `bridge_base.cpp bridge_vfg.cpp dispatch.cpp`，产物仍是
   `vvfg.dll`（`vs-framegen-dlls` 组件已把它打进 `vs-plugins/vvfg.dll`）。
2. `mpv-playkit/manifests/config.yml` 的 `native.entries` 追加（示例）：

```yaml
    - id: vfg_native
      label: VFG 帧生成 (&G)
      packs: [vsdlssg, vs-aji, dev]
      vf: playkit
      target: k7f_multi
      file: vs-plugins/vvfg.dll        # build/config.py:491 会检查它存在
      params:
        dll: vs-plugins/vvfg.dll       # 必须正斜杠
        proxy_dir: vs-plugins/vfg      # 三个 VFG 运行时的目录
      gpu: true
```

   生成的命令形如：

```
set hwdec d3d11va; script-message-to k7f_multi native playkit:dll=vs-plugins/vvfg.dll:proxy_dir=vs-plugins/vfg
```

3. `packs` 必须都在 `packs` 表里；`multi` 菜单沿用 `multi.entries: [2,3,4,5,6]`，`k7f_multi` 会把当前倍率写进
   滤镜的 `multi` 参数（对 `playkit` 是 user-data → 重建 vf）。
4. 引擎运行时目录由 `manifests/packs/vsdlssg.yml` 的 `engine-framegen` 组件装到 `vs-plugins/vfg/`
   （provides 里列了 nvVFXVideoFrameGeneration / NVVideoEffects / cudart64_12）。
   注意 `vfg_session` 还会从同一目录加载 **NVCVImage.dll**（`vfg_session.cpp:341-343`），
   接入前确认引擎 zip 里带它，否则 `open` 直接失败、滤镜旁路。
5. 回归：`python -m build regress --gpu`（不带 `--gpu` 只起进程，不真渲染）；`verify --stage` 会检查
   配置标记区与 `file` 存在。
6. 用户侧切换：`set hwdec d3d11va` 必须先于 `vf set playkit`；换回 VS 预设时命令会带 `set hwdec auto-copy`。

---

## 8. 验收清单

- [ ] `dumpbin /exports vs-plugins/vvfg.dll` 有 12 个必需符号；`query` 报 `engine=3`、
      `max_multi=8`、`out_format_mask=NV12|P010`、`flags` 含 `ASYNC|FENCE`（推荐也含 `SCENE_CUT`）。
- [ ] 1080p NV12、`hwdec=d3d11va`、multi=2：输出帧数 = 源×2，pts 严格递增，音画同步。
- [ ] P010 10-bit 同一片源：无 banding/色偏；matrix 5 / 6 / 9 各跑一次（对比 VS 预设）。
- [ ] seek → reset → 继续播放：不残留旧对、不卡死、pts 从新位置重新起算。
- [ ] 窗口/片源尺寸变化：同布局走 configure、跨布局走 close+open；两者都不崩。
- [ ] 切镜：开启检测时无跨镜头混帧；关闭时记为已知限制。
- [ ] multi 3/4/6；1440p；4K（只记录是否掉帧，不设通过线）。
- [ ] 连续播放 10 分钟：显存/内存无单调增长；退出与切换滤镜无崩溃（含 DLL 卸载）。
- [ ] `python -m build regress --gpu` 通过；zip 内 `vs-plugins/vvfg.dll`、`vs-plugins/vfg/*` 齐全。

---

## 9. 已知坑

1. **两份 `pk_abi.h` 必须逐字节一致**，只改一侧就是两侧布局不一致的未定义行为。
2. 滤镜的纹理/fence 句柄归滤镜，引擎**不得 `CloseHandle`**；`result` 之后滤镜才释放。
3. `fence_value` 严格递增；不要用 CPU 轮询代替 `Wait`。
4. **`result` 返回即输出可见**——输出没有反向 fence，晚写的帧会被滤镜拷走。
5. 不要假设 output 是 D3D12 资源（滤镜是 D3D11）；跨 API 打开同一 NT 句柄没问题，类型不要搞错。
6. NV12/P010 是交错 UV，`yuv.h` 只支持 planar；桥内必须显式 deinterleave/interleave，否则色度错位。
7. `hwdec=auto-copy` 会让原生滤镜静默直通；`vf` 参数里的路径必须用正斜杠（反斜杠会被当分隔符）。
8. VFG 单例限制尺寸/布局/quality；变化必须 close+open，configure 只能改颜色元数据。
9. `VfgSession::generate` 不填 `valid/sceneCut`；不要把它们当有效值用。
10. `build/config.py` 在 `file` 不存在时直接构建失败——先确认 vvfg.dll 进了 stage 再加条目。
11. 同一进程同时加载两个 vvfg 模块（VS 插件 + 桥）会有两套 CUDA context；不要同时开。
12. `pipe` 是滤镜侧在飞对数，不是引擎并发数；引擎执行体是串行的。

---

## 10. 待定

- **quality 如何暴露**：`vf_playkit` 没有 quality 选项，ABI 4 的 `desc` 也没有对应字段（`flags` 保留必须 0）。
  临时方案是 `VFG_MODE` 环境变量（0/1/2）；要正式化需要新增 vf 选项 + ABI 5，或在 `proxy_dir` 约定子目录。
- **multi 8×** 是否值得（同 §5.6）。
- **scene cut** 由桥内算还是保持 0（同 §5.5）。
- **GPU 互操作**：`cudaGraphicsD3D11RegisterResource` 在 WDDM 下可用性/开销需先做最小 probe，
  再决定是否进主线（VFG 的 NvCVImage 只接受线性 device 指针，仍需要一次 shader 转换）。
