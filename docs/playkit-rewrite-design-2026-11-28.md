# 原生滤镜重写设计（vf_playkit + bridge ABI 4，2026-11-28）

状态：设计定稿，待实现。
范围：`mpv-src/video/filter/vf_playkit.c`（2037 行，基线 `31c0b2e`）整体重写 + `vs-dlssg/src/bridge.cpp`（192 行，基线 `b9294b9`）接口重设计。
参考实现：the-database/mpv 的 `video/filter/vf_animejanai.c`（master，3292 行）。本文中凡引用它都写 `vf_animejanai.c:<行>`。

本文只做设计，不含实现代码；所有 `文件:行号` 指向当前工作树（未修改），可作为实现前的定位锚点。

---

## 0. 结论摘要

| 项 | 决定 |
| --- | --- |
| 线程模型 | **删除 4 个 worker + 1 个 watchdog**，改回"filter 线程单线程 + 未来帧窗口 + ticket"（上游 `vf_animejanai.c:296-311`、`vf_animejanai.c:2865-2879` 的模型）；引擎的 process 本身是同步的，异步性由 bridge 内的一个 dispatch 线程提供（§3.11） |
| 等待方式 | 引擎侧 fence + `WaitForSingleObject`，**禁止 `GetData`+`Sleep(0)` 自旋** |
| 输出路径 | **引擎直接写 NV12/P010 共享纹理**，filter 只做一次 `CopySubresourceRegion`；**删除 VideoProcessor 整段**（含两段式补丁） |
| 色彩 | 矩阵/范围/色度位置由源帧 params 推导后**显式声明给引擎**；transfer/primaries 只做元数据透传（YUV↔RGB 变换与 transfer 无关） |
| 生成帧 params | 由源帧 params 逐帧整份拷贝（`img->params = src->params`），禁止 `guess_csp` 覆盖 |
| ABI | 新增 ABI **4**：显式格式声明 + 能力协商 + 排队式 submit/wait/poll/result + reset/cancel + 共享 fence；ABI 3 导出保留为兼容壳 |
| 失败处理 | 一律**旁路**（pass-through），永不 `mp_filter_internal_mark_failed` 让 mpv 禁用整条链 |
| 诊断 | 九个 env 开关合并为 `PLAYKIT_DEBUG=<hex mask>`；`PLAYKIT_DSTSTAT` 保留为一次性别名 |
| 模块 | `vf_playkit.c` + 5 对 `pk_*.{c,h}` + 1 个 ABI 头，单文件均 < 500 行 |

---

## 1. 目标 / 非目标

### 1.1 目标

1. **消除 7 个已知缺陷**（见 §1.3 的对照表），每条都能在本文找到唯一承担机制。
2. 滤镜与 bridge 的契约**显式化**：输入/输出格式、矩阵、范围、色度位置、multi 上限、能力全部由结构体声明，不再靠"ABI 号 ≥2 就猜引擎会写 YUV"（现状 `vf_playkit.c:604-628`）。
3. 单文件拆分为职责清晰、每个 < 500 行的模块，并在 `mpv-src/meson.build` 登记（§2.4）。
4. 保留现有吞吐（1080p 2× ≈180 fps，`docs/vf-playkit-pipeline-2026-11-25.md:67`），seek 不再有 1–2 s 卡顿。
5. 每个对外行为都有数值化断言，另加真实素材主观确认（§9）。

### 1.2 非目标

- **不做 CUDA / Vulkan / Vulkan-interop 路径**。本项目只有 D3D11 输入（`vf_playkit.c:452-481` 只接受 `IMGFMT_D3D11` + NV12/P010）。上游的 `vk_held`（`vf_animejanai.c:530`）、CUDA stream/event（`vf_animejanai.c:250-258`）、`aji slot` 语义（`vf_animejanai.c:2601`、`vf_animejanai.c:3003-3015`）一律不照搬。
- **不实现 8 倍以上/分数倍插帧**。上游的 RIFE 输出网格 `rife_num/rife_den`（`vf_animejanai.c:346-358`）是另一个特性的复杂度，playkit 只需要整数 multi。
- **不改引擎的 NGX/FSR4 调用本身**（`vs-dlssg/src/ngx_session.cpp` 的 `generateTexturesMulti` 逻辑保持不变），只在其外包一层新 bridge。
- **不做"帧级结果缓存"**（`docs/keep-session-across-seek-2026-11-27.md:69-79` 已评估过，收益/风险不划算）。
- **不引入 VideoProcessor / D3D11 Video API**（§5.5 论证）。这是主动删除，不是遗漏。
- 不改 `参考插件/`、`archive/`、`ref/` 下任何文件（只读参考）。

### 1.3 已知缺陷 → 承担机制（自检表）

| # | 缺陷（现状证据） | 本设计的机制 | 章节 |
| --- | --- | --- | --- |
| ① | 生成帧偏亮/发绿/忽明忽暗：引擎输出 full-range RGBA，P2020 不做 studio 压缩，两段式 VP 补丁（`vf_playkit.c:1004-1008`、`vf_playkit.c:1629-1664`） | 引擎直写 YUV，量化参数由 `fg::yuvQuant` 按**声明**的 full_range 生成（`d3d12_ctx.cpp:927-944`）；VP 与两段式整体删除 | §5.2 §5.5 |
| ② | 生成帧 params 与源帧不一致 → VO 每源帧重建 ~10 ms（`docs/playkit-hdr-colorspace-2026-11-27.md:125-142`） | out params 在 configure 时算一次，逐帧 `img->params = src->params`，且禁止 `guess_csp` 覆盖 | §5.6 |
| ③ | ABI1 引擎只写 RGBA8 而滤镜建 P010 → 越界 → `DEVICE_REMOVED` → 滤镜被禁用（`docs/playkit-engine-abi-2026-11-28.md:18-20`） | ABI 4 强制**声明输出格式**；引擎在写之前校验共享纹理 desc，不匹配返回 `VDLSSG_E_FORMAT`；滤镜按"单对失败→旁路"处理，不再 `mark_failed` | §3.6 §7 |
| ④ | seek 后 bridge 保留但引擎流未 reset，`pair` 单调递增 → 命中上一条流缓存（`bridge.cpp:130-140`、`ngx_session.cpp:1920-2078` 无 reset API） | 新增 `vdlssg_bridge_reset` + 输入带 `stream_id`；filter 每次 seek 重置 ring、refqueue、pair/stream 计数 | §3.8 §6.2 |
| ⑤ | `reset()` 里 join 所有 worker，阻塞 seek（`vf_playkit.c:909-934`） | 没有 worker 线程可 join；seek 只需 cancel 少量 ticket（GPU 上最多 depth 对） | §4.6 §6.2 |
| ⑥ | `pk_pump` 里 `pk_submit` 失败分支未 `mp_frame_unref(&frame)`（`vf_playkit.c:1887-1897`） | 所有权规则：`pk_ring_submit()` 成功即接管引用，失败前必须 unref；实现清单里作为强制 review 项 | §4.7 |
| ⑦ | 每对阻塞往返 + `GetData+Sleep(0)` 忙等，吞吐只有 vpy 路径 1/3（`vf_playkit.c:734-776`） | 未来帧窗口 + ticket 事件 + 共享 fence 等待，零自旋；引擎串行由 bridge 的 dispatch 线程吸收（§3.11） | §4.2 §4.4 |
| ⑧ | `bridge.cpp:101-104` 丢弃传入 LUID、强制 `adapterIndex=0`（双卡设备移除） | LUID 是 ABI 4 desc 的**必填字段**，引擎按 LUID 解析 adapter index 并 `adapterAuto=false` | §3.9 |
| ⑨ | 诊断代码（hash/luma dump）混在主线，7 个 env 开关（`vf_playkit.c:965-974`、`vf_playkit.c:1284-1446`） | 全部移到 `pk_diag.c`，统一 `PLAYKIT_DEBUG` mask，热路径上只有一次整数与运算 | §8 |

---

## 2. 模块划分

### 2.1 文件清单与行数预算

目录：`mpv-src/video/filter/`。预算按"实现者写完 + 注释"估，硬上限 500。

| 文件 | 职责 | 行数预算 |
| --- | --- | ---: |
| `vf_playkit.c` | 滤镜注册、选项表、priv、`process()` 状态机、refqueue 驱动、outq、与 mpv 生命周期回调的接线 | 420 |
| `pk_abi.h` | ABI 4 的 C 结构体/常量/错误码镜像（与引擎侧同一份内容，双向 `static_assert`）；已落地 237 行（含注释） | 211 |
| `pk_bridge.h` | `struct pk_format`、`struct pk_bridge`、`enum pk_result`、bridge 外观 API（含 fence 参数） | 150 |
| `pk_bridge.c` | 路径解析、proxy/`version.dll` 加载顺序、符号解析、能力协商、open/configure/submit/wait/poll/result/reset/cancel/close 的薄封装、错误映射 | 440 |
| `pk_device.h` | `struct pk_device`（D3D11 设备/上下文/LUID/纹理/输出池/共享 fence） | 100 |
| `pk_device.c` | 从 hw frames ctx 采纳设备、共享纹理与 NT handle、输出 AVHW pool、`mp_image` 物化、`ID3D11Device5` fence 与 `Signal` | 340 |
| `pk_ring.h` | `struct pk_submission`、`struct pk_ring` | 110 |
| `pk_ring.c` | 提交队列、等待/轮询取出、取消与丢弃、帧物化、计数与背压 | 320 |
| `pk_color.h` | `struct pk_format` 推导与 out params 应用 | 70 |
| `pk_color.c` | mpv params → 矩阵/范围/色度位置/bits，out params 计算，等效 DXGI 色彩空间（仅诊断） | 260 |
| `pk_diag.h` | debug mask 位定义与日志宏 | 60 |
| `pk_diag.c` | 分级日志、计时、luma/chroma 回读、纹理 hash、PPM dump、生命周期事件 | 250 |
| 合计 | 6 个 .c（2 030）+ 6 个 .h（701） | **2 731**（现状 2 037） |

不超预算的拆分理由：`pk_bridge.c` 与 `pk_device.c` 都以"系统 API 调用 + 错误字符串"为主，无算法；`pk_ring.c` 的复杂度集中在引用所有权，注释占比高。六个 .c 均无跨模块 static 状态。

> 注（v2）：dispatch 线程**不在**滤镜侧——它在引擎 DLL 里（`vs-dlssg/src/dispatch.cpp`，§2.5、§3.11）。滤镜侧因此仍然"零后台线程"，`pk_bridge.c` 的 submit/wait 只是对导出函数的薄封装。

### 2.2 依赖方向（单向，无环）

```
vf_playkit.c
  ├─ pk_color.h   (纯计算，无 mpv filter 依赖，只依赖 mp_image_params)
  ├─ pk_ring.h    → pk_device.h, pk_bridge.h
  ├─ pk_device.h  → avutil hwcontext_d3d11va, d3d11
  ├─ pk_bridge.h  → pk_abi.h
  └─ pk_diag.h
pk_ring.c → pk_bridge.c → (运行时加载的 vdlssg.dll，ABI 4)
```

`pk_color` 不得 include d3d11.h（便于单测/在无 GPU 环境编译检查）；DXGI 常量以整数形式在 `pk_format.dxgi_format` 中传递。

### 2.3 头文件公开接口

#### 2.3.1 `pk_abi.h`（与 `vs-dlssg/src/pk_abi.h` 字节一致）

```c
#define VDLSSG_BRIDGE_ABI 4

#define VDLSSG_CAP_ASYNC            0x0001u  /* submit/wait/poll/result 可用（bridge dispatch 线程） */
#define VDLSSG_CAP_YUV_OUT          0x0002u  /* 引擎可直写 NV12/P010 */
#define VDLSSG_CAP_SCENE_CUT        0x0004u  /* result.scene_cut 有效 */
#define VDLSSG_CAP_RECONFIGURE      0x0008u  /* 尺寸/格式可原地重配 */
#define VDLSSG_CAP_MULTI_OUTSTANDING 0x0010u /* bridge 队列可容纳 >1 个未完成 ticket（引擎仍串行） */
#define VDLSSG_CAP_LUID             0x0020u  /* 按 LUID 选卡 */
#define VDLSSG_CAP_RESET            0x0040u  /* reset 会清历史 */
#define VDLSSG_CAP_FENCE            0x0080u  /* 接受 VDLSSG_IN_FENCE（共享 fence 排序）；ABI 4 必置 */

#define VDLSSG_IN_FENCE  0x0001u             /* input->fence_handle/fence_value 有效；ABI 4 必置 */

#define VDLSSG_OUT_NV12  0x01u
#define VDLSSG_OUT_P010  0x02u
#define VDLSSG_OUT_RGBA8 0x04u

enum vdlssg_status {                 /* 所有 int 返回值的取值 */
    VDLSSG_OK = 0,
    VDLSSG_E_INVALID_ARG   = 1,
    VDLSSG_E_ABI           = 2,
    VDLSSG_E_FORMAT        = 3,      /* 共享纹理 desc 与声明不符 */
    VDLSSG_E_ADAPTER       = 4,
    VDLSSG_E_DEVICE_REMOVED= 5,
    VDLSSG_E_ENGINE        = 6,
    VDLSSG_E_TIMEOUT       = 7,
    VDLSSG_E_UNSUPPORTED   = 8,
    VDLSSG_E_BUSY          = 9,
    VDLSSG_E_OOM           = 10,
    VDLSSG_E_CANCELLED     = 11,
};
enum vdlssg_engine { VDLSSG_ENGINE_DLSS = 1, VDLSSG_ENGINE_XESS,
                     VDLSSG_ENGINE_VFG, VDLSSG_ENGINE_FSR4 };
```

结构体定义见 §3.2（本文只有一处定义来源，避免两处漂移）。

#### 2.3.2 `pk_color.h`

```c
struct pk_format {
    int      width, height;
    int      dxgi_format;   /* DXGI_FORMAT_NV12 / DXGI_FORMAT_P010 */
    int      bits;          /* 8 / 10 */
    int      sub_w, sub_h;  /* 2 / 2 */
    int      full_range;    /* 0 = studio(limited), 1 = full */
    int      matrix;        /* VS 编号：1/5/6/7/9/10 */
    int      primaries;     /* VS 编号，仅元数据 */
    int      transfer;      /* VS 编号，仅元数据 */
    int      chroma_location; /* 0 = left（引擎唯一实现） */
    bool     valid;
};

/* 从 mpv 的源帧 params + hw_subfmt 推导契约；不可支持时 valid=false 并给出原因。 */
struct pk_format pk_color_resolve(struct mp_log *log, const struct mp_image_params *p,
                                  int hw_subfmt, int w, int h);
/* 尺寸/格式变化时需要重建设备资源，矩阵/范围变化只需重配。 */
bool pk_color_same_layout(const struct pk_format *a, const struct pk_format *b);
bool pk_color_same_contract(const struct pk_format *a, const struct pk_format *b);
/* 逐帧把源帧 params 整份搬到生成帧，禁止 guess_csp。 */
void pk_color_apply_out_params(struct mp_image *dst, const struct mp_image_params *src,
                               int hw_subfmt);
/* 诊断用：契约等价于哪个 DXGI_COLOR_SPACE_TYPE（保持既有日志/测试口径）。 */
void pk_color_equivalent_cs(const struct pk_format *in, uint32_t *in_cs, uint32_t *out_cs);
```

#### 2.3.3 `pk_bridge.h`

```c
enum pk_result {
    PK_OK = 0, PK_ERR_INVALID, PK_ERR_ABI, PK_ERR_FORMAT, PK_ERR_ADAPTER,
    PK_ERR_UNSUPPORTED, PK_ERR_TIMEOUT, PK_ERR_BUSY, PK_ERR_ENGINE,
    PK_ERR_DEVICE_REMOVED, PK_ERR_OOM, PK_ERR_CANCELLED, PK_ERR_IO,
};

struct pk_caps {
    int abi, engine, max_multi, max_outstanding;  /* max_outstanding = bridge 队列容量 */
    unsigned out_format_mask, flags;
};

struct pk_bridge_desc {
    const wchar_t *dll_path;     /* 已解析绝对路径 */
    const wchar_t *proxy_dir;    /* 可为 NULL；非 NULL 时先驻留 version.dll */
    uint32_t luid_low, luid_high;
    uint32_t adapter_index;      /* 0xFFFFFFFF = 由 LUID 解析 */
    struct pk_format in, out;
    int max_multi;
};

struct pk_bridge;   /* 不透明 */

int  pk_bridge_open(struct mp_log *log, const struct pk_bridge_desc *d, struct pk_bridge **b);
void pk_bridge_close(struct pk_bridge **b);
const struct pk_caps *pk_bridge_caps(const struct pk_bridge *b);
int  pk_bridge_configure(struct pk_bridge *b, const struct pk_format *in,
                         const struct pk_format *out);
int  pk_bridge_submit(struct pk_bridge *b, void *prev_handle, void *cur_handle,
                      void *const *out_handles, int out_count, int multi,
                      int64_t pair_index, void *fence_handle, uint64_t fence_value,
                      uint64_t *ticket);
int  pk_bridge_poll(struct pk_bridge *b, uint64_t ticket);      /* 1 ready 0 pending <0 err */
int  pk_bridge_wait(struct pk_bridge *b, uint64_t ticket, int timeout_ms);
/* 取该 ticket 的结果；成功后 ticket 失效。 */
int  pk_bridge_result(struct pk_bridge *b, uint64_t ticket,
                      struct vdlssg_bridge_result *res);
int  pk_bridge_cancel(struct pk_bridge *b, uint64_t ticket);
int  pk_bridge_reset(struct pk_bridge *b);
int  pk_bridge_new_stream(struct pk_bridge *b, uint64_t *stream_id);
const char *pk_bridge_last_error(const struct pk_bridge *b);
```

#### 2.3.4 `pk_device.h`

```c
struct pk_tex {
    ID3D11Texture2D *tex;
    HANDLE handle;          /* SHARED_NTHANDLE，跨进程共享给 D3D12 */
    int w, h, dxgi_format;
};

struct pk_device {
    AVBufferRef *av_ref;        /* AVHWDeviceContext(D3D11VA)，持有解码器设备 */
    ID3D11Device *dev;          /* borrowed */
    ID3D11DeviceContext *ctx;   /* borrowed */
    LUID luid;
    AVBufferRef *out_pool;      /* 生成帧用的 AVHWFramesContext */
    ID3D11Fence *fence;         /* 共享 fence（D3D11.4），filter 持有 */
    HANDLE fence_handle;        /* 其 NT 共享句柄，随每次 submit 传给引擎 */
    uint64_t fence_value;       /* 单调递增，每对 +1 */
    struct pk_tex in[2];        /* 每提交槽的输入 staging（filter 侧写） */
    struct pk_tex pool_out[8];  /* 输出纹理，与 out_pool 帧一一对应（按句柄索引） */
    int out_n;
    struct pk_format out_fmt;
};

int  pk_device_adopt(struct mp_log *log, struct pk_device *d, AVBufferRef *hwctx_ref);
void pk_device_uninit(struct pk_device *d);
int  pk_device_tex_alloc(struct pk_device *d, struct pk_tex *t, const struct pk_format *f,
                         int bind_flags);
void pk_device_tex_free(struct pk_tex *t);
int  pk_device_out_pool_update(struct pk_device *d, const struct pk_format *f);
/* 共享 fence：QI ID3D11Device5/ID3D11DeviceContext4，建 D3D11_FENCE_FLAG_SHARED 并取 NT 句柄。
   设备不支持 D3D11.4 时返回 <0（调用方旁路，禁止用 Flush 兜底）。 */
int  pk_device_fence_init(struct pk_device *d);
void pk_device_fence_uninit(struct pk_device *d);
/* 在 immediate context 上 Signal(fence, ++d->fence_value) 并返回新值。 */
int  pk_device_fence_signal(struct pk_device *d, uint64_t *value);
/* 返回的 mp_image 的 planes[0] 是 ID3D11Texture2D*，planes[1] 是 subresource 索引 */
struct mp_image *pk_device_alloc_out(struct pk_device *d);
void *pk_device_handle_for(struct pk_device *d, struct mp_image *img); /* dst → NT handle */
```

#### 2.3.5 `pk_ring.h`

```c
struct pk_submission {
    struct mp_image *src;      /* borrowed：refqueue 窗口保证存活 */
    struct mp_image *prev;     /* borrowed */
    struct mp_image *out[PK_MAX_OUT];  /* 自有：来自 out_pool */
    int out_count;
    void *out_handle[PK_MAX_OUT];
    uint64_t ticket;
    uint64_t fence_value;      /* 该对输入拷贝的完成值（submit 时传入） */
    int64_t pair;
    int state;                 /* SUBMITTED / READY / FAILED / CANCELLED */
};

struct pk_ring {
    struct pk_submission slot[PK_MAX_DEPTH];
    int n;
    int64_t pair_next;
};

void pk_ring_init(struct pk_ring *r);
bool pk_ring_full(const struct pk_ring *r);
bool pk_ring_empty(const struct pk_ring *r);
struct pk_submission *pk_ring_back(struct pk_ring *r);
/* 成功返回 0 并接管 out[] 引用；失败返回 <0 且 unref 已有引用（缺陷⑥的落地处）。 */
int  pk_ring_submit(struct pk_ring *r, struct pk_bridge *b, struct pk_device *d,
                    struct pk_format *fmt, struct mp_image *src, struct mp_image *prev,
                    int multi);
/* 等 ring[0] 的 ticket（阻塞在 fence 上），成功则把 slot 移出到 *out。 */
int  pk_ring_pop(struct pk_ring *r, struct pk_bridge *b, struct pk_submission *out,
                 struct vdlssg_bridge_result *res);
void pk_ring_drop_all(struct pk_ring *r, struct pk_bridge *b);  /* cancel + unref */
```

`PK_MAX_DEPTH 4`、`PK_MAX_OUT 5` 沿用现状（`vf_playkit.c:42-43`）；`depth ≤ PK_MAX_DEPTH`，`multi-1 ≤ PK_MAX_OUT`。

#### 2.3.6 `pk_diag.h`

```c
#define PK_DBG_TRACE  0x001u
#define PK_DBG_TIMING 0x002u
#define PK_DBG_COLOUR 0x004u
#define PK_DBG_STATS  0x008u
#define PK_DBG_HASH   0x010u
#define PK_DBG_DUMP   0x020u
#define PK_DBG_ABI    0x040u
#define PK_DBG_LIFE   0x080u

unsigned pk_debug_mask(void);              /* 每进程解析一次 */
bool pk_debug(unsigned bit);
void pk_log(struct mp_log *log, unsigned bit, const char *fmt, ...);   /* MP_MSG 分级 */
void pk_diag_contract(struct mp_log *log, const struct pk_format *in, const struct pk_format *out);
void pk_diag_luma(struct mp_log *log, const char *tag, int idx,
                  ID3D11Device *dev, ID3D11DeviceContext *ctx,
                  ID3D11Texture2D *tex, const struct pk_format *fmt);
void pk_diag_hash(struct mp_log *log, const char *tag, int idx, ID3D11Device *dev,
                  ID3D11DeviceContext *ctx, ID3D11Texture2D *tex, const struct pk_format *fmt);
```

#### 2.3.7 dispatch 线程的归属（不在本文件清单内）

dispatch 线程属于**引擎 DLL**（`vs-dlssg/src/dispatch.cpp`），由 `vdlssg_bridge_open` 创建、`vdlssg_bridge_close` 销毁；滤镜侧没有任何后台线程。滤镜的 `pk_bridge.c` 只做导出函数的薄封装（入队、等 ticket 事件）。契约见 §3.11，文件预算见 §2.5。

### 2.4 meson 登记

现状把滤镜挂在 `d3d-hwaccel` 分支里（`mpv-src/meson.build:1440-1444`）：

```meson
if features['d3d-hwaccel']
    sources += files('video/d3d.c',
                     'video/filter/vf_d3d11vpp.c',
                     'video/filter/vf_playkit.c')
endif
```

改为（同一分支内追加 6 个 .c；mpv 的 meson 不登记头文件，`meson.build:225-227` 同目录也只列 .c）：

```meson
if features['d3d-hwaccel']
    sources += files('video/d3d.c',
                     'video/filter/vf_d3d11vpp.c',
                     'video/filter/vf_playkit.c',
                     'video/filter/pk_bridge.c',
                     'video/filter/pk_device.c',
                     'video/filter/pk_ring.c',
                     'video/filter/pk_color.c',
                     'video/filter/pk_diag.c')
endif
```

不新增依赖：`pk_device.c` 用的 `d3d11.h`/`d3d11_3.h`（`ID3D11Fence`/`ID3D11Device5`）/`dxgi1_2.h`/`libavutil/hwcontext_d3d11va.h` 已由 `video/d3d.c` 与 `vf_d3d11vpp.c` 引入同一编译单元集合（`meson.build:1441-1442`）；`version.dll` 仍是运行时 `LoadLibrary`（`vf_playkit.c:534-597` 的既有做法）。滤镜侧不建线程；dispatch 线程与 `_beginthreadex` 在引擎侧（`vs-dlssg/src/dispatch.cpp`）。

构建入口不变：`powershell -File work\build_mpv.ps1`（`docs/playkit-hdr-colorspace-2026-11-27.md:174-179`）；新增 .c 后需要 `meson setup --reconfigure` 或删 `mpv-src/build-msys` 由脚本重建。

### 2.5 `vs-dlssg` 侧新增文件

| 文件 | 职责 | 预算 |
| --- | --- | ---: |
| `pk_abi.h` | 与 mpv 侧字节一致的结构体 + `static_assert(sizeof(...))`（已落地 237 行，含注释） | 211 |
| `dispatch.h` | ticket / FIFO / dispatch 线程接口（引擎侧） | 85 |
| `dispatch.cpp` | 线程体、FIFO 槽位与墓碑、per-ticket 事件、SEH 保护、cancel 三态、reset 排空、5 s 退出上限与 abandoned 标记 | 233 |
| `bridge_internal.h` | `bridge.cpp` 与 `bridge_pipeline.cpp` 之间的私有边界：`struct Bridge`、格式校验/`open`/执行入口的前置声明、共享句柄与 fence 缓存的所有权约定（不导出） | 69 |
| `bridge.cpp` | **导出层**：13 个 ABI 4 导出 + 4 个 ABI 3 兼容壳的函数体、参数校验（`struct_size`/空指针/`adapter_index`）、错误文本、`last_error`、`close` 的回收顺序 | 299 |
| `bridge_pipeline.cpp` | **执行层**：`open` 的适配器/会话建立、`configure` 重配、per-ticket 执行（打开 fence → `queue->Wait` → `generateTexturesMulti` → 填 result）、输出纹理与共享句柄的 `D3D12_RESOURCE_DESC` 校验 | 363 |

**`bridge.cpp` 为什么拆成两个 .cpp**（v3 新增）：导出层与执行层相加会突破 500 行硬限（实测 299 + 363 = 662）。边界按"是否能被导出函数直接调用"划分：`bridge.cpp` 只做 ABI 表面（签名/校验/错误文本/生命周期），`bridge_pipeline.cpp` 只做 D3D12/引擎动作，两者仅通过 `bridge_internal.h` 里的 `struct Bridge` 与 3 个私有函数交流，不共享 static 状态。

四个 .cpp 与两个 .h 均 < 500；`pk_abi.h` 的 211 行不计入"单文件实现逻辑"上限（纯声明）。两侧都在文件头注明"canonical copy: mpv-src/video/filter/pk_abi.h，改动必须同步，靠 static_assert 与 §9 的 N1 用例把关"。

---

## 3. bridge 接口契约（ABI 4）

### 3.1 设计原则

1. **声明式**：滤镜说清"我有什么输入、我建了什么输出纹理"；引擎不猜、不推导。
2. **失败廉价**：任何一个契约不满足都返回明确错误码，滤镜降级为旁路，绝不写越界（缺陷③）。
3. **排队优先**：`submit` 只入队并立刻返回 ticket；真正的引擎调用由 bridge 的 dispatch 线程串行执行（引擎内部同步，§3.11）；`wait` 阻塞在该 ticket 的事件上，`poll` 供将来做非阻塞取回。
4. **排序显式化**：跨 API（D3D11 写 / D3D12 读）的顺序由滤镜传入的共享 fence 保证，不依赖隐式行为，不设"待实测"项（§4.3）。
5. **无隐藏状态**：seek/reset 有显式 API，`stream_id` 随每次 reset 递增，引擎丢弃历史（缺陷④）。
6. **结构体可增长**：每个跨边界结构体首字段是 `struct_size`，引擎按调用方给的尺寸读取，绝不越读。

### 3.2 结构体布局（精确，含尺寸/对齐）

所有结构体：C 布局、自然对齐、无 `#pragma pack`、只含定宽整数/指针。下面给出 x64 下的偏移与 `sizeof`，两侧 `static_assert` 必须一致。

```c
/* 48 bytes, align 4 */
struct vdlssg_bridge_caps {
    uint32_t struct_size;      /*  0 = sizeof(struct vdlssg_bridge_caps) */
    uint32_t abi;              /*  4 = 4 */
    uint32_t engine;           /*  8 enum vdlssg_engine */
    uint32_t max_multi;        /* 12 引擎单次能出的最大帧数（含源帧） */
    uint32_t max_outstanding;  /* 16 bridge 队列可容纳的未完成 ticket 数（≥1）；引擎仍一次执行一个 */
    uint32_t out_format_mask;  /* 20 VDLSSG_OUT_* 位图 */
    uint32_t flags;            /* 24 VDLSSG_CAP_* */
    uint32_t reserved[5];      /* 28..47 必须为 0 */
};

/* 56 bytes, align 4 */
struct vdlssg_bridge_format {
    uint32_t struct_size;      /*  0 = 56 */
    uint32_t width;            /*  4 */
    uint32_t height;           /*  8 */
    uint32_t dxgi_format;      /* 12 DXGI_FORMAT_NV12(103) / P010(104) */
    uint32_t bits;             /* 16 8 / 10 */
    uint32_t sub_w;            /* 20 2 */
    uint32_t sub_h;            /* 24 2 */
    uint32_t full_range;       /* 28 0 = studio, 1 = full */
    int32_t  matrix;           /* 32 VS 编号 1/5/6/7/9/10 */
    int32_t  primaries;        /* 36 元数据 */
    int32_t  transfer;         /* 40 元数据 */
    uint32_t chroma_location;  /* 44 0 = left */
    uint32_t reserved[2];      /* 48..55 */
};

/* 168 bytes, align 8 */
struct vdlssg_bridge_desc {
    uint32_t struct_size;             /*   0 = 168 */
    uint32_t abi;                     /*   4 = 4 */
    const wchar_t *proxy_dir;         /*   8 可为 NULL */
    uint32_t luid_low;                /*  16 */
    uint32_t luid_high;               /*  20 */
    uint32_t adapter_index;           /*  24 0xFFFFFFFF = 按 LUID 解析 */
    uint32_t flags;                   /*  28 保留，必须 0 */
    struct vdlssg_bridge_format in;   /*  32..87 */
    struct vdlssg_bridge_format out;  /*  88..143 */
    uint32_t max_multi;               /* 144 滤镜请求的上限，引擎按自身能力夹紧 */
    uint32_t reserved[5];             /* 148..167 */
};

/* 80 bytes, align 8 */
struct vdlssg_bridge_input {
    void *prev_handle;                /*  0 源帧 N-1 的 NT 共享句柄（NV12/P010） */
    void *cur_handle;                 /*  8 源帧 N */
    void *const *out_handles;         /* 16 out_count 个 NT 共享句柄 */
    uint32_t out_count;               /* 24 = multi - 1 */
    uint32_t multi;                   /* 28 该对的总输出帧数（含源帧） */
    int64_t  pair_index;              /* 32 单调递增 */
    uint64_t stream_id;               /* 40 来自 pk_bridge_new_stream */
    uint32_t flags;                   /* 48 VDLSSG_IN_* 位；必须含 FENCE */
    uint32_t reserved0;               /* 52 必须为 0 */
    void *fence_handle;               /* 56 滤镜 ID3D11Fence 的 NT 共享句柄 */
    uint64_t fence_value;             /* 64 该对输入拷贝完成值（滤镜在 submit 前 Signal） */
    uint64_t reserved[1];             /* 72 必须为 0 */
};

/* 48 bytes, align 4 */
struct vdlssg_bridge_result {
    uint32_t struct_size;      /*  0 = 48 */
    int32_t  status;           /*  4 enum vdlssg_status */
    uint32_t frames_written;   /*  8 实际写入的帧数（成功时 == out_count） */
    uint32_t scene_cut;        /* 12 1 = 该对判定为切镜，滤镜必须丢弃生成帧 */
    float    cut_diff;         /* 16 切镜判定的差值（诊断/测试） */
    float    wall_ms;          /* 20 */
    float    gpu_ms;           /* 24 */
    float    evaluate_ms;      /* 28 */
    uint32_t reserved[4];      /* 32..47 */
};
```

引擎侧必须逐项 `static_assert`：`sizeof(caps)==48`、`sizeof(format)==56`、`offsetof(desc,in)==32`、`offsetof(desc,out)==88`、`sizeof(desc)==168`、`sizeof(input)==80`、`offsetof(input,fence_handle)==56`、`sizeof(result)==48`，并 `static_assert(alignof(...))`（x64 上 desc 8、input 8、其余 4）。滤镜侧对同一组断言再写一遍；任何一处不符即编译期失败。

> **实现确认（v3）**：`vdlssg_bridge_input` **没有** `struct_size` 字段（见 `vs-dlssg/src/pk_abi.h:132-145` 与 mpv 侧同文件）。带 `struct_size` 的只有 `caps` / `format` / `desc` / `result` 四个"可增长"结构体；`input` 是每次提交的定长载荷，靠 `flags` 与显式字段校验（§3.5），不预留扩展位。因此凡文档出现"校验 `input.struct_size`"的说法一律作废。

### 3.3 导出清单（`vs-dlssg/src/bridge.cpp`，全部 `extern "C" __declspec(dllexport)`）

```c
/* 旧接口：保留，永远返回 4。ABI≤3 的滤镜据 >=2 判定"引擎能写 YCbCr"，
   新引擎满足；这样"回滚滤镜"时不需要回滚引擎。 */
int  vdlssg_bridge_abi(void);

/* 能力协商。want_abi 不匹配返回 VDLSSG_E_ABI，且仍填 caps->abi/struct_size。 */
int  vdlssg_bridge_query(uint32_t want_abi, struct vdlssg_bridge_caps *caps, uint32_t caps_size);

/* 打开：按 desc 建会话；caps_out 可为 NULL。错误文本写入 error（UTF-8，NUL 结尾）。 */
void *vdlssg_bridge_open(const struct vdlssg_bridge_desc *desc,
                         struct vdlssg_bridge_caps *caps_out,
                         char *error, uint32_t error_cap);

/* 重配：尺寸/格式变化。返回 VDLSSG_E_UNSUPPORTED 时滤镜应 close + 重新 open。 */
int  vdlssg_bridge_configure(void *h, const struct vdlssg_bridge_format *in,
                             const struct vdlssg_bridge_format *out,
                             char *error, uint32_t error_cap);

/* 入队：把该对放进 bridge 的 FIFO（最多 max_outstanding 个），立刻返回 ticket。
   引擎调用由 bridge 的 dispatch 线程串行执行（§3.11）；本函数不等待 GPU。 */
int  vdlssg_bridge_submit(void *h, const struct vdlssg_bridge_input *in, uint64_t *ticket,
                          char *error, uint32_t error_cap);

int  vdlssg_bridge_poll(void *h, uint64_t ticket);          /* 1 完成 / 0 未完成 / <0 错误 */
int  vdlssg_bridge_wait(void *h, uint64_t ticket, uint32_t timeout_ms,
                        char *error, uint32_t error_cap);
int  vdlssg_bridge_result(void *h, uint64_t ticket, struct vdlssg_bridge_result *res);

int  vdlssg_bridge_cancel(void *h, uint64_t ticket);
int  vdlssg_bridge_reset(void *h, char *error, uint32_t error_cap);   /* 清历史 + 丢 pending */
int  vdlssg_bridge_stream(void *h, uint64_t *stream_id);              /* 新流号（不清历史时用） */
const char *vdlssg_bridge_last_error(void *h);                        /* 最近一次失败的文本 */
void vdlssg_bridge_close(void *h);

/* 兼容壳（ABI ≤3 的滤镜还在用），内部 = open + submit + wait + result + close。 */
void *vdlssg_bridge_create(uint32_t luid_low, int32_t luid_high, uint32_t width,
                           uint32_t height, int bits, int matrix, int full_range,
                           const wchar_t *proxy_dir, char *error, size_t error_cap);
int  vdlssg_bridge_process(void *h, void *prev, void *cur, void **outs,
                           uint32_t out_count, uint32_t multi_count,
                           struct VdlssgBridgeStats *stats, char *error, size_t error_cap);
int  vdlssg_bridge_scene_cut(void *h, double *diff);
void vdlssg_bridge_destroy(void *h);
```

`struct VdlssgBridgeStats` 保持现状（`bridge.cpp:68-73`）不改，兼容壳内部填 `wall_ms/evaluate_ms/gpu_ms/suppressed`。

`submit` 不是"提交 GPU 工作"，而是"入队"：真正的引擎调用发生在 bridge 的 dispatch 线程里，且**同步阻塞**（§3.11）。任何把 `submit` 实现成"engine 异步、立即返回"的写法在当前引擎上都不成立——`ngx_session.cpp:1623` `if (!gpu->endAndWait(error)) return false;`，而 `endAndWait` 在 `d3d12_ctx.cpp:1656-1668` 里 `ExecuteCommandLists` + `Signal` + `WaitForSingleObject(fenceEvent_, INFINITE)`；`ngx_session.cpp:2031-2033` 的注释记录了"把多次 pass 攒成一个 list 再等"曾被试过并判定错误。

**实现确认（v3）——兼容壳的四个函数怎么实现**（对应上表最后一行，保持旧滤镜 `31c0b2e` 的行为不变）：

- `_create`：内部 `open` **一次并缓存**在句柄里（后续 `_process` 复用，不重复建会话）；`bits==8 → NV12`、`bits==10 → P010` 由 `out.dxgi_format` 反推；`luid` 按 §3.9 处理（含"全 0 LUID 退回 auto"的例外）。返回 `void*`，失败 `NULL` + 错误文本。
- `_process` = `submit` + `wait(60000)` + `result`。**`require_fence = false`**：ABI 3 滤镜不提供 fence（`vf_playkit.c:710-714` 的 `create(...)` 没有 fence 参数），兼容壳必须允许 `flags` 不含 `VDLSSG_IN_FENCE`，否则旧滤镜全部被 `E_FORMAT` 拒掉；这条路径少了跨 API 排序保证，与旧引擎等价（旧引擎靠 `Flush` + 同设备即时上下文，见 `vf_playkit.c:1163-1164`）。
- 60 s 超时后**只 `cancel` 不 `result`**：ticket 与事件保留到 `_close` 统一回收（引擎那次调用仍可能在跑，提前 `result` 会读到半写记录）。
- 返回值约定（与今天的 `bridge.cpp` 一致）：`_create` 失败 `NULL`；`_process` `0` 成功 / `1` 空句柄 / `2` 引擎失败；`_scene_cut` 读该句柄最近一次 `_process` 的 `scene_cut` 与 `cut_diff`；`_destroy` = `close`（含回收残留 ticket）。

**实现确认（v3）——两个"没有状态码"的导出**：

- `vdlssg_bridge_open` 返回 `void*`，**失败 = `NULL`**，失败原因只能从 `error` 读（UTF-8、`'\0'` 结尾；`error_cap` 为 0 时可不写）。没有 `E_*` 返回码，因此"`open` 返回 `E_ENGINE`"这种说法是抽象的：引擎内部把建会话失败记为 engine 失败，文本形如 `engine init failed: <原因>`，**由滤镜侧**映射成 `pk_result` 的 `PK_E_ENGINE`；滤镜再按 §7 旁路。`caps_out` 在 `open` 失败时**不被写入**（保持调用方传入的内容不动），调用方不得读取。
- `vdlssg_bridge_wait` 返回 `VDLSSG_OK` 只表示"**该 ticket 完成了**"（事件已置位），**不代表引擎成功**；真正的成败由随后 `vdlssg_bridge_result(h, ticket, &res)->status` 给出。超时返回 `VDLSSG_E_TIMEOUT`，此时 ticket 与事件**保留**（不释放、不置 `E_CANCELLED`），之后仍可 `_result`（若恰好已完成）或 `_cancel` 回收；滤镜对超时的处理见 §7（按设备丢失关 bridge）。

### 3.4 版本与能力协商流程（滤镜侧）

1. `LoadLibraryExW(vdlssg.dll, LOAD_WITH_ALTERED_SEARCH_PATH)`；先 `LoadLibrary("version.dll")` 驻留 proxy（顺序不能反，`vf_playkit.c:534-597` 的注释：否则 NGX 绑到系统 2.x runtime）。
2. `GetProcAddress("vdlssg_bridge_query")`；缺失 → **旁路**（ABI ≤3 引擎只提供 `vdlssg_bridge_abi`）。
3. `query(4, &caps, sizeof caps)`：返回 `VDLSSG_E_ABI` 或 `caps.abi != 4` → 旁路。`caps.struct_size < 48` → 旁路。
4. 要求 `caps.flags & VDLSSG_CAP_ASYNC`、`caps.flags & VDLSSG_CAP_FENCE`；要求 `caps.out_format_mask` 含本次要用的格式（NV12 或 P010）；否则旁路。
5. `caps.max_multi` 夹紧选项 `multi`（`min(multi, caps.max_multi)`）；DLSS 6 / XeSS 4 / VFG 6 / FSR4 2（`fg_types.h` 的 `engineMaxMulti`）。
6. 只要任一项不满足，写一条 `playkit: <reason>; the filter passes frames through` 并置 `bypass=true`。**不 `mark_failed`**。

`PLAYKIT_DEBUG=0x40` 打印完整 caps 与协商结果。

### 3.5 输入/输出格式的显式声明

- `desc.in` / `desc.out` 由 `pk_color_resolve()` 从源帧 params 算出（§5）。
- `out.dxgi_format` 与 `out.bits` 必须自洽（NV12↔8、P010↔10），且 `out.width/height == in.width/height`（本设计不做缩放，缩放交给 `d3d11vpp`）。
- 引擎在 `open` 与 `configure` 时校验：
  - `in/out.sub_w == 2 && sub_h == 2`；
  - `dxgi_format` 与 `bits` 匹配；
  - `matrix` ∈ {1,5,6,7,9,10}；
  - `out_format_mask` 包含 `out.dxgi_format`。
  任一不符返回 `VDLSSG_E_FORMAT` 并在 error 里说明是哪一项。
- **`input` 的校验（`submit` 内，v3 实现确认）**：`input` 没有 `struct_size`（§3.2），逐项判：
  - `prev_handle`、`cur_handle` 非 NULL，`out_handles` 非 NULL 且前 `out_count` 项非 NULL；
  - `out_count == multi - 1`；
  - `1 <= multi <= caps.max_multi`；
  - 若 `flags & VDLSSG_IN_FENCE`，则 `fence_handle != NULL` 且 `fence_value` 大于本句柄已见过的最大值（否则 `E_INVALID_ARG`，避免拿旧 fence 值放过未完成的拷贝）。
  任一不符返回 `VDLSSG_E_INVALID_ARG` 并写 error。
- **输出纹理的最后一道闸（`submit` 内，`OpenSharedHandle` 之后）**：`Format == out.dxgi_format`、`Width/Height` 相等、且 **不得**含 `D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL`。不匹配 → 关掉句柄、返回 `VDLSSG_E_FORMAT`，**绝不进入写出 pass**。这是缺陷③的结构性修复。
  > **此条为实测修正（v3）**：原设计要求校验 `Flags & (ALLOW_RENDER_TARGET|ALLOW_UNORDERED_ACCESS)`，实测错——D3D11 建的共享纹理被 D3D12 `OpenSharedHandle` 打开后 `D3D12_RESOURCE_DESC.Flags` **恒为 `D3D12_RESOURCE_FLAG_NONE`**（引擎自己写输出时也只当 `COPY_DEST` 用）。按原断言会把**所有合法输出**判成 `E_FORMAT`，滤镜全线旁路。只校验 `Format/Width/Height` + 排除 depth-stencil，其余交给引擎的 `CopyTextureRegion`/UAV 路径。
- 同时校验 fence：`(in->flags & VDLSSG_IN_FENCE)` 必须置位且 `fence_handle != NULL`、`fence_value > 已见过的最大值`；`OpenSharedHandle(fence_handle)` 失败 → `VDLSSG_E_FORMAT`（句柄类型不对），**不静默降级为 Flush**（静默降级等于回到偶发花屏）。ABI 3 兼容壳是唯一例外：`require_fence = false`，见 §3.3。

### 3.6 错误码语义与滤镜反应

| 码 | 语义 | 滤镜动作 |
| --- | --- | --- |
| `VDLSSG_OK` | 成功 | 继续 |
| `E_INVALID_ARG` | 空句柄/尺寸 0/`out_count != multi-1` | 记 error，判该对失败 |
| `E_ABI` | 版本不匹配 | 永久旁路 |
| `E_FORMAT` | 共享纹理与声明不符 | 永久旁路（声明与实现不一致，重试无意义） |
| `E_ADAPTER` | LUID 解析失败/引擎建错卡 | 永久旁路（双卡机器要人工查） |
| `E_DEVICE_REMOVED` | D3D12 设备丢失 | 丢弃 ring、关闭 bridge、永久旁路 |
| `E_ENGINE` | NGX/FSR4 内部失败 | 该对失败；连续 8 次 → 永久旁路 |
| `E_TIMEOUT` | `wait` 超时（默认 2000 ms） | 视为 `E_DEVICE_REMOVED`（GPU 卡死） |
| `E_UNSUPPORTED` | 该配置引擎做不到（如重配尺寸） | close + open 一次；再失败 → 旁路 |
| `E_BUSY` | bridge 队列已满（`max_outstanding`） | 先 pop 一个再提交（正常路径不应出现，depth ≤ max_outstanding） |
| `E_CANCELLED` | ticket 被 `cancel` | 静默丢弃该对 |

"该对失败"= 不发生成帧，把 `cur` 原样送出（§4.7）。

### 3.7 scene-cut 查询

切镜信息**随 ticket 返回**，不再单独查询（现状 `vdlssg_bridge_scene_cut` 与 concurrency 天然冲突：`bridge.cpp:175-183` 读的是"最近一次 process"的字段）。

- `result.scene_cut == 1` → 滤镜丢弃该对的全部生成帧，只发 `cur`。
- `result.cut_diff` 保留给测试（现有用例靠 dst 亮度间接判定切镜，见 `test_75_playkit.py:216-235`；新用例可直接断言 `cut_diff`）。
- 兼容壳的 `vdlssg_bridge_scene_cut` 继续返回最近一次 `process` 的结果，供 ABI 3 滤镜使用。

### 3.8 reset / flush

- `vdlssg_bridge_reset(h)`：① 停止接受新提交（`draining`）；② 丢弃 FIFO 中尚未开始的 ticket（结果记为 `E_CANCELLED` 并置事件）；③ **等正在执行的那一次 process 返回**（引擎调用不可中断，`ngx_session.cpp:1623`），上限 5 s，超时返回 `E_TIMEOUT` 由滤镜转为关 bridge；④ 清引擎的时间历史（`ngx_session` 的 `lastPairIndex/pairSeeded/lastPairValid/seededPairIndex`，`ngx_session.cpp:1920-2078` 的状态）；⑤ 递增内部 stream 号；⑥ 恢复接受提交。返回时保证没有旧工作引用旧帧。细节见 §3.11。
- 滤镜在 seek/`mp_filter` reset 时调用一次（§6.2）。调用前必须已 `cancel` 或 `result` 掉所有 ticket，否则那些句柄的所有权仍在 ring 里。
- **不销毁**会话与 NGX 上下文（与 `docs/keep-session-across-seek-2026-11-27.md` 的 session 保活一致；该文档证明冷启动 2.0 s vs 复用 13 ms）。
- `vdlssg_bridge_stream(h, &id)`：只取新流号不清历史（用于切镜后强制重播种），本设计默认不用。

### 3.9 跨显卡 LUID 选择

- 滤镜从**解码器设备**取 LUID：`IDXGIDevice::GetAdapter()->GetDesc()->AdapterLuid`（现状 `vf_playkit.c:685-703`），填 `desc.luid_low/high`，`adapter_index = 0xFFFFFFFF`。
- 引擎用现成的 `adapter_index_for_luid()`（`bridge.cpp:42-62`）解析 index，然后 `cfg.adapterAuto = false; cfg.adapterIndex = index;` —— 替换掉 `bridge.cpp:103-104` 的强制 0（缺陷⑧）。
- 解析失败（LUID 不在 `IDXGIFactory1::EnumAdapters1` 里）→ `E_ADAPTER`。
- 原理约束（写进引擎注释）：D3D12 设备**只能**打开同一 adapter 上创建的 NT 共享句柄；跨 adapter `OpenSharedHandle` 失败表现为 `0x887a0005` 家族。因此 LUID 不是"优化"，是正确性前提。
- 双 3080 机器上若 mpv 由第二块卡解码，滤镜会把第二块卡的 LUID 传下去；`PLAYKIT_DEBUG=0x40` 打印 `luid=%08x:%08x adapter=%u` 以便核对。

**硬约束（v3 实现确认）**：ABI 4 的 `open`/`configure` 与 ABI 3 兼容壳 **一律按 `desc.luid` / `_create` 的 `luid_low/high` 选卡**。禁止 `adapterAuto = true`、禁止 `adapterIndex = 0`、禁止"LUID 解析失败就用默认卡"——传进来的 LUID 就是滤镜真正持有共享纹理的那张卡；用默认卡打开共享句柄正是双卡机 `device removed` 的根因（缺陷⑧）。唯一例外：

- ABI 3 兼容壳收到 `luid_low == 0 && luid_high == 0` 时（老调用方没填 LUID）退回 `adapterAuto = true`，且**进程内只告警一次**，字符串精确为：
  `playkit: bridge_create without LUID, falling back to auto adapter`
- 非零 LUID 解析失败仍然返回 `E_ADAPTER`（兼容壳 `_create` 返回 `NULL` + 错误文本），**不静默回退**。
- ABI 4 的 `open` 没有这个例外：`desc.adapter_index == 0xFFFFFFFF` 且 LUID 非零 → 按 LUID；LUID 全 0 → `E_INVALID_ARG`（ABI 4 调用方必须填 LUID）。

### 3.10 ABI 兼容与降级策略

| 组合 | 行为 |
| --- | --- |
| 新滤镜（ABI 4）+ 新引擎（ABI 4） | 全功能 |
| 新滤镜 + 旧引擎（ABI 3 或更早，无 `vdlssg_bridge_query`） | 旁路（不试 ABI 3 接口，避免再猜格式） |
| 新滤镜 + 引擎 `query` 返回 ABI 4 但缺 `async`/`yuv_out` 能力位 | 旁路 |
| 旧滤镜（ABI 3）+ 新引擎 | 走兼容壳，功能等同今天；`vdlssg_bridge_abi()` 返回 4，旧滤镜的 `engine_writes_yuv = abi>=2` 成立 |
| 旧滤镜 + 旧引擎 | 不变 |

**回滚保证**：引擎先落地并保留兼容壳，则滤镜回滚到 `31c0b2e` 的 `vf_playkit.c` 无需重编引擎（§10）。

### 3.11 提交语义：bridge 侧 dispatch 线程（ABI 4 的正确性前提）

**为什么必须有它**：引擎的每次 process 都在内部 `endAndWait` 上阻塞（`ngx_session.cpp:1623` → `d3d12_ctx.cpp:1656-1668` 的 `WaitForSingleObject(..., INFINITE)`），`passSyncMs` 就是这段等待（`ngx_session.cpp:1643-1645`），并在内层循环逐次累加（`ngx_session.cpp:2043-2044`）。因此引擎侧不存在"提交后立即返回"的能力；若不引入 bridge 线程，filter 侧的 ring 深度与 `max_outstanding=2` 就会自相矛盾（第二次 submit 只能 `E_BUSY` 或退化成串行）。

**模型**：`vdlssg_bridge_open` 创建 **1 个** dispatch 线程（`_beginthreadex`），FIFO 队列深度 = `max_outstanding`（默认 2，等于滤镜 ring 深度）。引擎的 `g_lock` 串行与单命令队列/单 fence 值（`d3d12_ctx.cpp:1657` `++fenceValue_`）都不动。

> 归属：线程实现在 **`vs-dlssg/src/dispatch.cpp`**，由引擎 DLL 的 `vdlssg_bridge_open` 创建、`vdlssg_bridge_close` 销毁；滤镜侧没有任何后台线程（§4.1）。fence 的 `queue->Wait` 也在这个线程里执行，故 D3D12 代码不进入 mpv 的编译单元。

| 阶段 | 谁做 | 细节 |
| --- | --- | --- |
| 入队 | filter 线程，`submit` 内 | 取队列空位 → 拷贝 `vdlssg_bridge_input` 的值（句柄按值保存，不接管所有权）→ `ticket = ++next_ticket` → 建该 ticket 的 `HANDLE` 事件（auto-reset，初始未置位）→ 唤醒 dispatch 线程。队列满 → `VDLSSG_E_BUSY`，不建事件。 |
| 执行 | dispatch 线程 | 按 FIFO 取一条 → `OpenSharedHandle(fence_handle)` 取 `ID3D12Fence`（按句柄缓存）→ `queue->Wait(fence12, fence_value)` → 调 `NgxSession::generateTexturesMulti(...)`（同步，内部自带 `g_lock` 与 `endAndWait`）→ 结果写入该 ticket 的记录（`status/frames_written/scene_cut/cut_diff/墙上时间`）→ `SetEvent(ticket_event)`。异常/崩溃由 `__try/__except`（MSVC SEH）转成 `E_ENGINE` 后同样置位。 |
| 取回 | filter 线程，`wait` 内 | `WaitForSingleObject(ticket_event, timeout_ms)`。超时返回 `E_TIMEOUT`，ticket 与事件**保留**（仍可能被置位），filter 按 §7 关 bridge。 |
| `poll` | filter 线程 | `WaitForSingleObject(event, 0) == WAIT_OBJECT_0`，不消费。 |
| `result` | filter 线程 | 读记录副本；成功后销毁事件并释放 ticket。 |
| 退出 | `close` | 置 `stop` → 队尾入一个哨兵 → 等 dispatch 线程退出，**上限 5 s**：正常情况下它最多阻塞在一次已经结束的 process 上（毫秒级）；超时则把线程标记为 abandoned（`CloseHandle(thread)` 不 join、不 `TerminateThread`），同时保留会话对象不释放。宁可泄漏一个线程与一份 D3D12 上下文，也不在 GPU 卡死时让 mpv 退出挂住。`PLAYKIT_DEBUG=0x80` 打印 `dispatch: abandoned`。 |

**错误如何按 ticket 传回**：错误码与错误文本存在 ticket 记录里，`wait`/`poll` 只负责"完成与否"，`result` 返回 `status`；`vdlssg_bridge_last_error` 是"最近一次失败"的便利访问器，不参与判定（并发下不可靠，注释里写明）。

**`cancel` 的三种状态**：

| ticket 状态 | 行为 |
| --- | --- |
| 已入队、未开始 | 从 FIFO 摘除（标记墓碑，dispatch 线程跳过）→ 记录 `E_CANCELLED` → `SetEvent` → 立即返回 |
| 正在执行 | 不能中断（引擎内部不可取消）；只标记 `cancel_requested`，事件照常置位；filter 不等它。**实现确认（v3）**：即使引擎随后返回成功或报错，该 ticket 的 `result` 一律强制返回 `VDLSSG_E_CANCELLED`，错误文本改写为 `cancelled while running`（引擎原始文本丢弃，避免调用方误判为真实失败） |
| 已完成 | 幂等：`result` 仍可读一次，或直接释放；返回 `VDLSSG_OK` |

**`reset` 如何排空**：① 置 `draining`（新的 `submit` 返回 `E_BUSY`，不建事件）；② 对 FIFO 中未开始的全部按 cancel 处理；③ 等"正在执行的那一个"返回（等它的完成事件，无超时——reset 由 filter 的 seek 路径调用，此时不能留下旧工作引用旧帧；若 5 s 内不返回，按 `E_TIMEOUT` 上报，filter 转为关闭 bridge）；④ 清引擎历史（`ngx_session` 的 `lastPairIndex/pairSeeded/lastPairValid/seededPairIndex`，`ngx_session.cpp:1920-2078`）并递增内部 stream；⑤ 清 `draining`。

**共享 fence 的所有权**：fence 对象与句柄由 **filter** 创建与持有（§4.3），bridge 只读 `fence_handle`/`fence_value` 并缓存 `ID3D12Fence`；`close` 时 `Release` 缓存的 fence，不 `CloseHandle`（句柄归 filter）。

---

## 4. 帧流与线程模型

### 4.1 总体形状

```
refqueue 未来窗口 ──► 提交环（depth 个 slot） ──► bridge FIFO ──► dispatch 线程 ──► 引擎（同步）
      ▲                                                │                              │
      └── write_out_pin(cur 或 首个生成帧) ◄── wait(ticket 事件) ◄────────────────────┘
outq：本对剩余的生成帧 + cur，逐次 process() 吐出
```

- **滤镜侧没有 worker 线程、没有 watchdog、没有条件变量**。上游就是单线程（`vf_animejanai.c:296-311` 的 ring 注释 + `vf_animejanai.c:2865-2879` 的"先提交未来帧再等最老的一帧"），我们在 D3D11/D3D12 上不需要 CUDA stream 的额外排序。
- 唯一的后台线程在 bridge 内部（dispatch，§3.11），它不是滤镜代码，也不参与出帧顺序。
- filter 线程的阻塞点只有一处：`pk_bridge_wait()` 等 ring 头部 ticket 的事件。此时 bridge 队列里可能还有 1 对在跑，GPU 上已有工作，形成流水。

### 4.2 环深与槽位

- `depth` = 同时在飞的提交数，取自选项 `pipe`（沿用名字，语义改为"环深"），默认 **2**，范围 1..4。
  - 依据：1080p 2× 实测 pipe2 179.0 / pipe3 182.6 / pipe4 181.1 fps，显存每槽 1080p ≈58 MB、4K ≈232 MB（`docs/vf-playkit-pipeline-2026-11-25.md:77-78`）。
  - **depth 与 `caps.max_outstanding` 的关系**：`max_outstanding` 是 bridge 队列容量（默认 2，= depth），含义是"队列里可同时持有 2 个未完成 ticket"；**引擎仍然一次只执行一个**（`ngx_session.cpp:77-78` 的 `g_lock`、`ngx_session.cpp:1923` 的 `lock_guard`）。depth 的作用是把"D3D11 拷贝 / 排队"与"等 GPU"重叠，不是并行推理。
  - 上限依据：引擎串行 + `endAndWait` 阻塞（`ngx_session.cpp:1623`），再深只增显存与首帧延迟。
- refqueue 引用需求：`mp_refqueue_set_refs(queue, /*past*/1, /*future*/depth-1)`（对照 `vf_animejanai.c:1187`）。`past=1` 是必需的——每对要用 `prev = mp_refqueue_get(q, -1)`。
- 每个 ring slot 需要自己的一组输入 staging 纹理（2 张：prev/cur）和 `multi-1` 张输出纹理。**不能**像现状那样把 in/out 纹理挂在 slot 上再开线程（`vf_playkit.c:174-200`）——环深 2 时总共 2×(2 in + ≤5 out) = 14 张 1080p P010（每张约 6.2 MB）= **约 87 MB**，与现状"每槽 58 MB × 2"（含 4 字节/像素的 RGBA 输出）同量级。全部纹理按 `multi-1` 实际数量分配，不按上限预分配。

### 4.3 每对的动作序列（filter 线程）

1. `pk_ring_back()` 取空 slot；若无空位，先 `pk_ring_pop()` 头部（阻塞等待、出帧）腾位置。
2. D3D11 拷贝：`CopySubresourceRegion` 把 `prev`/`cur` 的 `planes[0]/planes[1]` 拷进该 slot 的 `in[0].tex` / `in[1].tex`（现状同样的两次拷贝，`vf_playkit.c:1145-1150`）；紧接在同一 immediate context 上 `pk_device_fence_signal()`（`ID3D11DeviceContext4::Signal(fence, ++value)`），拿到该对的 `fence_value`。**这一步不是可选项**，见下方"跨 API 排序"。
3. `pk_bridge_submit(..., fence_handle, fence_value)` → ticket，记录 `src/prev/out[]/pair/fence_value`。
4. 循环回到 1（若 `mp_refqueue_get(q, ring_n)` 还有未来帧）。
5. `pk_ring_pop()` 头部：`pk_bridge_wait(ticket, 2000)` → `pk_bridge_result()` → 若 `scene_cut` 则把所有 out 释放，只把 `src` 送出；否则按 §4.5 出帧。

**跨 API 排序（强制共享 fence，不留 TODO）**：引擎在 D3D12 侧读 `OpenSharedHandle` 得到的输入纹理，与 D3D11 immediate context 的写入之间**没有**自动排序（上游靠同进程同队列的 CUDA 语义，`vf_animejanai.c:1911-1914` 的注释只保证 D3D11 内部对解码有序，不跨 API）。因此 ABI 4 把它变成契约：

| 角色 | 动作 |
| --- | --- |
| 滤镜 | `pk_device_fence_init()`：`pk_device` 的 `ID3D11Device` QI 到 `ID3D11Device5`（`ID3D11DeviceContext5`/`4` 用于 `Signal`），`CreateFence(0, D3D11_FENCE_FLAG_SHARED, IID_ID3D11Fence, ...)`，再 `CreateSharedHandle(nullptr, GENERIC_ALL, ...)` 得 NT 句柄。句柄与 fence 对象整个会话期保活，`close`/`uninit` 时释放（先 `CloseHandle` 再 `Release`）。 |
| 滤镜 | 每对：两次 `CopySubresourceRegion` 之后、`submit` 之前 `Signal(fence, ++value)`，把 `value` 与句柄一起传下去。值从 1 单调递增，不回收、不复用。 |
| 引擎 | `bridge_open` 起按 `fence_handle` 缓存 `ID3D12Fence`（`OpenSharedHandle`）；每次执行该 ticket 时在**自己的输入拷贝/转换 pass 之前** `ID3D12CommandQueue::Wait(fence12, fence_value)`（`queue->Wait` 在 `ExecuteCommandLists` 之前调用即可，不需要 CPU 等待）。 |
| 归属 | fence 对象与句柄归滤镜；引擎只 `Open`/`Release` 自己的 `ID3D12Fence` 引用。`reset` 不清 fence 值（值只增），`stream` 变化不影响。 |

**不支持时的降级**：`ID3D11Device5`/`ID3D11DeviceContext4` 不可得（`E_NOINTERFACE`）、`CreateFence` 失败、或 `caps.flags & VDLSSG_CAP_FENCE` 未置位 → **直接旁路**（一条 `playkit: shared fence unavailable; passing frames through`），**不允许**用"滤镜侧 `Flush` + 引擎侧隐式序"兜底：那正是偶发花屏的来源，且无法在测试里稳定复现。目标平台（Win10 1709+ / D3D11.4 + 现役驱动）都支持，实测中若出现不支持应当作 bug 上报而不是静默降级。

### 4.4 取回：禁止忙等

- `pk_bridge_wait(ticket, timeout_ms)` 内部：`WaitForSingleObject(ticket_event, timeout_ms)`。事件由 bridge 的 dispatch 线程在引擎调用返回后置位（§3.11），CPU 占用为 0，且等待的是"引擎已经算完"这一事实，而不是驱动轮询。
- 超时（默认 2000 ms）→ `PK_ERR_TIMEOUT`，滤镜按 `E_DEVICE_REMOVED` 处理（§6.6）；注意此时 dispatch 线程可能仍阻塞在 `endAndWait`，所以**不要**在 `close` 之前尝试复用该 bridge。
- `pk_bridge_poll` 只做"事件是否已置位"（`WaitForSingleObject(event, 0)`），供未来"非阻塞取回 + `mp_filter_wakeup`"使用；本版 filter 不依赖它（阻塞等待已与 GPU 流水重叠）。
- 明确禁止：`GetData(..., 0) == S_FALSE` 循环、`Sleep(0)`、`SwitchToThread`、在 filter 线程里直接调引擎。代码 review 清单第一条。

### 4.5 出帧顺序（关键正确性）

一对 (prev, cur) 产出 `multi-1` 张生成帧 + `cur`，全部有严格递增的 pts。mpv 允许一次 `process()` 只写一帧，多余帧排队。采用上游验证过的模式（`vf_animejanai.c:2742-2756`、`vf_animejanai.c:2946-2963`）：

```
list = [gen_1, gen_2, ..., gen_{multi-1}, cur]
first = list[0]                → mp_refqueue_write_out_pin(queue, first)
outq  = list[1 ..]             → 后续 process() 逐帧 mp_pin_in_write(vf->ppins[1], ...)
```

- `outq` 非空时**先 drain outq 并 return**，不碰 refqueue —— 这既保证顺序，也保证 EOF 排在所有生成帧之后（`vf_animejanai.c:2742-2744` 的注释）。
- `write_out_pin` 的语义是"位置 0 的这一帧已经输出"，随后 `seq0++`。生成帧的 pts = `prev->pts + (k+1)*step`，其中 `step = (cur->pts - prev->pts) / multi`（现状同式，`vf_playkit.c:1859-1861`）；`nominal_fps = src->nominal_fps * multi`（`vf_playkit.c:1867-1869`）。
- `multi=2` 时生成 1 张，`outq` 只有 `cur`。
- pts 缺失（`MP_NOPTS_VALUE`）：该对不插帧，直接发 `cur`（避免下游按 pts 排序错乱）。

### 4.6 与 mpv `process()` 的耦合点

`vf_playkit_process(struct mp_filter *vf)` 的顺序（对照上游 `vf_animejanai.c:2476-2481`、`vf_animejanai.c:2745-2759`、`vf_animejanai.c:2881-2892`）：

1. `mp_refqueue_execute_reinit(queue)` 返回新格式 → `pk_filter_configure()`（§6.3）；失败则旁路。
2. `outq` 非空 → 若下游 `mp_pin_in_needs_data(vf->ppins[1])` 则写一帧，`mp_filter_internal_mark_progress()`；然后 **return**。
3. `!mp_refqueue_can_output(queue)` → return（refqueue 自己负责把 EOF 传下去）。
4. 提交未来帧：`for (rel = ring.n; ring.n < depth; rel++)`，取 `mp_refqueue_get(q, rel)`，NULL 则 break。
5. 若 `ring[0].src == mp_refqueue_get(q, 0)` → `pk_ring_pop()` 得到结果；否则（同步/失步）`pk_ring_drop_all()` 后走同步重试（冷启动、配置变更后的安全网）。
6. 组 `list[]` 并按 4.5 写出；`seq0++`。

`reset` / `destroy` 回调不再涉及线程：`pk_ring_drop_all()` + `pk_bridge_reset()`（§6.2/§6.5）。

### 4.7 背压与所有权

- **背压**：`ring` 满时先 pop 头部（这是唯一会阻塞的点），因此 `process()` 总能前进；不会出现 `freeslot<0` 直接 return 的"空转等下一次回调"（现状 `vf_playkit.c:1793-1796`）。
- **所有权**（缺陷⑥的根治）：
  - `pk_ring_submit()` 开始时只持有 `src/prev` 的**借用**引用（refqueue 保证）；`out[]` 由它 `pk_device_alloc_out()` 新建并**持有**。
  - 成功 → slot 状态 `SUBMITTED`，`out[]` 随 slot 存活，直到 `pk_ring_pop()` 把 mp_image 交出（交出即转移所有权给 filter）或被 `pk_ring_drop_all()` unref。
  - 失败 → 在返回前对**已经分配的**每个 `out[i]` 调 `mp_image_unref`，slot 回到空闲。这条写成函数级注释 + review checklist，并加 `PLAYKIT_DEBUG=0x1` 的空闲计数断言（`alloc - free == ring.n * out_count`）。
- **EOF**：`mp_refqueue` 收到 EOF 后 `can_output` 为假，filter 先把 outq 排空（步骤 2），再 return，EOF 自然下传。**不能**自己写 `MP_EOF_FRAME`（现状 `vf_playkit.c:1970-1975` 的手工 EOF 逻辑删除）。

---

## 5. 格式与颜色契约

### 5.1 输入档位（只支持这两种，其它交给 autoconvert）

`mp_refqueue_add_in_format(queue, IMGFMT_D3D11, pixfmt2imgfmt(AV_PIX_FMT_NV12))` 与 `P010`（对照 `vf_animejanai.c:3241-3242`）。**不注册** `X2BGR10`/`YUV422`/`YUV444`：mpv 会在上游插入 `autoconvert`/`d3d11vpp`，滤镜永远只看到 NV12/P010。这替代现状"hw_subfmt 只认 NV12/P010 然后在 init 里报错"（`vf_playkit.c:470-481`）。

| 输入 | 源典型标签 | 输出纹理 | 变换 |
| --- | --- | --- | --- |
| NV12 8bit, limited | bt709 / tv / bt1886 | NV12 | 引擎写 YUV，`lumaOffset=16, lumaScale=219`（`fg::yuvQuant(8,false)`） |
| NV12 8bit, full | bt709 / pc / srgb | NV12 | `lumaOffset=0, lumaScale=255` |
| P010 10bit, limited | bt2020nc / tv / pq(或 hlg) | P010 | `lumaOffset=64, lumaScale=876` |
| P010 10bit, full | bt2020nc / pc / pq | P010 | `lumaOffset=0, lumaScale=1023` |
| 12bit / 4:2:2 / RGB10 | 任意 | — | 不注册输入格式，上游转换 |

### 5.2 生成帧纹理由引擎量化

引擎侧的量化与系数已经实现且验证过：`setSharedColor()` 用 `fg::yuvQuant(bits, fullRange)` 与 `fg::yuvCoefficients(matrix)` 填 `ShareParams`（`d3d12_ctx.cpp:927-944`），`recordConvertOutput()` 在 `shareOutIsYuv_` 时自己写 NV12/P010 平面并 `CopyTextureRegion`（`d3d12_ctx.cpp:1047-1059`，`d3d12_ctx.cpp:990-992` 判定）。

所以**范围与色度正确性只取决于一件事：滤镜声明的 `full_range`/`matrix`/`bits` 是否正确**。而这三项直接来自源帧 params，不再有人工 env 覆盖（删除 `PLAYKIT_OUTRANGE`，`vf_playkit.c:1010-1014`）。

### 5.3 transfer / primaries 与"为什么不需要 P2020 特判"

YUV↔RGB 的换算只由 **matrix + range + chroma siting** 决定：它把编码值 Y'CbCr 映射到非线性的 R'G'B'（或反向），与 transfer（BT.1886 / PQ / HLG）无关——transfer 描述的是"这些 R'G'B' 值到光"的映射，而输入输出两侧 transfer 相同，就不参与变换。

因此：
- 现状里为 HDR 选 `RGB_FULL_G2084_NONE_P2020` / `YCBCR_STUDIO_G2084_LEFT_P2020`（`vf_playkit.c:1016-1083`）是 **VideoProcessor 的要求**；引擎直写 YUV 后这层完全消失。
- 旧代码里 2020 发绿/偏亮的根因（驱动 P2020 输出级不做 studio 压缩、中性灰写成 115，`docs/playkit-hdr-colorspace-2026-11-27.md:22-40`）也随之消失，因为不再经过那个输出级。
- 设计约束：**out.transfer/primaries 必须与 in 相同**（引擎不做色调映射）。滤镜校验：不同则 still 使用 `in` 的值作为 out（等价于透传），并记一次 `PLAYKIT_DEBUG=0x4`。

### 5.4 levels / matrix / primaries / gamma 的赋值来源

唯一来源是 `struct mp_image_params`（mpv 已从容器/解码器/`--vf=format` 解析好）：

```c
matrix  = pk_matrix_from_params(p);   /* 现状映射逻辑保留，vf_playkit.c:421-441 */
full    = (p->color.levels == MP_CSP_LEVELS_PC);
transfer= p->color.gamma;             /* 仅元数据 */
primaries = p->color.primaries;       /* 仅元数据 */
chroma_location = 0;                  /* left，引擎唯一实现 */
```

`pk_matrix_from_params` 的映射（保留原表）：BT.601 525/625 → 5/6、SMPTE240M → 7、BT.2020NC → 9、BT.2020C → 10、BT.709 → 1、未知 → 1（并记警告）。

### 5.5 何时需要 VideoProcessor：**永远不需要**

论证：

1. 输入已被限制为 NV12/P010（§5.1），输出同格式同尺寸，引擎自己完成 RGB→YUV420。
2. 需要 VP 的三个典型理由在本项目都不成立：
   - **格式转换**：由 `mp_refqueue_add_in_format` 的上游 autoconvert 承担（mpv 的通用机制，`vf_animejanai.c:3227-3245` 同做法）。
   - **范围/矩阵变换**：引擎的 `ShareParams` 已经参数化（`d3d12_ctx.cpp:929-943`）。
   - **缩放**：用户侧已经用 `d3d11vpp=scale=` 显式完成（`docs/mpv-filter-bench.md:43`）。
3. 现状的 VP 路径带来三类事故：驱动 P2020 输出级缺陷（`docs/playkit-hdr-colorspace-2026-11-27.md:22-40`）、两段式 Blt 的 full→studio 补丁（`vf_playkit.c:1004-1008`、`vf_playkit.c:1629-1664`）、`D3D11_VIDEO_PROCESSOR_COLOR_SPACE.Nominal_Range` 在该驱动上无效（`vf_playkit.c:947-951` 注释）。删除是净收益。
4. 代价：失去 RGBA8 输出的回退路径。若引擎不具备 `VDLSSG_CAP_YUV_OUT` → 旁路。这在 §7 的降级矩阵里接受。

因此 `pk_device.c` 不创建 `ID3D11VideoDevice`/`VideoProcessor`（现状 `vf_playkit.c:489-522` 整段删除），`pk_color.c` 不含 VP 色彩空间选择。

> **已定（2026-11-28，用户选定）**：本节从"设计建议"升级为**硬约束**——VP 彻底删除，选项 B（RGBA8 + VP 回退）不再考虑；实现中出现任何 `ID3D11VideoDevice`/`VideoProcessor` 调用即为不符合设计。只写 RGBA8 的旧引擎一律旁路，不 `mark_failed`（§11 Q1）。

### 5.6 生成帧与源帧 params 完全一致

```c
/* pk_color_apply_out_params() */
dst->params = *src;                 /* 整份拷贝：fmt/hw_subfmt/pixfmt/color/rotate/chroma */
dst->params.imgfmt    = IMGFMT_D3D11;
dst->params.hw_subfmt = (out.bits == 10) ? IMGFMT_P010 : IMGFMT_NV12;
```

- **禁止** `mp_image_params_guess_csp()`（现状 `pk_guessed_params()`，`vf_playkit.c:421` 只在软路径用，但它一旦被误用到硬件路径就会把参数变回 auto）。
- 逐帧应用（在 `pk_ring_pop()` 把 mp_image 交出前），而不是只在 configure 时设一次：源帧参数可能随容器变化（例如片头无标签）。
- 效果：VO 比较 `params` 时源帧/生成帧完全相同 → 不重建渲染通道（缺陷②，回归用例 `test_generated_frames_keep_the_source_colour_params`，`test_75_playkit.py:159-178`）。

### 5.7 `pk_diag_contract` 的日志口径（保持测试兼容）

现有测试解析 `playkit: colorspace cs1 in=0x%x out=0x%x`（`test/suite/lib/playkit.py:45`、`test_75_playkit.py:103` 断言 `(0xC,0xD)`）。删掉 VP 后这行没有物理含义了，但为了**不改测试口径、保留跨版本 A/B**，`pk_color_equivalent_cs()` 仍给出"该契约等价于哪对 DXGI 色彩空间"，并在 `PLAYKIT_DEBUG=0x4` 时按原格式打印。注释里明确这是**诊断映射，不参与任何 GPU 操作**。

同理保留 `playkit: bridge colours matrix=%d full=%d (sys=%d levels=%d)`（`test/suite/lib/playkit.py:46-48`）与 `playkit: src[i]/dst[k] sub=... y=... min=... max=...` / `... cb=... cr=...`（`test/suite/lib/playkit.py:39-44`）三个日志格式，字段语义不变（dst 现在是引擎写出的 YUV，而不是 VP 输出）。

---

## 6. 生命周期

### 6.1 init（第一次拿到帧）

- 建 filter、`priv`、refqueue（`mp_refqueue_alloc` + `add_in_format(NV12/P010)` + `set_refs(1, depth-1)`）。
- **不预建** bridge/设备：需要源帧才知道 hwctx、LUID、格式、尺寸。
- 第一帧进来：`pk_device_adopt()`（取 `AVD3D11VADeviceContext` 的 `device/device_context`，`av_buffer_ref` 保活）→ `pk_color_resolve()` → `pk_device_fence_init()` → `pk_bridge_open()` → `pk_device_out_pool_update()`。
- 任一步失败 → 旁路 + 一条警告，**不 mark_failed**。旁路状态下每帧 `mp_image_new_ref(in)` 直通。

### 6.2 seek / reset

`mp_filter->reset` 回调（现状 `vf_playkit.c:147-159` 的 `reset()`）：

1. `pk_ring_drop_all()`：对每个 slot `pk_bridge_cancel(ticket)`，然后 unref `out[]`；不 join 任何线程（缺陷⑤）。
2. `pk_bridge_reset()`：停止接受提交 → 丢弃未开始的 ticket → 等正在执行的那一次 process 返回（上限 5 s，§3.11）→ 清引擎历史、递增 stream（§3.8）。**不关闭** bridge、不销毁 session、不清 fence 值。
3. `mp_refqueue_flush(queue)`。
4. 清 `outq`、`prev`、`pair_next=0`、`eof/eos` 标志。
5. 保留：设备、fence、输出池、纹理（尺寸不变时）、caps。

成本：最多 depth 次 cancel + 等一次在跑的引擎调用（毫秒级）。对比现状 `pk_threads_stop()` 的 join（`vf_playkit.c:909-934`）+ 引擎历史污染。若 reset 返回 `E_TIMEOUT`，按设备丢失处理（§6.6），不做第二次尝试。

### 6.3 格式 / 尺寸变化

`mp_refqueue_execute_reinit()` 返回新格式时：

1. 若 `pk_color_same_layout(old,new)` 为真但 `same_contract` 为假（矩阵/范围变了）→ 只 `pk_bridge_configure()`，不重建纹理与池。
2. 若布局变了（尺寸/bits）：
   - `pk_ring_drop_all()`；
   - `pk_bridge_configure()`；若返回 `E_UNSUPPORTED` → `pk_bridge_close()` + `pk_bridge_open()`（同一 `proxy_dir`，NGX 上下文由 `keepSessionAcrossFilters()` 决定是否复用，`docs/keep-session-across-seek-2026-11-27.md:33-40`）；
   - 重建输入 staging 与输出池（`pk_device_out_pool_update()`）。
3. 清 ring/outq/prev。

**不做**：不销毁 proxy DLL、不重载 `version.dll`（重载会破坏 NGX 绑定，`vf_playkit.c:534-597` 的顺序约束）。

### 6.4 参数变化（同尺寸）

只走 6.3 的第 1 条：`configure(new_in, new_out)`。引擎在 configure 里重填 `ShareParams`（对应 `setSharedColor`）并可能重建 PSO（`enableSharedTextures`，`d3d12_ctx.cpp:756-770`）。滤镜侧只更新 `pk_format` 与输出池的 params。

### 6.5 destroy

`uninit`：`pk_ring_drop_all()` → `pk_bridge_close()`（内部 reset + 停 dispatch 线程 + 释放会话 + 释放缓存的 `ID3D12Fence`）→ `pk_device_fence_uninit()`（先 `CloseHandle(fence_handle)` 再 `Release()` fence）→ `pk_device_uninit()`（释放池/纹理/av_ref）→ `mp_refqueue` 由 mpv 释放。
顺序不能反：先丢 ring 再关 bridge，否则 cancel 会打到已释放的句柄；fence 必须在 bridge 关掉之后才释放（引擎可能仍持有该句柄的 `ID3D12Fence` 引用直到它的 `close` 返回）。

### 6.6 设备丢失

任何 `E_DEVICE_REMOVED`（含 `E_TIMEOUT` 升级）：

1. `pk_ring_drop_all()`（此时不要 cancel，直接 unref，取消本身也可能失败）；
2. `pk_bridge_close()`；
3. `device_lost = true`，此后永久旁路；
4. 一条 `MP_ERR` 说明"generated frames disabled; passing frames through"。

滤镜**保持挂载**（关键：不 `mark_failed`）。这样用户看到的是"没有插帧但正常播放"，而不是"滤镜被禁用"。若播放器重建滤镜链（seek 后 `mp_filter` 重建不会发生，但换片会），仍可重新尝试。

---

## 7. 失败与降级

统一原则：**降级顺序 = attach → bypass → (永不) disable**。

| 场景 | 检测点 | 动作 | 日志（含 skip marker 供测试跳过） |
| --- | --- | --- | --- |
| DLL 不存在/加载失败 | `pk_bridge_open` 的 `LoadLibrary` | 旁路 | `playkit: cannot load <dll>; bridge unavailable`（`test/suite/lib/playkit.py:26-37` 的 SKIP_MARKERS 命中） |
| 无 `vdlssg_bridge_query` | `GetProcAddress` | 旁路 | `playkit: <dll> does not export bridge ABI 4; bridge unavailable` |
| ABI/能力不匹配 | `query` 返回值/`caps.flags` | 旁路 | `playkit: engine ABI %d caps=0x%x unsupported; bridge unavailable` |
| 无 YUV 输出能力 | `caps.out_format_mask` | 旁路 | 同上 |
| 共享 fence 不可用 | `pk_device_fence_init`（`ID3D11Device5`/`ID3D11DeviceContext4`/`CreateFence` 失败）或 `caps.flags` 缺 `VDLSSG_CAP_FENCE` | 旁路（**不用 Flush 兜底**，§4.3） | `playkit: shared fence unavailable; bridge unavailable` |
| 非 NV12/P010 输入 | refqueue 的输入格式协商 | 由 mpv 自动插 autoconvert；若用户禁用了 autoconvert，filter 永远拿不到帧（mpv 报格式不匹配，属正常） | — |
| 引擎建造失败（NGX/FSR4 init） | `open` 返回 **`NULL`**（ABI 无状态码，见 §3.3），`error` 为 `engine init failed: ...`；滤镜把它映射成 `PK_E_ENGINE` | 旁路，重试只在 seek/换格式时 | `playkit: Bridge create failed: %s`（SKIP 命中） |
| 单对失败 | `wait`/`result` 非 0 | 该对不插帧，发 `cur`；计数 +1 | `playkit: pair %lld failed (%d): %s; passing source frame` |
| 连续 8 对失败 | 计数 | 永久旁路 | `playkit: too many failures; bridge unavailable` |
| 超时（2000 ms） | `wait` | 视为设备丢失 | 同上 + `timeout` |
| 设备丢失 | `E_DEVICE_REMOVED` | 关闭 bridge，永久旁路 | `playkit: device removed; passing frames through` |
| 输出纹理 desc 不符 | 引擎侧 | `E_FORMAT` | `playkit: output format mismatch (declared %u, texture %u); ...` |
| 内部不变量破坏（OOM、refqueue 空指针） | assert 类 | 允许 `mp_filter_internal_mark_failed` | — |

旁路模式的实现：`process()` 顶部 `if (p->bypass) { pk_bypass(vf); return; }`，`pk_bypass()` 从输入 pin 读一帧写到输出 pin（或直接 `mp_refqueue_write_out_pin`，若 refqueue 已建立）。

**错误来源的两层（实现确认，v3）**：引擎 DLL 的 `open` 只给 `NULL` + UTF-8 文本（没有状态码），`submit`/`wait`/`result` 给 `VDLSSG_E_*`。滤镜统一在 `pk_bridge.c` 里收敛成 `enum pk_result`：`NULL` + 文本 → `PK_E_ENGINE`（文本非空的 `E_ADAPTER` 字样可细分为 `PK_E_ADAPTER`），其余按码一一对应。上表"检测点"列因此要区分：判断 `open` 成功只看指针，判断一次生成只看 `result.status`，`wait` 的 `VDLSSG_OK` 只说明"该 ticket 完成了"（§3.3）。

---

## 8. 诊断

### 8.1 单一开关

`PLAYKIT_DEBUG=<hex>`（`strtoul(...,16)`），每进程解析一次（`pthread_once`/静态初始化）。位含义：

| 位 | 名称 | 输出点 | 频率 |
| --- | --- | --- | --- |
| `0x001` | TRACE | `process()` 每一步（pump/submit/pop/outq），ring 状态，slot 计数 | 每帧（仅调试） |
| `0x002` | TIMING | 每对 `submit=.. wait=.. gpu=.. evaluate=.. total=.. pair=.. depth=..` | 每对 |
| `0x004` | COLOUR | 契约 dump：`format in=nv12/p010 bits=.. full=.. matrix=.. prim=.. trc=.. siting=..`；等效 DXGI cs；`bridge colours ...` | init/configure 时一次 |
| `0x008` | STATS | `src[i]/dst[k] sub=.. y=.. min=.. max=..` 与 `cb=.. cr=..`（staging 回读） | 每对（默认关） |
| `0x010` | HASH | `in[0]/in[1]/src[k]/out[k]` FNV-1a，用于 pipe 深度一致性 | 每对 |
| `0x020` | DUMP | 首 8 对输出 PPM / P010 原始平面到 `%TEMP%\playkit-dump\` | 前 8 对 |
| `0x040` | ABI | `abi=%d caps(engine=%d maxmulti=%d outstanding=%d out=0x%x flags=0x%x)`、`luid=%08x:%08x adapter=%u`、协商结论 | init/configure |
| `0x080` | LIFE | `init/adopt/configure/reset/close/device-lost` 及其耗时；dispatch 生命周期：`dispatch: start depth=..` / `dispatch: drained n=..` / `dispatch: abandoned` / `dispatch: stop` | 事件 |

热路径开销：`pk_debug(bit)` 是 `mask & bit` 一次与运算；mask 为 0 时所有日志点在第一行就 return，不做 `vsnprintf`。

### 8.2 兼容别名（一次性）

- `PLAYKIT_DSTSTAT=1` → `mask |= 0x8`（现有 8 个用例都用它，`test_75_playkit.py:47`）。
- `PLAYKIT_TIMING` → `0x2`；`PLAYKIT_TRACE` → `0x1`；`PLAYKIT_LOG` → `0x10`；`PLAYKIT_INCS/OUTCS/OUTRANGE/1PASS/2PASS/NOYUV` → **删除**（无对应行为，读到则打印一次 "ignored, removed in ABI 4"）。
- 别名保留一个发布周期，在 `docs/playkit-rewrite-design` 落地后的下一篇运维文档里标注移除。

### 8.3 日志字符串稳定性

测试解析的三种行保持原格式（§5.7）。新增行一律以 `playkit: ` 前缀开头，便于 `--msg-level` 与 `parse_log` 统一处理。

---

## 9. 验收矩阵

### 9.1 现有 8 个用例 → 验证哪个契约

| # | 用例（`test/suite/cases/test_75_playkit.py`） | 验证的契约 | 重写后是否仍应通过 |
| --- | --- | --- | --- |
| 1 | `test_bt2020_generated_frames_keep_limited_range`（:76） | §5.2 range：`full_range=0` 由源 levels 推导；引擎量化 16..235 | 是（dst 现在是引擎输出） |
| 2 | `test_hdr10_generated_frames_use_pq_and_limited_range`（:93） | §5.2/§5.3：P010+PQ，矩阵 9、levels limited；`cs1 in/out` 改为诊断等价映射 | 是（断言 `(0xC,0xD)` 由 `pk_color_equivalent_cs` 保住） |
| 3 | `test_generated_frames_keep_neutral_chroma_bt709`（:111） | §5.2 系数：`kr/kg/kb` 来自 matrix=1，中性灰 Cb/Cr≈128 | 是 |
| 4 | `test_generated_frames_keep_neutral_chroma_hdr`（:130） | §5.2 系数：BT.2020 系数 | 是（不再经过坏驱动输出级，余量更大） |
| 5 | `test_generated_frames_keep_the_source_colour_params`（:159） | §5.6 out params 逐帧等于源帧，且非 auto | 是（核心回归） |
| 6 | `test_generated_frames_do_not_flicker_on_display`（:180） | §5 全链路：范围/色度/params 一致 → 帧间差 <0.004 | 是 |
| 7 | `test_multi_2_generated_frames_follow_the_source`（:198） | §4.5 `multi=2` 出 1 张生成帧、pts 前进、每对都提交（不是停在第一对） | 是 |
| 8 | `test_scene_cut_drops_the_generated_frames`（:216） | §3.7 `result.scene_cut` → 丢生成帧；§4.5 顺序 | 是 |

**测试侧唯一需要的改动**：`_run()` 的 `PLAYKIT_DSTSTAT=1` 可继续用（别名）。断言 `(0xC,0xD)` 依赖 §5.7 的诊断映射；若实现阶段决定不保留映射，则该断言改为 `report.fmt.out_bits==10 and report.colours==(9,0,...)`，属于测试用例的小改，需在同一提交里改。

### 9.2 新增数值用例

| # | 用例（建议加进 `test_75_playkit.py`） | 验证契约 | 判据 |
| --- | --- | --- | --- |
| N1 | `test_bridge_negotiates_abi4` | §3.4 协商：`query(4)` 成功、`caps.abi==4`、`flags&ASYNC`、`flags&FENCE`、`max_multi>=2`、`max_outstanding>=2`、`out_format_mask` 含本次格式 | `PLAYKIT_DEBUG=0x40` 的日志字段全部匹配；缺失即 fail（不是 skip） |
| N2 | `test_output_format_declared_matches_texture` | §3.5 声明即实现：日志里 `format out=` 与 `openSharedOutput ... format=` 一致（P010=104 / NV12=103） | 两条日志的数值相等；且无 `E_FORMAT` |
| N3 | `test_declared_format_mismatch_is_rejected`（可选，需引擎测试钩子） | §3.5 最后一道闸：把 out 声明故意写成 RGBA8 而纹理是 P010 → `E_FORMAT`，且滤镜旁路、**不断链** | 进程不崩、无 `Disabling filter playkit`、后续源帧继续出 |
| N4 | `test_seek_reuses_the_bridge` | §6.2：一次播放内 seek 3 次，只出现 1 次 `bridge open`，0 次 `bridge close`；每次 seek 后首帧到达 < 100 ms | `PLAYKIT_DEBUG=0x80` 日志计数；IPC seek 计时 |
| N5 | `test_stream_id_changes_after_seek` | §3.8：`stream` 单调，`pair` 从 0 重来，seek 后第一对的输出与"从头播放到同一位置"逐帧哈希相同 | `PLAYKIT_DEBUG=0x10` 的 `out[k]` 哈希序列相等（沿用 `docs/vf-playkit-pipeline-2026-11-25.md:79-80` 的 HASH CHECK 方法） |
| N6 | `test_pipeline_depth_hashes_agree` | §4.2/§4.5：`depth=1` 与 `depth=3` 的 `in/src/out` 哈希序列逐条相同 | 两轮哈希 diff 为空 |
| N7 | `test_no_busy_wait_cpu` | §4.4：`--untimed --frames=600`，滤镜进程 CPU 时间 / 墙钟 < 1.2（单线程 + fence 等待的合理上限） | 用 `GetProcessTimes`（测试侧 psutil）；旧实现显著 >1.2 |
| N8 | `test_full_range_source_stays_full` | §5.2：full-range 8bit 源（`levels=pc`）→ dst Y 覆盖 0..255（`lo<8, hi>247`） | 现有用例只测 limited |
| N9 | `test_multi_6_emits_exact_count` | §4.5：`multi=6` 时每对 5 张生成帧，序列长度 = 5×对数，`nominal_fps` = 源×6 | dst 采样数 + 日志 pts 递增 |
| N10 | `test_generated_frames_are_not_repeated`（可选） | §4.3 环深不影响正确性：连续生成帧哈希互不相同（除非源静止） | 用 motion 素材（`work/clips/sdr709_motion.mp4`） |
| N11 | `test_shared_fence_orders_d3d11_copies` | §4.3 跨 API 排序：`PLAYKIT_DEBUG=0x2` 里每对的 `fence_value` 严格递增，且 `submit` 前必有一次 `Signal`；`PLAYKIT_DEBUG=0x10` 的 `in[0]/in[1]` 哈希与"同步单线程参考路径"逐条相同 | 长片段（≥600 帧）+ depth 2；任何哈希不一致即 fail（偶发花屏的回归网） |
| N12 | `test_seek_drains_dispatch_queue` | §3.11 排空：seek 后 `PLAYKIT_DEBUG=0x80` 出现 `dispatch: drained n=..`，无 `abandoned`；seek 后首对 `pair=0`、`stream` 递增 | 连续 seek 10 次不挂起（进程退出 ≤2 s） |

### 9.3 真实素材主观验证流程（用户确认项）

**素材**（均在 `work/clips/`，另有用户自己的片库）：

| 素材 | 用途 | 已知基线 |
| --- | --- | --- |
| `sdr709_816p.mp4`（1920×816 8bit BT.709 30fps） | SDR 主路径 | 旧版可正常插帧 |
| `sdr709_720p.mp4` | 低分辨率回归 | — |
| `sdr2020_motion.mp4` / `hdr10_motion.mp4` | BT.2020 / PQ 的闪烁与色偏 | 旧版有偏亮/发绿 |
| `hdr10_red.mp4` / `hdr10_green.mp4` / `hdr10_blue.mp4` | 单色饱和检查（BT.2020 彩色不偏） | 修复后 79/93/236 |
| 用户的真实 HDR 影片（需 lead 指定一部） | 真实素材确认 | — |

**流程**（每条 30 s 以上、`multi=6`、`--untimed=no` 正常播放）：

1. 播放 5 s，观察**明暗交替**（源帧/生成帧亮度跳变）——这是缺陷①的主症状。
2. 观察**快速横摇/平移**镜头是否有"抖动/卡在同一帧"——缺陷③④的症状。
3. 按 `frame-back-step` 后退一帧：应立即出画面（<300 ms），不应有 1–2 s 空窗——缺陷⑤。
4. OSD `Video:` 页在播放中快速刷新，`colormatrix/primaries/gamma/colorlevels` 应**始终显示具体值**，不得跳到 `auto`——缺陷②。
5. 切镜处（影片自带硬切）不应出现两镜混合的中间亮度——§3.7。
6. 同一片段与 `work\baseline-mpv\mpv.exe` 并排/交替播放，主观比较亮度与色相（尤其是天空、肤色）。

**记录**：每条素材写"通过/不通过 + 一句话描述 + 截图（`test/suite` 的 capture 或 mpv 截图）"，附在实现 PR 的验证段。

### 9.4 性能基线对比（A/B）

- **预期天花板（先写清，避免用性能承诺验收）**：引擎一次只能跑一个 process（`ngx_session.cpp:77-78` 的 `g_lock`、`ngx_session.cpp:1623` 的 `endAndWait` 阻塞），1080p 2× 实测约 11.1 ms/对（`docs/vf-playkit-pipeline-2026-11-25.md:67`），同文档 `:82-88` 给出"1080p 天花板 ≈ 200 对/s、与实测 180–183 吻合"。本次重写**不放开**引擎并发（§11 Q2），因此 1080p 2× 的 `out_fps` 预期仍在 **175–185**，4K 2× 在 **105–115**（同表 `:69-71`）。本节的验收只要求"不低于基线"，不要求突破天花板；任何"突破"若出现，先怀疑测量口径（`docs/mpv-filter-bench.md:122-146` 列的坑）。
- 对象：`work\mpvdev\mpv.exe`（新，重写后）vs `work\baseline-mpv\mpv.exe`（旧基线）。
- 方法 A（推荐，口径已固定）：`mpv-playkit\installer\mpv-FilterBench.bat` 的 NATIVE 车道（`docs/mpv-filter-bench.md:26-30`），把两个 mpv 分别放进两个独立 stage（各自带 `vs-plugins\`），同一素材、`1080p,4k`、`2,6`，各跑 3 轮取中位（与 `docs/vf-playkit-pipeline-2026-11-25.md:63` 同法）。
- 方法 B（细粒度）：`PLAYKIT_DEBUG=0x2` 的 `TIMING` 行，对比 `submit-to-event / wait / total per pair` 与端到端 `out_fps`；同时看 `dispatch queue depth` 是否长期为 1（说明 depth 没起作用）。
- 门限：**`out_fps` 与 `src_fps` 均不低于 `work\baseline-mpv` 同轮数字的 95%（即 -5%）**；高于基线不设上限，但不能当作验收条件。4K 2× 因删掉一整段全分辨率 blt，理论上应持平或略快，仍按同一 -5% 判定（不给"允许更差"的口子）。
- 记录：同一 `report.txt` 里两轮的 `tag/WxH/multi/out_fps/src_fps`，只做同轮相对比较——`docs/mpv-filter-bench.md:88-90` 明确"跨机器或跨驱动比较没有意义"。

---

## 10. 风险与回滚

### 10.1 主要风险

| 风险 | 影响 | 缓解 |
| --- | --- | --- |
| D3D11 拷贝与 D3D12 读取的跨 API 排序 | 偶发读到未写完的输入（花屏），最难复现 | **契约化共享 fence**（§4.3）：滤镜 `ID3D11DeviceContext4::Signal`，引擎 `queue->Wait`；不支持 `ID3D11Device5` 直接旁路，禁止 Flush 兜底；N6/N10 与 `PLAYKIT_DEBUG=0x10` 哈希做回归 |
| bridge dispatch 线程引入的退出/取消复杂度 | 退出挂住、ticket 泄漏、reset 与在飞的 process 竞争 | §3.11 定义三态 cancel、reset 排空、`close` 5 s 上限 + abandoned 策略；N5（seek）与退出用例覆盖 |
| refqueue 未来窗口 + 多帧输出（outq）的组合与 EOF 顺序 | 丢帧/顺序错/EOF 提前 | 完全照上游已验证模式（`vf_animejanai.c:2742-2756`、`2946-2963`），并用 N5/N6 哈希比对单线程同步路径 |
| 删除 VP 后失去 RGBA8 回退 | 某类输入（12bit/4:2:2）只能靠上游转换 | 输入格式只注册 NV12/P010，mpv 自动插 autoconvert；若用户禁 autoconvert，行为等同"滤镜不接帧"，可见且可解释 |
| 引擎 `g_lock` 串行 | 环深再大也无收益；性能天花板约 200 对/s | 默认 depth=2 且明确写在 §9.4 预期里；多 outstanding 只是队列容量，不是并行推理（§11 Q2） |
| 色度位置只支持 left | center/top-left 源有 0.5 px 色度偏移 | 记一次警告；实测这类源极少；如需要再加 siting 到 ShareParams |
| 真实 HDR 素材缺位 | 无法完成 §9.3 的主观确认 | 实现前由 lead 指定一部片（§11 前置条件） |
| 引擎与滤镜的 `pk_abi.h` 漂移 | 未定义行为 | 双侧 `static_assert` + N1 用例 + 文件头 canonical 注记 |

### 10.2 回滚

基线：根仓 `b9294b9`、mpv-src `31c0b2e`（两者工作树在开始时都是干净的）。

**滤镜回滚**（保留新引擎）：

```powershell
git -C E:\code\dlssg-vfi\mpv-src checkout 31c0b2e -- video/filter/vf_playkit.c meson.build
Remove-Item E:\code\dlssg-vfi\mpv-src\video\filter\pk_*.c, E:\code\dlssg-vfi\mpv-src\video\filter\pk_*.h
powershell -File E:\code\dlssg-vfi\work\build_mpv.ps1
```

因为新引擎保留 ABI 3 兼容壳（且 `vdlssg_bridge_abi()` 返回 4，旧滤镜的 `abi>=2` 判定成立），**不需要重编引擎**。这是把"引擎先落地、滤镜后切换"作为实现顺序的理由。

**引擎回滚**：

```powershell
git -C E:\code\dlssg-vfi checkout b9294b9 -- vs-dlssg/src/bridge.cpp
Remove-Item E:\code\dlssg-vfi\vs-dlssg\src\pk_abi.h
cmd /c "cd E:\code\dlssg-vfi\vs-dlssg\src && build.bat"
```

此时新滤镜走"无 `vdlssg_bridge_query` → 旁路"，播放正常但无插帧（可接受的最差回退）。

**整体回滚**：两个仓库各 `git reset --hard <基线>`，`work\mpvdev` 用 `work\sync_dev_mpv.ps1` 从基线重建。

---

## 11. 决策记录（Q1 已定，Q2 本期结论）

### Q1. 是否彻底删除 VideoProcessor（含 RGBA8 回退路径）？——**已定：删除**

- **用户决定（2026-11-28，页面选定）**：VideoProcessor **彻底删除**。选项 B（保留 RGBA8 + VP 回退）不再考虑，§5.5 的"何时需要 VideoProcessor：永远不需要"即为最终契约。
- 落地口径：滤镜**只接受 D3D11 NV12/P010** 输入（`mp_refqueue_add_in_format` 只注册这两种），输出只走引擎直写 YUV；引擎若只写 RGBA8（ABI ≤3 或 `out_format_mask` 无 YUV）**一律旁路**（`playkit: engine cannot write YUV; bridge unavailable`），**不 `mp_filter_internal_mark_failed`**、不禁用整链。
- 连带删除：`ID3D11VideoDevice/VideoContext/VideoContext1`、`CreateVideoProcessorEnumerator/CreateVideoProcessor`（`vf_playkit.c:489-522`）、两段式 Blt 与 `mid_tex`（`vf_playkit.c:1460-1500`、`:1629-1664`）、DXGI 色彩空间选择（`:976-1108`）、`PLAYKIT_1PASS/2PASS/INCS/OUTCS/OUTRANGE/NOYUV` 六个 env（§8.2 的别名表相应只保留 `PLAYKIT_DSTSTAT`）。
- 回退边界：用户禁用 autoconvert 且源不是 NV12/P010 时，滤镜拿不到帧（mpv 报格式不匹配），这是既定行为，不提供滤镜内回退。

### Q2. 引擎是否要在本期就支持"并行执行"？——**本期结论 A：只做排队，并行留作后续**

先厘清术语（这是上一版文档含糊的地方）：

- **排队（本期做，不需再决策）**：ABI 4 的 `submit` 入 bridge 的 FIFO，由 **bridge 的 dispatch 线程串行调用引擎**；`caps.max_outstanding = 2` 只表示"队列里可同时持有 2 个未完成 ticket"，**引擎仍然一次执行一个**（`ngx_session.cpp:1623` 的 `endAndWait` 本身就阻塞）。滤镜 depth=2 的收益是重叠 D3D11 拷贝/组帧与等待，不是并行推理。
- **并行（后续议题）**：放开 `ngx_session.cpp:77-78` 的 `g_lock`（或让 NGX/FSR4 允许多个 pending），让两个引擎调用真正同时在 GPU 上排队。

- **本期采用 A**：不做并行。`max_outstanding = 2`（队列容量），引擎串行，`VDLSSG_CAP_MULTI_OUTSTANDING` **不置位**。验收按 §9.4 的 -5% 门限，天花板 175–185 fps（1080p 2×）明示在文档里。
- **后续（B，不在本期范围）**：放开 `g_lock`，置 `VDLSSG_CAP_MULTI_OUTSTANDING`，`max_outstanding` 提到 3–4。收益：可能接近或突破"200 对/s"（`docs/vf-playkit-pipeline-2026-11-25.md:82-88`）。代价：NGX/FSR4 的线程安全性未知（`NGX_D3D12_EVALUATE_DLSSG` 与共享的 `queue_/fence_/list_` 都是 `Gpu` 单实例，`d3d12_ctx.cpp:1641-1668`），需要每个 outstanding 一套命令列表与 fence 值；验证面扩大到整个引擎，与"重写滤镜"的目标无关。
- 选 A 的理由：接口已经把"队列容量"与"并行能力"分成两个信号（`max_outstanding` vs `CAP_MULTI_OUTSTANDING`），后续放开不需要改 ABI；现在放开会把一次滤镜重写变成一次引擎并发改造。

---

## 附录 A：实现顺序建议（不改变设计，只给落地路径）

1. `pk_abi.h` + `bridge.cpp`/`bridge_pipeline.cpp` 的 ABI 4 实现与兼容壳（引擎侧先落地，旧滤镜继续可用）。
2. `pk_diag` / `pk_color` / `pk_device`（无 filter 依赖，可分别编译）。
3. `pk_bridge` + `pk_ring`。
4. `vf_playkit.c` 重写 + meson 登记；删除旧 worker/watchdog/VP/diagnostic 代码。
5. 测试：现有 8 条跑通 → 补 N1–N10 → 真实素材主观确认 → 性能 A/B。
6. 文档：`docs/vf-playkit-rewrite-2026-12-*.md` 记录实测数字（按项目约定，会话结束写 docs）。

## 附录 B：自检

- 模块行数加总：6 个 .c = 420+440+340+320+260+250 = **2 030**；6 个 .h = 211+150+100+110+70+60 = **701**；总计 **2 731**。最大单文件 `pk_bridge.c` 440 < 500。引擎侧实际为 `pk_abi.h` 211 + `dispatch.h` 85 + `dispatch.cpp` 233 + `bridge_internal.h` 69 + `bridge.cpp` 299 + `bridge_pipeline.cpp` 363（§2.5），最大 363 < 500。
- ABI 结构体：`caps`/`format`/`desc`/`result` 四个含 `struct_size`；`input` **不含**（v3 修正，§3.2），其校验靠显式字段（句柄非空 / `out_count==multi-1` / `multi<=max_multi` / fence 有效性）。偏移与 `sizeof` 已给出（caps 48 / format 56 / desc 168 / **input 80** / result 48），并规定双侧 `static_assert`（含 `offsetof(input,fence_handle)==56`）。
- **异步前提修正（v2）**：§3.3/§3.11 明确"引擎 process 同步阻塞"（`ngx_session.cpp:1623`、`d3d12_ctx.cpp:1656-1668`），异步性由 bridge 的 dispatch 线程提供；`max_outstanding` 语义统一为"队列容量，引擎仍串行"（§3.2/§4.2/§11 Q2）。
- **跨 API 排序修正（v2）**：§4.3 用强制共享 fence（`ID3D11Device5::CreateFence(D3D11_FENCE_FLAG_SHARED)` + `Signal` + 引擎 `queue->Wait`）替代原"待实测/TODO"，并规定不支持时直接旁路；`input` 新增 `fence_handle@56`/`fence_value@64`，`caps` 增 `VDLSSG_CAP_FENCE 0x0080`。
- 7 个缺陷：见 §1.3 表，逐条有机制与章节。
- 8 个现有用例：见 §9.1 表，逐条对应契约。
- 未写实现代码、未修改源码、未 commit、未跑编译。

### v3 修订（实现确认）

引擎侧 ABI 4 已实现并实测（build.bat 四 DLL 全绿、dumpbin 17 个 `vdlssg_bridge_` 导出、abi4_smoke exit 0）。据此回写 8 条与原文不符或原文未定的契约，均标注在对应小节：

1. `input` 无 `struct_size`；`submit` 的校验是句柄/`out_count==multi-1`/`multi<=max_multi`/fence 有效（§3.2、§3.5）。
2. 输出纹理 **不**按 `ALLOW_RENDER_TARGET|ALLOW_UNORDERED_ACCESS` 校验（D3D11 共享纹理经 D3D12 打开后 `Flags` 恒为 `NONE`），只校验 `Format/Width/Height` 并拒绝 depth-stencil（§3.5，标注"实测修正"）。
3. 选卡为硬约束：ABI 4 与兼容壳一律按 LUID，禁止 `adapterIndex=0`；仅兼容壳遇全 0 LUID 退回 auto 且只告警一次 `playkit: bridge_create without LUID, falling back to auto adapter`（§3.9）。
4. 引擎侧文件实际拆分：`bridge.cpp`(299) 导出层 + `bridge_pipeline.cpp`(363) 执行层 + `bridge_internal.h`(69)，另 `dispatch.h` 85 / `dispatch.cpp` 233 / `pk_abi.h` 211（§2.5、附录 B）。
5. `_open` 无状态码：失败 = `NULL` + UTF-8 错误文本，`E_*` 映射由滤镜完成，`caps_out` 失败时不写入（§3.3、§7）。
6. `_wait` 的 `VDLSSG_OK` 只表示 ticket 完成，成败看 `_result`；超时返回 `E_TIMEOUT` 且保留 ticket 与事件（§3.3）。
7. ABI 3 兼容壳：`_create` open 一次并缓存（8→NV12、10→P010），`_process` = submit+wait(60000)+result、`require_fence=false`，超时只 `cancel` 不 `result`，返回 0/1/2（§3.3）。
8. `_cancel` 对"正在执行"的 ticket：无论引擎随后成功或失败，`_result` 强制 `E_CANCELLED`，文本改写为 `cancelled while running`（§3.11）。
