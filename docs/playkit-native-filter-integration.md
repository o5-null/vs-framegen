# 原生滤镜接入指南：把帧生成引擎接进 mpv（PlayKit ABI 5）

2026-12-02 · 适用代码：
`mpv-src/video/filter/vf_playkit.c`、`mpv-src/video/filter/pk_*.c`、
`vs-dlssg/src/pk_abi.h`（canonical）、`vs-dlssg/src/bridge*.cpp`、
`mpv-playkit/manifests/config.yml`。

本文回答两个问题：**新引擎要满足什么才能被 `playkit` 滤镜调用**；**VFG 这种只吃 CPU 平面的引擎具体怎么接**。
现状是：滤镜已经能跑 DLSS-G / XeSS-FG（`vdlssg.dll`、`vxessfg.dll` 走同一份 bridge 代码），VFG 也已经接入——
`vvfg.dll` 现在导出 ABI 5，桥走 D3D11 + VideoProcessor + CUDA/D3D11 互操作，**没有 CPU 像素中转**（见 §5.10）。

---

## 0. 一页结论

1. 滤镜只认一个契约：`vdlssg_bridge_*`，ABI 5，x64 C ABI。**接引擎 = 让一个 DLL 导出这组符号**，滤镜侧不用改。
2. 两条接入形态：
   - **A. 引擎能直接写 NV12/P010 共享纹理**（DLSS-G、XeSS-FG）：照 `bridge_pipeline.cpp` 抄，量最小。
   - **B. 引擎只吃 CPU 平面**（VFG）：桥把共享纹理经 VideoProcessor 转成 RGB10A2、用 CUDA 拷进线性缓冲，
     `VfgSession` 直接绑定这些缓冲，再把结果原路送回共享纹理。**不经过 CPU，也没有 staging 回读**。
3. VFG 的桥**不需要改滤镜执行体**：ABI 5 导出层与执行体都新增在 vvfg 内，
   `vfg_session` 只加了一个 `generateDevice` 入口（直接绑定调用者的 `CUdeviceptr`）。
4. 零拷贝的三条硬约束（本机实测，违反任意一条就失败）：**共享纹理不能注册给 CUDA**（必须桥自建非共享中转纹理）；
   **CUDA context 必须用 `cuD3D11CtxCreate_v2`**；**必须用 `cuMemcpy2DAsync_v2`**。
5. 实测（RTX 3080，1080p，P010）：multi=2 每对 4.2–5.2 ms，multi=6 每对 15.4–15.9 ms；
   滤镜端 `--untimed` 600 帧输出约 3.5 s（≈171 fps 输出），60 fps 输入在 2–6× 都有余量。
6. 切镜/去重与 VS 同口径（0.12 / 0.005）：compute shader 算 HOG 与 32×32 块差，只回读 96 字节；
   BT.2020 通过 `ID3D11VideoContext1` 的 ColorSpace1 支持（旧 API 无 2020，且 709 也有偏差）。
7. ABI 5 把阈值与模型档放进 `desc`（`scene_threshold`/`duplicate_threshold`/`mode`），
   滤镜新增 `cut=` / `dup=` / `mode=` / `log=` 选项（`log=0` 静默：desc.flags 的 bit8
   `VDLSSG_DESC_QUIET` 会连引擎每对调试行一起关掉）；PQ/HLG 通过 ColorSpace1 的 G2084/GHLG 变体直通。
8. DLSS-G 与 VFG 共用同一套阈值语义：`cut` 判切镜（只发源帧），`dup` 判静止对（直接拷 prev，不调引擎）。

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
   ├ ABI 5 导出层：参数校验、ticket、错误文本
   └ 引擎执行体（dispatch 单线程）：等输入 fence → 推理 → 写输出纹理
```

三条硬事实，决定了引擎实现能假设什么：

- **滤镜提交是主线程同步的**：两次 `CopySubresourceRegion`（prev/cur 进滤镜自己的共享纹理）→ 共享 fence `Signal`
  → `vdlssg_bridge_submit` 返回 ticket。提交本身仍不等待推理完成。
- **结果取回可以是非阻塞的**（ABI 5 可选导出 `vdlssg_bridge_set_wakeup`）：滤镜注册回调后只 `poll` 队首，
  未完成就返回并在回调里 `mp_filter_wakeup` 重新驱动；没有该导出的旧 DLL 仍走 `wait` 阻塞路径。
- **引擎侧一次只执行一个 ticket**（`Dispatcher` 容量 2 只是排队，见 `vs-dlssg/src/dispatch.h`）。
  所以执行体可以当串行代码写，不用自己加锁；但**必须自己完成跨 API 同步**（见 §2.4）。

`pipe`（滤镜选项，1..4）是滤镜侧「同时在飞的对数」，与引擎无关。VFG 的 `VfgSession` 自带批处理
（`VFG_BATCH`）：同一对按 index 1..count 顺序调用 `generate` 时，它会把下一张的 issue 与上一张的下载重叠。
桥不需要自己并发，只要保持「同一对、从 1 到 count」的调用顺序，就能吃到这部分重叠。

---

## 2. 契约：ABI 5

### 2.1 导出符号

`pk_bridge.c` 解析 12 个必需导出（`abi` 只用于日志，可省，但建议一并导出；另有可选导出 `set_wakeup`）：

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
| `void vdlssg_bridge_set_wakeup(void*, vdlssg_wakeup_fn cb, void* ud)` | **可选**：ticket 完成时在 dispatch 线程回调 `cb(ud)`，供滤镜 `mp_filter_wakeup`；`cb=NULL` 摘除。无此导出时滤镜退回 `wait` |
| `void vdlssg_bridge_close(void*)` | 释放；不得 `CloseHandle` 滤镜的句柄；close 内部先摘 `set_wakeup` 回调 |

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
| `desc` | 168 | `abi`、`proxy_dir`、`luid_low/high`、`adapter_index`（0xFFFFFFFF=按 LUID）、`in`、`out`、`max_multi`、`flags`（bit8=`VDLSSG_DESC_QUIET`）、`scene_threshold`@148、`duplicate_threshold`@152、`mode`@156 |
| `input` | 80 | `prev_handle`、`cur_handle`、`out_handles`、`out_count = multi-1`、`multi`、`pair_index`、`stream_id`、`flags`（ABI 5 必含 `VDLSSG_IN_FENCE`）、`fence_handle`、`fence_value` |
| `result` | 48 | `status`、`frames_written`、`scene_cut`、`cut_diff`、`wall_ms/gpu_ms/evaluate_ms` |

所有结构体首字段是 `struct_size`，`reserved` 必须为 0（`desc.flags` 的 bit8 `VDLSSG_DESC_QUIET` 例外）；声明在 `pk_abi.h`，两侧各一份、**逐字节一致**
（`vs-dlssg/src/pk_abi.h` ↔ `mpv-src/video/filter/pk_abi.h`），改必须同步改并两侧编译。

### 2.4 fence 与跨 API 同步（最容易做错的一条）

- 滤镜在 `submit` **之前**已把 prev/cur 拷进共享纹理，并在 `ID3D11Fence` 上 `Signal(fence_value)`；
  同一个 fence 以 NT 句柄传出。
- 引擎必须在自己执行的队列/上下文里 **`Wait(fence, fence_value)`**，不能用 CPU 睡眠、轮询或「大概已经好了」。
  共享纹理在 D3D11 拷贝与引擎读取之间没有隐式排序。
- `fence_value` 必须严格单调递增；重复值应判 `E_FORMAT`（`bridge_pipeline.cpp:240-243` 的做法）。
- **反向没有 fence**：ABI 5 不给输出加完成信号。**`result` 返回时，输出纹理必须已经写完且对滤镜可见**——
  滤镜紧接着用 D3D11 `CopySubresourceRegion` 把它们拷进池帧，中间没有任何等待。
  DLSS-G 靠 `runPass(..., sync)` 同步；CPU 引擎必须在 `result` 之前把上传也同步完（见 §5.4）。

### 2.5 结果与错误码

- `frames_written` 成功时必须等于 `out_count`；`scene_cut=1` 时滤镜丢弃全部生成帧、只发源帧。
- 滤镜把错误码分成四类（`vf_playkit.c` 的 `pk_pair_failed()`）：

| 返回 | 滤镜行为 |
| --- | --- |
| `E_ABI` / `E_FORMAT` / `E_ADAPTER` | 立刻永久旁路（配置性问题，重试无意义） |
| `E_DEVICE_REMOVED` | 永久旁路 + 关 bridge（设备级故障） |
| `E_TIMEOUT` | 丢当前在飞的对（cancel + zombie 回收），桥保持打开；OSD/`MP_WARN` 提示，后续帧继续尝试 |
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

> 5.1–5.9 记录的是接入前的分析与 CPU 中转方案，保留作对照；**最终实现是 §5.10 的零拷贝路径**，
> 下面的 staging 读回、planar 中转、CPU 打包都不在最终代码里。

### 5.1 现在的四个缺口

| 缺口 | 证据 |
| --- | --- |
| `vvfg.dll` 没有 ABI 5 导出 | vvfg 目标须编入 `bridge*.cpp` / `vfg_bridge*.cpp` / `dispatch.cpp`；`build.bat` 分别对应 `FG_PLUGIN_VDLSSG` 与 `FG_PLUGIN_VVFG` |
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

> 实际实现选了这条保守路线：`vfg_bridge.cpp`（导出层）+ `vfg_bridge_gpu.cpp`（D3D11/CUDA 执行体），
> `dispatch.cpp` 与 `pk_abi.h` 复用；没有拆 `bridge_base`。两份导出层的参数校验目前在
> `vs-dlssg/src/bridge_pipeline.cpp` 与 `vs-dlssg/src/vfg_bridge.cpp` 各一份，改 ABI 时要一起改。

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

零 LUID 只可能来自旧 ABI 3 调用方；ABI 5 必须按 LUID 选卡，跨卡打开共享句柄正是双卡机 device removed 的根因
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

`caps.max_multi` 当前报 `min(6, desc.max_multi)`（滤镜上限与输出槽一起卡在 6）；要真上 8×，必须同时改滤镜钳位、
`PK_MAX_OUT`、`pk_device` 的 `out[4][5]` 尺寸、桥的 `max_multi` 和菜单——而且 8 张/对的成本
（1080p multi=6 已经 15.6 ms/对）大概率超 60 fps 预算，**不建议作为接入前提**。

### 5.7 会话与内存

- `VfgSession::acquire` 是进程级单例：一进程只允许一种尺寸/布局/模型档（`mode`），不同会直接报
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

### 5.8 性能预算（CPU 中转估算，留作对照；实际采用 §5.10 的零拷贝）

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
| M0 | `bridge_base` 拆分 + vvfg 导出空壳（query 报 VFG 能力，open 成功、submit 返回 `E_UNSUPPORTED`） | `dumpbin /exports`；mpv 日志出现 `bridge ABI 5 engine=3` 后旁路 |
| M1 | D3D11 打开 prev/cur，读回并正确 deinterleave；输出填纯色 | 与 VS 预设逐帧对比（同参数） |
| M2 | 接 `VfgSession::generate`，multi=2 全链路 | 帧数 = 2×，pts 单调，无花屏 |
| M3 | multi 3–6、P010、matrix 5/6/9、seek/reset、切镜 | 验收清单（§8） |
| M4 | 打包进 mpv-playkit、regress `--gpu`、性能记录 | zip 冒烟 |

### 5.10 已实现：零拷贝（GPU 侧，2026-12-02）

最终采用的路径比 §5.8 的 CPU 中转快一倍以上，且没有逐像素的 CPU 工作。代码：

| 文件 | 角色 |
| --- | --- |
| `vs-dlssg/src/vfg_bridge.cpp` | ABI 5 导出层（13 个导出）、desc/format 校验、ticket/dispatch、last_error |
| `vs-dlssg/src/vfg_bridge_gpu.cpp` | 桥自有 D3D11 设备、VideoProcessor、CUDA 互操作、每对执行 |
| `vs-dlssg/src/vfg_bridge.h` | `vfgb::create/attach/configure/check_output/execute/destroy/device` |
| `vs-dlssg/src/dispatch.cpp` | 复用，单线程 FIFO，capacity=2 |
| `vs-dlssg/src/vfg_session.{h,cpp}` | 新增 `acquire(..., void* d3d11Device)`、`prepare`、`generateDevice`、`cudaContext/cudaStream/eightBit`、`deviceSrcSlot/deviceDstSlot` |
| `vs-dlssg/test/probe/vfgbridge.cpp` | 直接驱动 ABI 5 的端到端探针（假 mpv 设备 + 共享 NV12 + 共享 fence） |

每对的数据路径：

```
execute(work):
  context4->Wait(滤镜共享 fence, work.fence_value)
  输入 prev/cur:  OpenSharedResource1 → VideoProcessor Blt → 桥自有 R10G10B10A2 纹理
                  （矩阵 601/709/2020 走 ColorSpace1；limited/full 按格式）
  Flush + 等 GPU 完成 → CUDA map 纹理 → cuMemcpy2DAsync_v2 → 线性 src[0]/src[1]
  session->generateDevice(multi-1):
      栈上 VfgImage 描述符直接绑定 src[0]/src[1]，FrameMultiplier=multi，
      FrameIndex=1..count 逐张 Run 到线性 dst[i]，末尾 streamSynchronize
  输出:  CUDA linear → texture（cuMemcpy2DAsync_v2）→ VideoProcessor Blt → 共享输出纹理
  Flush + 等 GPU 完成 → 填 frames_written/wall_ms/evaluate_ms
```

为什么必须这样，而不是把共享纹理直接注册给 CUDA（本机探针逐条验证）：

1. **共享纹理注册一律失败**：`MISC_SHARED` / `MISC_SHARED_NTHANDLE` 的纹理，
   `cuGraphicsD3D11RegisterResource` 返回 `CUDA_ERROR_INVALID_HANDLE (400)`；同设备的非共享
   R10G10B10A2 / RGBA8 / BGRA8 / R32_UINT 全部成功。所以桥自建 7 张非共享 RGB 纹理（2 输入 + 5 输出）。
2. **CUDA context 必须绑定 D3D11 设备**：`cuCtxCreate_v2` 创建的 context 注册纹理报 INVALID_HANDLE；
   `cuD3D11CtxCreate_v2(&ctx, dev, 0, d3d11Device)` 才行（`vfg_session.cpp` 的 `CudaApi::d3d11CtxCreate`）。
3. **二维拷贝要用 `_v2` 导出**：无版本号的 `cuMemcpy2DAsync` 按旧 `CUDA_MEMCPY2D` 布局解析，
   返回 `CUDA_ERROR_INVALID_CONTEXT (201)`。
4. **颜色必须显式设置，BT.2020 走 ColorSpace1**：`ID3D11VideoContext1` 的
   `VideoProcessorSetStreamColorSpace1/SetOutputColorSpace1` 用 `DXGI_COLOR_SPACE_TYPE`
   表达矩阵（601/709/2020）与范围；旧的 `D3D11_VIDEO_PROCESSOR_COLOR_SPACE` 没有 2020，
   且本机实测 709 的红通道也偏差（Y=128/U=200/V=64 解出 118 而非 63）。ColorSpace1 下
   709 解出 (63,599,1023)、2020 解出 (96,637,1023)，与公式一致（`vpc2020.cpp`）。
   没有 `ID3D11VideoContext1` 时回退旧 API（2020 会退化为 709）。
5. **VideoProcessor 可直接用共享纹理做视图**：`CreateVideoProcessorInputView` /
   `CreateVideoProcessorOutputView` 作用在 `OpenSharedResource1` 打开的 NV12 上均成功，
   所以输入/输出都不需要再拷一层。

实测（RTX 3080；探针 `vfgbridge.exe` 与真实 mpv 两种口径一致）：

| 场景 | 每对耗时 | 备注 |
| --- | --- | --- |
| 1080p P010，multi=2 | 4.2–5.2 ms | 含两路输入 + 一张输出 + 同步 |
| 1080p P010，multi=6 | 15.4–15.9 ms | 5 张输出；仍在 60 fps 的 16.7 ms 内 |
| 1080p NV12，multi=2（mpv） | — | `--untimed` 600 帧约 3.5 s（≈171 fps 输出） |
| 纹理↔线性拷贝 | 0.03–0.08 ms/张 | 1080p，R10G10B10A2 |

**切镜与去重（GPU 度量，2026-12-02；2026-12-30 同步 corr/mae 回退）**：桥用 compute shader 复刻 VS 的 `fg_scene.cpp` 口径——
4 px 采样、9 方向 HOG、`minMag=0.02`、覆盖率 5%、`hog = 0.5*Σ|histA/ΣA − histB/ΣB|`，
另在 HOG 覆盖率门限前计算亮度 `mae/corr` 与纯白闪光标记，统一调用 `fg_scene.h::sceneCutFromMeasure()`；
重复判定是 8×8 采样块（32×32 px）内的最大绝对差。阈值与 VS 默认一致：切镜 0.12、重复 0.005，
由 ABI 5 的 `cut=` / `dup=` 选项传入（0 关闭，`scene_threshold>=1` 也关闭切镜），`VDLSSG_CUT` / `VDLSSG_DUP` 仍可覆盖，
`VDLSSG_MEASURE=0` 关闭度量。整帧不上 CPU，回读 96 字节 HOG/计数缓冲与每个 16×16 线程组 6 个 float 的亮度统计。

- 切镜：`frames_written = count`、`scene_cut = 1`，滤镜按既有逻辑只发源帧（`pk_ring.c:155-165`、`pk_out.c:50`）。
- 重复：桥直接把 prev 拷进各输出（`CopyResource`），不调引擎；`frames_written` 仍等于 `count`。
- 实测（1080p P010）：切镜 0.31–0.62 ms/对、重复 0.31–1.6 ms/对、正常生成 3.1–3.5 ms/对。
- 端到端：`testsrc2`→`mandelbrot` 的 10-bit 片段在第 60 帧硬切，mpv 日志
  `source=67 generated=65`（66 对里 hold 了 1 对），cut 对 `hog=0.377`。
- DLSS-G 走同一套阈值：`ngx_session.cpp` 先算 16×16 tile 的 |luma 差|，切镜用 256 tile 的均值，
  去重用 256 tile 的**最大值**（运动画面的均值会落在 0.005 附近，用均值会误冻结）。
  同片段实测 `thr pair=59 mean=0.1862 max=0.5223` → 只 hold 第 59 对；静态片段每对 `dup=1`。
- 口径边界：与 VS 一样，低梯度覆盖率（纯色、渐隐）的画面 HOG 不单独判切；但当亮度布局明显
  失相关（`mae` 高且 `corr` 低）时由亮度回退判切，近纯白均匀帧则被 `whiteFlash` 排除。
  重复判定会把完全静止的镜头每个间隔都记为重复并拷 prev，画面等价。

caps 与开关：

- `engine=VDLSSG_ENGINE_VFG`、`max_multi = min(6, desc.max_multi)`、`max_outstanding=2`、
  `out_format_mask = NV12|P010`、`flags = ASYNC|YUV_OUT|SCENE_CUT|RECONFIGURE|MULTI_OUTSTANDING|LUID|RESET|FENCE|SETTINGS`（0x1ff）。
- `proxy_dir` 对 VFG 只用于找引擎运行时（NVCVImage / NVVideoEffects / nvVFXVideoFrameGeneration / cudart），
  不要指向 `dlss45`；滤镜只在引擎是 DLSS-G 且目录缺 `version.dll`/`dlssg_sm86` 时告警，
  VFG 目录不会触发该提示（`pk_bridge.c`）。

---

## 6. 形态 C：独立桥 DLL

只在不方便改引擎构建时选：新 DLL 导出 ABI 5，内部 `LoadLibrary` 引擎并调它的入口，自己实现 D3D11 侧。
代价：多一层进程内加载、参数/日志/生命周期全自己管；如果引擎只有 VapourSynth 入口，还会丢掉
`VfgSession` 的会话复用与 sm86 IAT 补丁（需要复制其加载逻辑）。**不推荐**，除非引擎是第三方二进制。

---

## 7. 打包与配置（mpv-playkit）

1. `vs-dlssg/src/build.bat`：vvfg 的源列表已追加 `vfg_bridge.cpp vfg_bridge_gpu.cpp dispatch.cpp`，
   链接行追加 `d3d11.lib`；产物仍是 `vvfg.dll`（`vs-framegen-dlls` 组件已把它打进 `vs-plugins/vvfg.dll`）。
2. `mpv-playkit/manifests/config.yml` 的 `native.entries` 已加入 `vfg_native`：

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
5. **mpv 二进制必须一起更新**：打包版 `dev\mpv`（2026-11-28）的 `vf_playkit` 还没有
   「proxy 可选」和 ABI 5 的完整日志，`multi=2` 会直接报 `cannot load ...version.dll` 后旁路。
   用 `build-mpv.sh`（MSYS2 CLANG64）重建，产物覆盖发布目录的 `mpv.exe` / `mpv.com` / `libmpv-2.dll`。
6. 回归：`python -m build regress --gpu`（不带 `--gpu` 只起进程，不真渲染）；`verify --stage` 会检查
   配置标记区与 `file` 存在。
7. 用户侧切换：`set hwdec d3d11va` 必须先于 `vf set playkit`；换回 VS 预设时命令会带 `set hwdec auto-copy`。

---

## 8. 验收清单

- [ ] `dumpbin /exports vs-plugins/vvfg.dll` 有 12 个必需符号；`query` 报 `engine=3`、
       `max_multi=6`、`out_format_mask=NV12|P010`、`flags=0x1ff`（含 `ASYNC|FENCE|SCENE_CUT|SETTINGS`）。
- [x] 1080p NV12（`sintel_trailer_1080p.mp4`）与 P010（`test_60fps.mp4`），`hwdec=d3d11va`、multi=2/6：
      帧数 = 源×multi，无旁路，日志 `bridge ABI 5 engine=3`；`--untimed` 600 帧约 3.5 s。
- [x] 等值输入（prev=cur）输出 luma 与输入一致（64.0），颜色往返无系统偏移（探针）。
- [x] 切镜/去重（探针 + 端到端）：条纹切镜 `hog=1.000` hold；静止帧 `blockMax=0` 拷 prev；
      `testsrc2`→`mandelbrot` 10-bit 硬切，mpv 66 对里 `generated=65`（hold 1 对）。
- [ ] matrix 5 / 6 / 9 各跑一次并对比 VS 预设：5/6 → BT.601、9/10 → BT.2020（`ColorSpace1`），
      2020 的矩阵已由 `vpc2020.cpp` 验证；HDR（PQ/HLG）的 transfer 由 ColorSpace1 直通（PQ 13↔12，HLG 18↔17）。
- [ ] seek → reset → 继续播放：不残留旧对、不卡死、pts 从新位置重新起算。
- [ ] 窗口/片源尺寸变化：同布局走 configure、跨布局走 close+open；两者都不崩。
- [x] 切镜：开启检测时无跨镜头混帧（cut 对只发源帧）；`VDLSSG_CUT=0` 可关闭并记为已知限制。
- [x] 去重：静止镜头走 prev 拷贝，不调引擎，输出与源一致。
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
8. VFG 单例限制尺寸/布局/模型档（`mode`）；变化必须 close+open，configure 只能改颜色元数据。
9. `VfgSession::generate` 不填 `valid/sceneCut`；不要把它们当有效值用。
10. `build/config.py` 在 `file` 不存在时直接构建失败——先确认 vvfg.dll 进了 stage 再加条目。
11. 同一进程同时加载两个 vvfg 模块（VS 插件 + 桥）会有两套 CUDA context；不要同时开。
12. `pipe` 是滤镜侧在飞对数，不是引擎并发数；引擎执行体是串行的。
13. **共享纹理不能注册给 CUDA**（`MISC_SHARED*` → `CUDA_ERROR_INVALID_HANDLE 400`）。桥必须自建同设备的
    非共享中转纹理；共享纹理只给 VideoProcessor 建视图用。
14. **CUDA context 必须 `cuD3D11CtxCreate_v2` 绑定 D3D11 设备**，`cuCtxCreate` 的 context 注册纹理必失败；
    二维拷贝必须 `cuMemcpy2DAsync_v2`（无版本号导出返回 `CUDA_ERROR_INVALID_CONTEXT 201`）。
15. **VideoProcessor 颜色空间必须显式设置**，否则 YUV→RGB 出现 R=0/G=337/B=0 的错色；
    views 必须活到 GPU 用完（Blt 后不能立刻 Release）。
16. **BT.2020 必须走 `ID3D11VideoContext1`**：旧的 `D3D11_VIDEO_PROCESSOR_COLOR_SPACE` 没有 2020，
    且本机实测 709 红通道也偏；`VideoProcessorSetStreamColorSpace1/SetOutputColorSpace1` 才给出正确的
    601/709/2020 矩阵。`vctx1` 不可用时回退旧 API（2020 退化为 709）。
17. **HDR 已接通，但只做码值直通**：PQ/HLG 片源通过 ColorSpace1 的 `G2084`/`GHLG` 变体进出（PQ 13↔12、HLG 18↔17），
    不再按 G22 误解释。HLG 在 RGB 侧只能用 `RGB_FULL_G22_NONE_P2020` 近似；VFG 在 PQ/HLG 码值上直接插值，
    没有线性化，也没有色调映射，色域受 RGB10A2 限制。

---

## 10. 待定

- **multi 8×** 是否值得（同 §5.6）。
- **HDR 的线性化/色调映射**：当前只保证颜色空间直通；VFG 在 PQ/HLG 码值上插值，严格来说应在
  线性光空间做。要做需要给桥加 PQ/HLG 的 EOTF/OETF LUT 与 16-bit 中转格式。
- **切镜/去重的阈值**：已由 ABI 5 的 `cut=` / `dup=` 选项提供（默认 0.12 / 0.005，与 VS 一致），
  `VDLSSG_CUT` / `VDLSSG_DUP` 环境变量仍可覆盖；`mode=` 同样走 desc，VFG 支持 0/1/2。
- **日志静默**：`log=0` 只关日志、不改行为。每对日志默认已在调试开关之后（`PLAYKIT_DEBUG=0x40`
  或 `VDLSSG_HASH_OUT`），正常播放没有逐对输出；`log=0` 额外把打开摘要与引擎侧调试行一起关掉，
  启动时仍保留一行 adapter 与引擎模型加载摘要。耗时统计走 `PLAYKIT_DEBUG=0x2`，不受影响。
- **调试日志的出口**：stderr 是启动方继承的管道/控制台，逐行 `fprintf` 是同步写，管道满或控制台
  被选中时会卡住渲染线程。设置 `VDLSSG_LOG_FILE=<path>` 可把引擎侧逐对/诊断行改写到 1 MiB 全缓冲
  文件（`fg_debug_log.h`），渲染线程只写用户态缓冲，约上万行才落一次盘；错误路径仍直写 stderr，
  `log=0` 仍然优先（两者都不输出）。
- **设置界面入口**：右键菜单「原生滤镜 → 日志」提供 跟随默认 / 详细(`log=1`) / 静默(`log=0`)，
  状态与倍数一起存在 `~~/_cache/k7f_multi.json`；改动只对当前/下次应用原生滤镜生效，
  已在播放的滤镜会按新参数重建。
- **原生滤镜与 VS vfg 预设互斥**：同一进程共用 `VfgSession` 单例，布局不同直接报错旁路；
  是否在 UI 层提示/自动重开属于既有行为，未改。
