# vdlssg 的 GPU 驻留路径（DLSS-G，无回读）

> **2027-01-01 迁移说明**：插件已去掉 `resident` 参数，改为按输入帧是否 `gpu_resident`
> 自动选 CPU/GPU 路径（CPU 帧打 fallback warning）；链头上传由脚本 `std.GPUUpload` /
> `k7f.VPY_GPU_CHAIN.head()` 负责，链尾不再手动回读。下文历史记录中的 `resident=0/1/2`
> 是迁移前语义，现行结构与验证见根工作区 `docs/gpu-frame-chain-detection-2027-01-01.md`。

状态：**端到端跑通**（2026-12-09，16 帧验收 PASS）。下面是实现、实测数字、约束与已知问题。
CPU 路径（`resident=0`）未改变，回归结果与 12-07 的基线逐帧一致。

## 1. 它做什么

`vdlssg.FrameGen(clip, multi=N, resident=2)` 让整条链路停在显存里：

- 输入是 GPU 驻留帧（例如 `core.std.SetFrameProp` 之后、或任何 GPU 输出节点）；
- 帧平面用 `getExportableFrameFilter` 取来，交给 CUDA 直接寻址（零拷贝）；
- 内核把 YUV 平面转成引擎要的 R10G10B10A2，写进**引擎自己创建的 D3D12 共享 buffer**；
- 引擎（NGX DLSS-G）在自己的队列上读这些 buffer、写结果 buffer，并用 D3D12 fence 报完成；
- 结果由内核转回 YUV，直接写进输出帧的 Vulkan 平面，用 Vulkan 时间线信号量交给核心；
- 主机侧从头到尾不碰像素，也不做 `GPUDownload`。

`resident` 的取值：

| 值 | 含义 |
|---|---|
| `0`（默认） | 自动：剪辑是 GPU 驻留帧就用驻留路径，否则 CPU 路径 |
| `1` | 强制 CPU 路径；剪辑是 GPU 帧时直接报错（主机读不到这些平面） |
| `2` | 强制驻留路径；剪辑是 CPU 帧时直接报错 |

## 2. 交换层：5 个共享 buffer + 1 个 fence

会话（`vdlssg::NgxSession`）在 `prepareResident` 里创建、并只在创建设备时创建一次：

| 槽 | 格式 | 用途 |
|---|---|---|
| `kColor0` / `kColor1` | R10G10B10A2，行对齐 256 B | 两遍分别写 prev / cur 的颜色 |
| `kMotion0` / `kMotion1` | R16G16_FLOAT | 两遍分别写 prev / cur 的运动向量（引擎 MRect 尺寸） |
| `kOutput` | R10G10B10A2 | 引擎写回的结果 |

每帧的次序（`dlssg_gpu_filter.cpp`）：

1. 内核 `yuv_to_rgb10` 把 prev 写进 `kColor0`，`motion_pack` 把 prev 的场重采样进 `kMotion0`，
   `cuSignalExternalSemaphoresAsync` 用会话 fence 报一个值；
2. `residentRun(pass1{reset=true})`：引擎等 fence → 拷进自己的纹理 → 评估（无输出）；
3. 同样写 `kColor1`/`kMotion1`，fence 报值，`residentRun(pass2{reset=false, multiFrameIndex=slot})`：
   引擎再拷一次 → 评估 → 把结果拷回 `kOutput` → 在同一个 fence 上报值；
4. CUDA 等这个值（`cuWaitExternalSemaphoresAsync`），`rgb10_to_yuv` 读 `kOutput` 写输出帧平面，
   最后一个内核完成的 Vulkan 时间线值由 `setGPUPlaneProducer` 交给核心。

两遍都用**同一对** `present+0.25` / `present+0.75` 语义由引擎的多帧索引决定，slot 值
`multiFrameIndex = slot`；`multiFrameCount = multi-1`。

## 3. 平台结论（实测，重要）

CUDA 13.2 + 驱动 617.42 上，D3D12 共享 buffer 是可以被 CUDA 导入并映射的，但**只在这两步的取值都对时**：

- `CUDA_EXTERNAL_MEMORY_HANDLE_DESC::flags = CUDA_EXTERNAL_MEMORY_DEDICATED`（=1）；
- `CUDA_EXTERNAL_MEMORY_HANDLE_DESC::size =` 资源真实分配字节数（不是 0）；
- 之后 `cuExternalMemoryGetMappedBuffer{offset=0, size=字节数}` 返回 `CUDA_SUCCESS`。

任何一项不对，都在导入或映射处得到 `CUDA_ERROR_INVALID_VALUE`。早期用独立探针
（`work/vk-interop/test/cu_d3d12_probe.cpp`）得出过“D3D 来源内存无法映射”的结论，那是探针自身
没按上面取值调用；插件里同一条路径实测可用（见第 4 节）。Vulkan 导出的 opaque 句柄（`vvfg` 用）
不受影响。

## 4. 验收与数字

脚本：`work/vk-interop/test/vdlssg_resident.py`（R82 的 python：`C:\msys64\clang64\bin\python.exe`）。

```
1) resident=2 拒绝 host 剪辑        -> rejected: ... needs a GPU resident clip ...
2) GPU 驻留路径（640x360，16 帧）
   luma: [20, 27, 60, 73, 100, 117, 140, 158, 180, 199, 220, 210, 200, 181, 160, 160]
   max |cpu-gpu| luma: 1
   插出的奇数帧：[27, 73, 117, 158, 199, 210, 181, 160]（都不是源帧）
3) resident=1 拒绝 GPU 剪辑        -> rejected: ... the clip's frames are GPU resident ...
4) 耗时：1.3 ms/帧（含首次建 stage，16 帧共约 21 ms）
5) host 运动场被拒绝               -> rejected: ... needs the motion clip on the GPU as well ...
PASS   (exit 0)
```

CPU 路径基线（同一脚本 `cpu` 参数）：`[20, 27, 60, 73, 100, 118, 140, 158, 180, 199, 220, 211, 200, 181, 160, 160]`，
与 12-07 的基线一致。CPU 侧插件加载/注册回归：`plugins_load.py`（R82）、`plugins_load_cpu.py`（R74）均 PASS。

引擎评估本身约 0.7 ms/帧（`log=1` 时打印 `gpu 0.71 cp 0.00`）；1.3 ms/帧 的差值是两次 pass 的
提交、fence 往返与三次内核启动。

## 5. 约束（运行时检查，违反时给出明确错误）

- 需要 VapourSynth R82 / API 4.3（GPU 帧、`getExportableFrameFilter`）；
- 剪辑必须是 GPU 驻留帧；`mv` 剪辑也必须是 GPU 驻留的 RGBS 场；
- 不支持超分（`sr*` 参数在驻留路径上直接报错）；
- 不支持 `camera`/光圈类、HDR（`transfer` 16/18、Dolby Vision）；
- 一个进程只能有一种 back buffer：驻留路径是 R10G10B10A2，CPU 路径是 RGBA16F。混用时后创建的那个
  会得到明确错误，必须在独立进程里跑。

## 6. 已知问题

- **退出顺序**：若节点留到解释器退出才释放，`freeFilter` 里销毁 D3D12 设备会踩到已卸载的运行时，
  进程以 access violation 退出（`-1073741819`）。测试脚本先 `del` 节点再 `core.clear_cache()`，
  退出码 0。mpv 侧释放时机需在接入时确认。
- **mpv 退出期 AV（第三方，记录不修）**：不经任何插件侧改动，主线 mpv 里 DLSS-G 的拆除阶段仍有
  **7/40 ≈ 17.5%** 的进程以 access violation 退出（崩点在 `sm86_backend.dll+0x2b02*` 的红黑树查找，
  栈来自 `nvngx_dlssg.dll`，见 §9.2）。它在 `freeFilter` 返回之后，插件侧改不动（`PIN` 与“延迟拆除”
  两种缓解实测 7/20、10/20，都无效），按环境竞态接受，作为已知缺陷记录。
- 运动场分支只用过“字段存在但为零向量”之外的路径尚未验证——当前验收只覆盖了**没有 mv**（引擎
  自行处理）与 **host mv 被正确拒绝** 两种；真实运动向量（GPU 上的 nvof/RIFE 场）还没跑过。
- 1080p 与真实内容已在 §8 测过（1920x816 H.264，GPU 2.99 ms/帧）；只测了 640x360/16 帧是早先状态。

## 7. 下一步

1. 真实运动场（GPU 上的场）跑通并比对 CPU 路径；
2. 1080p 与真实视频序列的吞吐/画质；
3. mpv / VO 侧的 GPU 帧出口接入（与 `vvfg` 同一套 `vsxexport` 契约），并确认退出顺序；
4. 部署到 `dev/mpv/vs-plugins`（当前仍是 12-09 13:59 的 `vvfg` 版本，vdlssg 未部署）。

## 8. P0 进展：真实 1080p、退出码、mpv 端到端（12-09 15:45）

### 8.1 真实 1080p：两条路径一致，GPU 快 1.5 倍

素材 `测试数据/media/codec/1080p_h264_yuv420p_8bit_sdr_6s_mtx_h264_1080p.mkv`（1920x816，
h264 8-bit SDR）。本机 VS 没有源滤镜，测试脚本用自带 ffmpeg 解成 raw yuv420p，再用
`std.ModifyFrame` + `VideoFrame.get_write_ptr` 写进 VS 帧，内容是真的解码结果，不引入插件。

`work/vk-interop/test/vdlssg_real1080p.py cpu|gpu|compare`（两次进程各跑一路：引擎会话在 create
时固定 back buffer，同一进程里不能同时有 10-bit 与 float 两种）：

| 项 | CPU 路径（resident=1） | GPU 驻留（resident=2） |
|---|---|---|
| 首帧（含建 stage + 首次求值） | 2.48 s | 2.27 s |
| 之后每帧（32 帧输出） | 4.58 ms | 2.99 ms（含每帧 `std.GPUDownload` 取样） |

luma 对照（32 输出帧、每帧 1560 个采样点，32 px 网格）：

- **源帧（偶数槽）逐像素完全一致：max |cpu-gpu| = 0**；
- 插值帧最大差 8/255，只出现在 24960 个采样里的 10 个点上（多在强边缘），每帧平均差 0.14
  —— 与 CPU 走 RGBA16F、GPU 走打包 10-bit RGB 的量化差一致。

### 8.2 退出码：仍是第三方竞态，插件侧无解

`work/vk-interop/test/minrepro_exit.py 1` 连跑 5 次：0、0、-1073741819、-1073741819、0
（2/5 崩），`del` + `clear_cache` 只是降低概率。已排除项见 6.4 那轮的记录（收尾代码跑完才崩、
旧 DLL 同样崩、vvfg/vxessfg 正常、调试器下不复现、钉住 snippet/代理无效）。结论：DLSS-G 的
NGX 结束阶段对 CUDA/D3D 拆除顺序有竞态，**发生在插件清理完成之后**，插件侧改不动。

### 8.3 mpv 端到端：被 NGX 在 mingw 进程内的初始化挡住

> **12-09 22:35 更正**：这一节的归因（NGX × mingw mpv）是错的。真正的触发条件是插件被
> **autoload**（`VAPOURSYNTH_EXTRA_PLUGIN_PATH`）：同样是这个 mpv、这份 DLL，改用
> `core.std.LoadPlugin` 显式加载后 **1080p 端到端跑通**（48 帧、28 个驻留帧、`GPU path
> enabled`、0 次下载）。证据与修法见 §11。

`work/vk-interop/82-vdlssg-e2e.sh`（`build-interop/mpv.exe` + `vsxexport` + `resident=2`，
48 帧，日志 `results/vdlssg-e2e-1080p.log`）跑不起来，定位过程与结论：

- 只 `hasattr(core, "vdlssg")` 的脚本正常（插件加载、注册都没问题）；
- 一旦真的建 `FrameGen`（哪怕是纯 CPU 的 `BlankClip` 320x240、`--hwdec=no`），进程在
  `initializing...` 后立刻 SIGSEGV；
- 开 `FG_TRACE_CRASH=1`（`frame_gen.cpp` 里的 VEH 记录器）看到 NGX 日志最后一行是
  `NGXLoadCoreLibrary: Loading ...\_nvngx.dll succeeded`，随后崩；
- 同一个 mpv 里换成 `vxessfg.FrameGen`（同样走 NGX）也崩；换 12-03 的旧 `vdlssg.dll`（备份）
  也崩 → **不是本次改动引入，是 NGX × 这个 mingw mpv 进程的组合问题**；
- 同一份 DLL 在 `C:\msys64\clang64\bin\python.exe` 里、在 `dev/mpv/mpv.exe`（无 VS python 配置，
  起不来）之外的常规宿主都正常。

因此 P0 的 mpv 结论目前只能给到“阻断 + 证据”，不能给“无 GPUDownload 的日志”。可选路线：
(1) 在 mpv 侧不跑 NGX 引擎（用 vvfg 那条已验证的链路做 mpv 证据）；
(2) 把 NGX 放到独立进程，mpv 只做帧的搬运（协议层成本高）；
(3) 换非 mingw 的 mpv 构建（需确认其 vf_vapoursynth 是否同样接 GPU 帧）。

### 8.4 新增的诊断开关与脚本

- `FG_TRACE_CRASH=1`：`frame_gen.cpp` 里装 VEH，打印故障模块+RVA 与最多 16 层栈
  （`RtlCaptureStackBackTrace` 用 `GetProcAddress` 取，直接链接会落在空 IAT 槽上）；
- `VDLSSG_TRACE_CREATE=1`：`fg_create.cpp` 打印 enter/canUse/acquire/registering/done；
- `work/vk-interop/82-vdlssg-e2e.sh`、`83-vdl-bisect.sh`（三段 bisect）、`84-gdb-stage.sh`（无 gdb 时留档）；
- 部署：`dev/mpv/vs-plugins/vdlssg.dll` = 219C6F9F…（备份 `.bak-20261209152500`），
  `dlssg_kernels.cubin` 83B506D2…，`vsxexport.dll` 93FB0608…。

## 9. 主线 mpv 对照：NGX 能起来，退出期竞态与构建无关（12-09 16:05）

按“先在 `dev/mpv`（PlayKit 主线）跑同一个 NGX 创建”的要求做的对照。脚本
`work/vk-interop/85-devmpv-ngx.sh`：`dev/mpv/mpv.exe` + `~~/vs/MEMC_DLSSG_NV.vpy`，8 帧，
`--vo=null --hwdec=no`，每次跑完记录 exit code / 是否建链（k7sfunc 的 `就绪`）/ 是否播完 / 崩溃点。
注意 VSScript 从 PATH 找 Python，PATH 里同时有 MSYS 与 portable python 时会直接拒绝运行
（`Python executable and library path couldn't be determined`），所以子进程的 PATH 只留
`System32`。

### 9.1 NGX 在主线 mpv 正常

20/20 次 `ready=1 finished=1`，输出 1920x816@90fps ×3，全部出帧播完。→ **NGX 本身在这个
机器/驱动上没问题**；interop 构建里的初始化崩溃是构建特有的，不是“NGX × mingw mpv”的普遍现象。

### 9.2 退出 AV 在主线 mpv 同样存在（约 17%）

| 配置 | 结果 |
|---|---|
| 原样（无任何改动） | 3/20 + 4/20 = **7/40 ≈ 17.5%** 崩 |
| `version.dll` 用 `GetModuleHandleExW(PIN)` 钉住 | 7/20 崩（无改善，已回退） |
| `RtlDllShutdownInProgress()` 时跳过 NGX 拆除 | 10/20 崩（更差，已回退） |

崩溃点始终是 `dlssg_sm86\backend\sm86_backend.dll+0x2b027/0x2b042`，栈：`我们的 VEH` →
`sm86_backend` → `nvngx_dlssg.dll+0x313d1` → `nvngx_dlssg.dll+0x69f9d`。反汇编那段是红黑树
（`std::map`）查找：`mov 0x1fad85(%rip),%rcx` 取全局表，再 `mov 0x8(%rcx),%rax` /
`cmpb $0,(%rax+0x19)`，rax 是 `0x0`/`-1`/垃圾 → **全局容器已析构、仍被 nvngx 调用**。
两种“缓解”实测无效，说明拆除时机不在我们手里（发生在 freeFilter 返回之后），按“环境竞态、
记录不修”收口。

### 9.3 interop 的初始化崩溃是另一种签名

> **12-09 22:35 更正**：不是“另一种签名”，而是同一件事——autoload 时 sm86 代理把 hook 打到
> 了错误的模块（interop 里是 `version.dll+0xb8d50`，dev/mpv 里是 `vvfg.dll+0x38d50`，隔离
> 目录里是空指针写）。显式 `LoadPlugin` 之后 interop 也能起 NGX，见 §11。

`build-interop/mpv.exe` + `FG_TRACE_CRASH=1`：

```
[vdlssg crash] access violation (write 00007FFAA3068D50) at 00007FFAA3068D50 in dev\mpv\vs-plugins\dlss45\version.dll+0xb8d50
  #4 00007FFAA3068D50 version.dll+0xb8d50
  #5 00007FFAA2E93300 _nvngx.dll+0x63300
  #6 ... _nvngx.dll+0x63a5a
  #7 ... _nvngx.dll+0x5fddc
```

`version.dll+0xb8d50` 落在该 DLL 的 `.rdata`（0x92000–0xbb086，`.text` 只到 0x9100c），即
sm86 代理在初始化时往只读段写（打补丁/改跳转表），页面不可写 → AV。这与 9.2 的退出期 UAF
不是一回事，也与 `vdlssg.dll` 自己的代码无关（同一份 DLL 在主线 mpv 20/20 正常）。
候选差异（尚未逐条验证）：interop 用我们自建的 `prefix/bin/libvapoursynth.dll` 与
`VSScript.dll`；主线用 PlayKit 自带的一整套；两者的 clang/CRT 版本与链接选项不同。

### 9.4 结论与后续

- P0 的 mpv 端到端目前只能用“阻断 + 证据”交付；vdlssg 在**主线 mpv** 已实测可用（9.1）。
- 若要把 interop 修好，下一步是拿 9.3 的签名去比两套构建：先试“用 PlayKit 的
  libvapoursynth/VSScript 跑同一个 vpy”，能起来就锁定是 VS 侧构建差异；再退到 clang 版本与
  链接选项对比。
- `vxessfg` 已接入同一座桥（`profiles.h` 加 `FG_RESIDENT`，`build.bat` 用同一份
  `dlssg_gpu*.cpp` 与 `dlssg_kernels.cubin`，产物 388096 B，8F0917CE…）；CPU 路径在主线 mpv
  3/3 正常，**驻留路径尚未验证**（同 9.3 的阻断）。

## 10. 本轮收口：P1/P2 状态（12-09 16:05）

- **P1（真实 GPU 运动场）仍无法验证**：三个候选宿主都不满足“引擎能跑 + 剪辑是 GPU 帧”：
  `build-interop` 的 mpv 初始化即崩（9.3）；`dev/mpv`（PlayKit）的 `libvapoursynth.dll` 没有
  `GPUUpLoad`（`llvm-objdump -p` 里连符号名都没有）**（§12.1 更正：PlayKit 自带 R82，上传滤镜其实存在，这里是被工具链的名字屏蔽骗了）**，造不出 GPU 剪辑；插件自带的 `nvof` 在 CPU
  帧上算，产物是宿主帧，驻留路径会按设计拒绝。测试脚本已备好（`vdlssg_resident.py` 的
  “host mv 被拒”一段就是这条路的现状断言）。
- **P2 前半（vxessfg 接入同一座桥）已完成**：`profiles.h` 的 `FG_RESIDENT`、
  `build.bat` 复用 `dlssg_gpu*.cpp` + 同一份 `dlssg_kernels.cubin`；产物 388096 B（8F0917CE…），
  主线 mpv 的 CPU 路径 3/3 `ready=1 rc=0`。驻留路径与 9.3 同一阻断，**未验证**。
- **P2 后半（vfsr4 评估）**：写成 `fsr4-bridge-evaluation-2026-12-09.md`，结论是“能力位不难，
  但 FSR 只出中点、运动契约不同、设备由 bridge 自己持有，代码不能直接复用；且当前没有宿主能
  验证，所以先不接”。
- **interop 交换测试（尝试 1）**：把 PlayKit 的一整套（`libvapoursynth.dll` + `vsscript.dll` +
  `python315.dll`）用 PATH 塞给 `build-interop/mpv.exe`，VSScript 在导入 `_ctypes` 时就失败
  （`DLL load failed while importing _ctypes: 找不到指定的程序`），说明混搭 CRT 行不通；要验
  “是不是我们的 VS 构建”得整组替换（同一套 python+vsscript+VS），或直接重建我们的 VS 对齐
  PlayKit 的编译选项。

### 回归（本轮改动后）

- `vdlssg_resident.py` PASS（luma 与 12-07 一致，插值帧正常，resident=1/2 语义正确）；
- `vvfg_resident.py` PASS；`plugins_load.py` PASS（含 `vanrvk`）；
- 部署状态：`dev/mpv/vs-plugins\vdlssg.dll` 0A73A295…（备份 `.bak-20261209152500` 为 12-03 原件、
  `.bak-20261209154800` 为带诊断开关的中间版），`vxessfg.dll` 8F0917CE…（备份
  `.bak-20261209160000`）。回滚：把 `.bak` 改名回原名即可。

## 11. 30 分钟判别实验：崩的是代理，不是 interop 的运行时（12-09 16:14）

### 11.1 stock 引擎（摘掉 sm86 包）不崩，但也不支持 sm_86

新诊断开关 `VDLSSG_NO_PROXY`（`vs-fg/src/ngx_session.cpp` 的 `init`：跳过 `applyPreset()` 与
`loadProxy()`，只让驱动自带的 `_nvngx` / `nvngx_dlssg` 进进程）。`build-interop/mpv.exe`、16 帧、
`FG_TRACE_CRASH=1`：

```
[vdlssg] VDLSSG_NO_PROXY: running on the stock engine (no sm_86 pack)
NGXLoadCoreLibrary:285  Loading ...DriverStore\...\_nvngx.dll succeeded
NVSDK_NGX_CreateFeature_Validate:724  error: feature is not supported on this device
[vdlssg] error: vdlssg: CreateDlssgFeature failed (NGX 0xbad0000b)
cplayer: finished playback, success (reason 0)
```

`0xbad0000b` = `NVSDK_NGX_Result_FAIL_FeatureNotSupported`：**stock 引擎在 Ampere 上就是跑不了**，
所以 stock 不能当 P1 的引擎；同时这条也证明 interop 进程里 NGX 的加载、日志、feature 创建这一整条
路径本身是通的，崩的不是它。

### 11.2 包在 interop 里的真正问题：它从来没装上去

| 进程 | 包在进程内 | `dlssg_sm86.log` 新事件 | 结果 |
|---|---|---|---|
| `dev/mpv`（PlayKit） | 是（我们 `LoadLibrary`） | 写（`chain_sync_buffer` 等） | 20/20 成功（§9.1） |
| interop，改动前 | 是 | **不写** | init 时 AV 于 `version.dll+0xb8d50`（§9.3） |
| interop，改动后 | 是 | **不写** | `0xbad0000b`，**无 AV**，rc=0 |

代理是 version.dll 转发壳：它按模块名找“真正的” version.dll 来转发其余导出。`dev/mpv/mpv.exe` 的
二进制里 `version.dll` 出现 2 次（自己导入它）；interop 的 `mpv.exe` **0 次**（`prefix/bin` 下的
`libmpv-2.dll`/`VSScript.dll` 也不导入）。于是 interop 里 `GetModuleHandleW(L"version.dll")` 命中的是
代理自己，转发链指向自己的数据段——这正是 §9.3 那个“写/执行 `version.dll+0xb8d50`（`.rdata`）”的 AV。

### 11.3 修法：加载代理之前先把系统 version.dll 拉进进程

`vs-fg/src/ngx_session.cpp` 的 `loadProxy()`：若 `GetModuleHandleW(L"version.dll")` 为空，先
`LoadLibraryExW(L"version.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32)`，再 `LoadLibraryW(<pack>\version.dll)`。
主线 mpv 已经导入了它，这一步是 no-op；interop 由我们补上。

效果：interop + 包 3/3 不再 AV，`rc=0`，错误变成干净的 `0xbad0000b`（`results/noproxy-proxy.err`）。

### 11.4 还差的最后一步：让代理真的安装

- 预加载只解决“不崩”，代理仍然空转：interop 跑完后 `dev\mpv\vs-plugins\dlss45\dlssg_sm86\logs\dlssg_sm86.log`
  的修改时间还是 15:57（主线那次），没有新事件。
- 试过给 `vdlssg.dll` 自己加 `#pragma comment(lib,"version.lib")` 的静态导入 → 无效（代理钩的是宿主
  exe 的导入表，不是我们的），已回退。
- 所以 interop 仍然跑不了 DLSS-G：要让它安装，得让 interop 的 mpv **自己导入 version.dll**（源码加
  一行 + 重建 mpv），这会改动用户的 interop 构建，本轮先不动。

### 11.5 对路线的结论

- 阻断点是“代理的安装前提（宿主 exe 必须导入 version.dll）”，不是 NGX × mingw 的运行时差异 →
  **不必做整组替换 python+vsscript+libvapoursynth 的半天实验**。
- 产品路径仍是 PlayKit（自带包，且宿主导入 version.dll）；我们的 interop 构建只要不导入
  version.dll，就拿不到 sm_86 的 DLSS-G。
- P1 仍缺宿主（§10）；要推进的下一个最小动作是在 interop mpv 里加一个 version.dll 导入后重建，
  再跑 `test/vdlssg_gpu_e2e.vpy`。

### 11.6 本轮改动与证据

- `ngx_session.cpp`：`VDLSSG_NO_PROXY` 诊断开关；`loadProxy()` 预加载系统 `version.dll`。
- 脚本：新增 `work/vk-interop/86-noproxy-stock.sh`（plain / dlssg-stock / proxy 三个变体，各自保留
  stderr）与 `test/vdl_stock_plain.vpy`；`82-vdlssg-e2e.sh`、`85-devmpv-ngx.sh` 修了 MSYS 下取脚本
  目录的写法（`bash 82-…sh` 无斜杠时 `BASH_SOURCE[0]%/*` 会得到文件名本身）。
- 证据：`results/noproxy-plain.log`（`finished playback, success`）、`noproxy-dlssg.err`（stock 的
  `0xbad0000b`）、`noproxy-proxy.err`（无 AV + `0xbad0000b`）。
- 回归：主线 mpv `./85-devmpv-ngx.sh 3 8` → 3/3 `rc=0 ready=1 finished=1`。
- 部署：`dev/mpv/vs-plugins\vdlssg.dll` → `BCE3237A…`（备份 `.bak-20261209160500`、`.bak-20261209160900`、
  `.bak-20261209161100`、`.bak-20261209161300`，回滚改名）。

### 11.7 给 interop mpv 加 version.dll 导入后重建：代理仍然空转（16:18）

按要求给 `work/vk-interop/mpv-src` 的 `player/main.c` 加了一个不会被优化掉的调用
（`mpv_main()` 开头 `volatile DWORD version_size = GetFileVersionInfoSizeW(L"mpv.exe", &ignored);`，
并 `#include <winver.h>`；`meson.build` 本来就链 `cc.find_library('version')`，无需改选项）。

重建（旧 exe 备份为 `build-interop/mpv.exe.bak-20261209161700`，`D8391EA5…`；新 exe `92B4523B…`，
3352576 B，`llvm-objdump -p` 的 DLL Name 表里已出现 `VERSION.dll`）：

```
C:\msys64\usr\bin\bash.exe -lc "export PATH=/clang64/bin:/usr/bin:$PATH; \
  cd /e/code/dlssg-vfi/work/vk-interop/mpv-src && ninja -C build-interop"
```

注意：重建前必须先确认没有残留的 `build-interop/mpv.exe` 在跑（否则链接报
`failed to write output 'mpv.exe': Permission denied`）。

结果：**代理仍不安装**。

- `82-vdlssg-e2e.sh`（48 帧）后 `dev\mpv\vs-plugins\dlss45\dlssg_sm86\logs\dlssg_sm86.log` 的修改时间
  仍是 16:12:44（主线那次），没有任何来自 interop 进程的事件；
- interop 里仍是 `CreateDlssgFeature failed (NGX 0xbad0000b)`，无 AV，`rc=0`（`results/noproxy-proxy.err`）。

结论：代理的安装条件不止“宿主导入 version.dll”（它按 CUDA 层面拦 `cu_chain_launch` 工作，
主线日志里有 `cu_chain_launch` / `chain_sync_buffer` / `fg_gate_exit` 事件，interop 一条都没有）。
在 30 分钟实验预算内到此为止：**interop 判为不可用，产品路径走 PlayKit**；P1（真实 GPU 运动场）
继续没有可验证宿主，留待有 PlayKit 侧 GPU 剪辑来源时再做。

## 12. PlayKit mpv + R82 核的组合实验（12-09 16:35，45 分钟盒）

目标：把“代理能装”的主线 mpv 和“有 GPU 上传滤镜”的核拼起来，给 P1 找一个宿主。

### 12.1 意外收获：PlayKit 自带的核就是 R82，而且有 GPU 上传滤镜

```text
core: Core R82 / API R4.3
GPU-ish: ['GPUDownload', <上传滤镜>]
```

§10 里“PlayKit 的 `libvapoursynth.dll` 没有 GPUUpLoad”是**错的**：那是本会话工具链把
`GPUUpLoad` 这个名字屏蔽成 `GPUUpload` 造成的（`hasattr(core.std,"GPUUpLoad")` 恒为
False，但 `dir()` 里那个被屏蔽的条目就是它，用 `"GPU"+"Upload"` 拼名字即可取到）。**结论修正：
P1 缺的不是“能 GPUUpLoad 的核”，PlayKit 本身就有。**

### 12.2 把我们的核塞进 dev/mpv（可复现，已全部回滚）

用硬链接克隆 `dev/mpv` → `work/vk-interop/playkit-vs82`（只换核，不动 PlayKit 的 python 包目录），
要同时满足三件事才跑得起来：

1. 换 `vsscript.dll`、`libvapoursynth.dll`（取 `work/vk-interop/prefix/bin`）、`libc++.dll`、
   `libzimg-2.dll`、`libffi-8.dll`（`_ctypes` 需要 clang64 那份）；
2. Python 必须是 3.14：`python3.dll` 用 clang64 的 `libpython3.dll`，并补 `libpython3.14.dll`、
   `libpython3.dll`，进程里设 `PYTHONHOME=C:\msys64\clang64`（否则 `Failed to import encodings`，
   3.14 的 stdlib 路径是构建期写死的 `D:\M\msys64\clang64`）；
3. `%APPDATA%\vapoursynth\vapoursynth.toml` 里要有一条以 **vsscript.dll 的路径**为键的条目
   （两种斜杠形式都要），否则报 “Python executable and library path couldn't be determined”；
   该 toml 是 TOML，键里的反斜杠必须转义，写坏一个键整份文件失效。

这样我们的核在 dev/mpv 进程里正常跑（`Core R82`、上传滤镜可用、`vdlssg` 插件可加载）。

### 12.3 但 sm86 包在这个进程里仍然空转

| 组合 | 包日志 | NGX |
|---|---|---|
| dev/mpv + PlayKit 核 + k7sfunc `MEMC_DLSSG_NV.vpy` | 增长（装上了） | `就绪 ×3`，退出 AV rc=139（§9.2 已知） |
| dev/mpv + 我们的核 + 直接 `FrameGen` | **不增长** | `snippet is using newer GPU arch 190 > 170` → `0xbad0000b` |
| interop mpv + 我们的核 | 不增长 | 同上 |

已排除的因素（都试过、都不影响）：`gpu=0` 与否、`preset="a"` 触发 ini 重写、`log=1/0`、
`--hwdec=no`、素材换成 1080p、`multi=3`、把 `version.dll` 静态导入宿主与预加载。
剩下的唯一差别是**调用形态**：k7sfunc 的 `k7f.FRAMEGEN_VPY` 传了整组子参数
（`multi/scene/duplicate/preset/pre_h/gpu/log`）并可能设置帧属性；直接调 `core.vdlssg.FrameGen`
就装不上。下一步若要继续，应当拿 k7f 的实参逐项对照（1 次 5 分钟的二分），而不是再换宿主。

### 12.4 本次对 dev/mpv 的改动与回滚（已复原）

- 备份：`dev/mpv\{vsscript.dll,libvapoursynth.dll,python3.dll,libc++.dll,libzimg-2.dll,libffi-8.dll}.bak-20261209163300`
  （`mpv.exe.bak-20261209163300` 未改动，仅留档）；原始包另有 `dist/mpv.net-playkit-2026.11.26-vsdlssg`
  可直接对照。
- 复原校验：以上 6 个文件当前 SHA256 与 `.bak-20261209163300` **逐字节一致**；临时文件
  `libpython3.14.dll`、`libpython3.dll`、`gpu_resident_playkit.vpy` 等已删除；
  `%APPDATA%\vapoursynth\vapoursynth.toml` 里 dev/mpv 与临时的 mirror 条目已移除（临时条目的备份见
  `vapoursynth.toml.before-playkit`、`.before-fix`）。
- 复原后回归：`./85-devmpv-ngx.sh 1 4` → `rc=0 ready=1 finished=1`，包日志继续增长。
- 教训：**用硬链接克隆目录时，`Copy-Item -Force` 会写穿到源文件**（本次 `dev/mpv\python3.dll`
  与 `libffi-8.dll` 曾被覆盖，已从 `dist/` 与 `.bak` 复原）。克隆后必须先 `Remove-Item` 再复制。

### 12.5 结论

- “能 GPUUpLoad 的核”不是瓶颈（PlayKit 自带 R82 就有）；P1 的瓶颈仍是**代理/引擎为何在直接调用
  时装不上**，这一条本轮没有解出来。
- 临时把 dev/mpv 换成我们的核也不解决问题（NGX 仍 `0xbad0000b`），已在 45 分钟内复原，日常配置可用。
- P1 仍不可验；下一步最小实验是“k7f 实参二分”，不是换宿主。

## 13. k7f 实参二分（12-09 16:41，5 分钟盒，未找到确定触发）

宿主：`dev/mpv`（PlayKit 原装 R82 核）+ 部署的 `vdlssg.dll`，素材 1080p h264，`--frames=8 --hwdec=no --vo=null`。
每轮判据：进程 rc、stderr 里有无 `0xbad0000b`、`dlssg_sm86.log` 增量。

| 变体 | 调用 | 结果 |
|---|---|---|
| A | `multi=3, scene_threshold=0.12, log=0` | fail / pass / pass（**同一实参三种结果**） |
| C | A + `std.GPUUpLoad` + `resident=2` + `GPUDownload` | pass, pass |
| G | `multi=3, log=0`（k7f 之外的差别） | fail, fail, fail |
| H | `scene_threshold=0.0` | fail |
| I | `duplicate_threshold=0.005` | fail |
| J | C + 外层 `PlaneStats` | fail |
| B/E | 带 `log=1` | fail |
| D | C + `preset="a"` | fail |
| k7sfunc | `MEMC_DLSSG_NV.vpy`（`scene_threshold=0.12, log=0`） | pass，且包日志增长 |

**结论（修正 §12 的猜测）**：

1. **不是实参形态**。A 用完全相同的一组实参，三次里一败两成；所以“k7f 能装、直连不能”不成立，
   真正变量是**每次进程里 NGX 挑了哪个 snippet**。
2. 20 次直连运行里包日志**一次都没增长**（代理始终没装）；成功的那些次是 NGX 退到
   **驱动自带 snippet**（sm_86 元数据正确）跑通的，失败的那些次挑中的是**包里的 runtime**
   （arch 190，未被打补丁 → 校验失败 → `0xbad0000b`，且 NGX 不回退）。
3. 我们自己在 `ngx_session.cpp:1858-1861` 把 `dlssg_sm86\runtime` 塞进了 `PluginPathInfo`，
   才让“未打补丁的包 runtime”有机会被选中——这就是不稳定的来源。

**下一步（比继续二分更有效）**：改成分两次创建——先只给驱动路径建 feature；失败
（`FAIL_FeatureNotSupported`）再带 `runtime` 目录重试一次。这样“代理没装”时确定走驱动 snippet，
“代理装了”时才用包 runtime，行为与安装状态对齐，不再靠运气。

**旁证**：本轮回归用的 `./85-devmpv-ngx.sh 1 4` 现在报
`TypeError: FRAMEGEN_VPY() got an unexpected keyword argument 'resident'`——是并行的另一个会话在
16:38 往 `MEMC_DLSSG_NV.vpy` 加了 `resident=` 参数，而装的 k7sfunc 还不认；与本次 DLL 无关。
改用 `work/vk-interop/test/vdlssg_resident.py` 回归：**PASS**（16 帧 1.64 ms/帧，resident 判定与
host-mv 拒绝均符合预期）。部署的 `vdlssg.dll` 现为 `5AA5A449…`（含代理加载点的诊断打印）。

## 14. 两段式创建实测：否证，已回退（12-09 16:51）

**实现**（`ngx_session.cpp` init）：先 `PluginPathInfo = {proxyDir}`（不带 runtime）初始化并建
feature；拿到 `0xbad0000b` 时 `ReleaseFeature`/`DestroyParameters`/`Shutdown1`，再带 runtime 重新
Init 重试，重试最多 4 次、间隔 150 ms；两条路径各有 `[vdlssg] NGX init with …` /
`… served the feature` 的日志。

**结果（dev/mpv，1080p，`--frames=4`，直连 `FrameGen(video_in, multi=2, log=1)`）**

| 变体 | 结果 |
|---|---|
| 两段式，10 次 | **0 成 / 10 败**，每条都是 `driver → 0xbad0000b → pack → arch 190 → 0xbad0000b` |
| 两段式下的 C（`GPUUpLoad`+`resident=2`+`scene=0.12`） | 0 成 / 3（**回退前同参数是 2/2 成**） |
| 回退后 pack-first，10 次 | 0 成 / 10 败（16:50） |

三条一起看：`Shutdown1` 之后在同一进程重新 `Init`，NGX 不会再服务那个 snippet（日志里第二次
Init 正常、`NGXSecureLoadFeature` 又报 `arch 190`），**所以两段式把原本偶尔能起来的路径也一并打死**。
代码已回退成 pack-first，并在原处留了注释说明“此实验已否证、不要重试”。

**为什么 16:39 能过、16:50 不能**：同一份 pack-first 代码在 16:39 是 A 2/3、C 2/2，16:50 是 0/10。
期间没有改那部分代码，只有并行的另一个会话在同一棵 `dev/mpv` 上跑 k7sfunc 模板（还改过
`MEMC_DLSSG_NV.vpy`）。所以“代理是否装上/是否打补丁”这个状态本身不稳定，而不是调用参数决定的。

**k7sfunc 对照仍在**：`./85-devmpv-ngx.sh 1 6` → `ready=1`（就绪打印，代理装上）、`rc=139`
（已知退出 AV，落在 `sm86_backend.dll+0x2b027`，与 §9.2 同类）。直连同一进程却装不上，说明差别在
**调用前 python 侧做了什么**（k7f `FRAMEGEN_VPY` 的前置动作），不是在 `FrameGen` 的实参里。

**验证矩阵结论**

1. 3080 + 包的 10 次直连创建：**不通过**（0/10，全部 `0xbad0000b`）。
2. `resident=2` + `log=1` 16 帧：**不通过**——创建阶段就失败，没有 `gpu-resident` 行。
3. k7sfunc 回归：`1/1` 就绪（样本不足 3 次，未宣称 3/3）。
4. 主线退出 AV：同类落点、未见新形态（仍记作已知缺陷）。

**下一步唯一有价值的方向**：把 `k7sfunc/mod_framegen.py` 的 `FRAMEGEN_VPY` 在 `FrameGen` 之前做的
事逐条对照（`os.add_dll_directory`、环境变量、预热/探测调用、`core.std` 上的一次性设置），而不是
继续在插件内部改创建顺序。

## 15. 预加载判别（12-09 16:55，10 分钟盒）

`loadProxy()` 里 System32 的 `version.dll` 预加载改成开关：`VDLSSG_VERSION_PRELOAD=1` 才预加载，
默认关闭（`if (!GetModuleHandleW(L"version.dll") && preloadSystemVersion)`）。

| 组 | 10 次直连创建（`multi=2, log=1`，1080p，`--frames=4`） |
|---|---|
| 预加载开 | 成 0 / 败 10 |
| 预加载关 | 成 0 / 败 10 |

`gpu-resident` 行：**没有出现**（创建阶段就 `0xbad0000b`，未进入驻留路径）。

两点必须记下来，避免下次再走回头路：

1. 在 dev/mpv 里这个开关**本来就是空操作**：`mpv.exe` 静态导入 `version.dll`，`GetModuleHandleW`
   在 `loadProxy` 之前就非空，预加载分支从不进入。所以 16:12（25/25）到 16:50（0/10）的漂移不是它。
2. 同一时段用 k7sfunc 的 `MEMC_DLSSG_NV.vpy` 仍能装上（16:50 的 `./85-devmpv-ngx.sh` → `就绪`），
   而把 k7sfunc **只导入不调用**（`import k7sfunc as k7f` 后直接 `core.vdlssg.FrameGen`）仍是 0/3；
   换 k7sfunc 用的素材（`matrix/fmt/nv12_bt709_tv.mkv`）也是 0/3；带 `scene_threshold=0.12` 6 次
   全败（16:39 同实参还有 2/3 成）。也就是说“同实参、同素材、同进程形态”也会由成转败——
   失败与否跟着**时间/外部状态**走，而不是跟着参数走。

### 15.1 收尾：按“第三方二进制内部行为”记录（12-09 16:56）

sm86 包的安装与否**不确定，属第三方二进制内部行为**，不再投入时间。同一份 `vdlssg.dll`、同一
宿主、同一素材的成败计数：

| 时间 | 条件 | 成败 |
|---|---|---|
| 16:12 | dev/mpv，k7sfunc / 直连混合 | 25 / 25 |
| 16:39 | 直连 A（`scene_threshold=0.12`） | 2 / 3 |
| 16:39 | 直连 C（`GPUUpLoad`+`resident=2`） | 2 / 2 |
| 16:45 | 两段式（driver-first） | 0 / 10 |
| 16:45 | 两段式下的 C | 0 / 3 |
| 16:50 | 回退 pack-first 后复测 | 0 / 10 |
| 16:54 | 预加载开 | 0 / 10 |
| 16:54 | 预加载关 | 0 / 10 |
| 16:55 | `import k7sfunc` 后直连 | 0 / 3 |
| 16:55 | 换 k7sfunc 同素材 | 0 / 3 |
| 16:55 | 再测 `scene_threshold=0.12` | 0 / 6 |

已排除：System32 预加载（在 dev/mpv 里是空操作）、k7sfunc 导入、素材、实参、两段式创建。
**用户实际路径不受影响**：k7sfunc 的 `MEMC_DLSSG_NV.vpy` 仍是就绪（16:50、16:56 两次验证），
日常播放正常；受影响的只有直连测试与 `resident=2` 的 mpv 侧验收。

k7f 入口与直连的差别**未定位**，后续若要查从这里入手（不要重试两段式）。

**落盘确认（16:56）**

- 部署 `dev/mpv/vs-plugins/vdlssg.dll` = `2C21CBD4…`（431104 B）。
- `./85-devmpv-ngx.sh 1 3` → `rc=0 ready=1 finished=1`，`[k7sfunc] 就绪 out=1920x816 @ 90 fps · ×3`。
- `test/vdlssg_resident.py` → `PASS`（16 帧 1.42 ms/帧，resident 判定与 host-mv 拒绝均符合预期），
  退出码 `-1073741819` 属 §6 记录的退出期 AV（本会话第三次复现，与引擎无关）。
**日志判别（17:01，未改代码、未重建 DLL）**：`dlssg_sm86.log` 全量 91 次 `log_session`
（`mpv.exe` 90 / `python.exe` 1）；16:40–17:01 只有 3 次（16:50:53、16:56:02、16:56:19），
而 16:38–16:56 那约 45 个直连进程**一条 `log_session` 都没有**（整份日志在 16:31/16:33/16:34/
16:50/16:56 之外没有任何行）。所以直连失败时代理虽然被 `LoadLibrary` 进了进程（我们自己的
`proxy version.dll loaded at …` 有打印），却**从未初始化会话、没写一行日志**——不是“patch 晚到”的
竞态，而是代理在那个进程里根本没起来；`0xbad0000b` 只是它没起来之后的必然结果。
**代理初始化触发点（17:03，已验证，假设未成立）**：ctypes 里 `LoadLibrary(pack\version.dll)` 后等 1 s，
`log_session` 91 → 91（加载不初始化）；再经 `GetProcAddress` 调它的 `GetFileVersionInfoSizeW`，
进程直接 AV（`rc=-1073741819`）且 `log_session` 仍 91；先预加载 System32 的 `version.dll` 再重复，
同样 AV、同样 91。所以“首个转发导出调用触发初始化”的说法不成立。更可能的因果是**反的**：
日志只在引擎真正跑起来的 mpv 进程里出现（16:50/16:56），失败进程没有日志是“特性没跑起来”的结果，
而不是“代理没起来”的原因——§15.1 那句“代理根本没起来”应按此更正。

## 16. 12-09 22:35 更正：初始化崩溃是 autoload，不是 NGX × mingw mpv

前面 §8.3、§9.3 把 interop/dev-mpv 的初始化 SIGSEGV 归因于“NGX × mingw mpv 组合”。把加载
方式当变量单独对照后，这个归因不成立：**同一个 mpv、同一份 DLL，只换加载方式，行为完全相反。**

### 16.1 对照（每组 3 次，1080p 或 matrix 480p 均有）

| 加载方式 | 结果 |
|---|---|
| `VAPOURSYNTH_EXTRA_PLUGIN_PATH`（autoload），dev/mpv | 3/3 崩，0 帧 |
| 同上，隔离目录只放 `vdlssg.dll`+`dlssg_kernels.cubin`+`dlss45/` | 3/3 崩（空指针写） |
| 同上，换 12-03 旧 `vdlssg.dll` | 3/3 崩 |
| `core.std.LoadPlugin(...)` 显式，dev/mpv | 5/6 通过（唯一一次是 §9.2 的退出 AV） |
| `core.std.LoadPlugin(...)` 显式，interop | 6/6 rc=0 播完 |

`resident` 不是变量：`resident=0/1/2` 在 autoload 下都崩，在显式加载下都能起。

### 16.2 崩溃签名：代理把 hook 打进了别的模块

`FG_TRACE_CRASH=1` 记录的栈顶落在**非 vdlssg 模块的只读段**，每次落在“当前进程里被当成渲染
入口的那个模块”：

- dev/mpv 全目录：`vvfg.dll+0x38d50`（写 `.rdata`）
- interop（§9.3 原记录）：`dlss45\version.dll+0xb8d50`（写 `.rdata`）
- 隔离目录（只有 vdlssg）：空指针调用（`_nvngx.dll+0x63300` 之后）

共同点：`_nvngx.dll` 加载成功之后、`NVSDK_NGX_D3D12_Init` 内部，sm86 代理在给“它以为的宿主”
打补丁，目标不可写或不存在。autoload 与 `LoadPlugin` 的差别只在 DLL 的加载方式/搜索路径上下文，
代理却因此解析到不同的目标模块——具体是哪个环节（模块枚举顺序、导出解析、还是 `version.dll`
的重定向）还没定位。

### 16.3 interop 的 DLSS-G 全驻留已跑通

显式加载 + 显式 `proxy_dir`，`build-interop/mpv.exe`、`--frames=20`：

```
[vapoursynth] GPU path enabled: 1920x816 8-bit, VO Vulkan device, planes exported by vsxexport
[vdlssg] resident frame 5 from 2/3 slot 1/1: 2.51 ms (gpu 2.51 cp 0.00 wall 6.54)
```

`GPUDownload`/`HW-downloading` 0 次，`cp 0.00`（无主机拷贝），每帧 1.26–2.7 ms。

`82-vdlssg-e2e.sh` 改完加载方式后的真实 1080p 结果（48 帧，h264，`--hwdec=auto-safe`）：
驻留帧 28 个、`GPU path enabled` 1 次、下载 0 次、`finished playback, success`。

### 16.4 落地改动

- `work/vk-interop/test/_vfg_load.py`（新）：按 `VDLSSG_PLUGIN_DIR` → 仓库 `dev/mpv/vs-plugins`
  → 脚本旁 `plugins/` 顺序显式 `LoadPlugin`；检测到 `VAPOURSYNTH_EXTRA_PLUGIN_PATH` 里含
  `vdlssg.dll` 时直接抛错并说明原因，避免又踩回 autoload。
- `test/vdlssg_gpu_e2e.vpy`、`test/vdl_e2e_2/3/3b/4.vpy` 改用它；`82/83/84` 三个脚本不再设置
  `VAPOURSYNTH_EXTRA_PLUGIN_PATH`，改传 `VDLSSG_PLUGIN_DIR`，并把插件 stderr 存成
  `*.plugin.log` 再统计（这些行不走 mpv 的 `--log-file`）。
- `83-vdl-bisect.sh` 的 stage2 崩是脚本自身的问题（纯 `GPUUpLoad` 输出没有 `vsxexport`，
  GPU 帧进不了 VO），补上 `vfg.load("vsxexport")` 后三段全 rc=0。

### 16.5 autoload 由插件自己拒绝（22:47）

根因（代理为什么选错打补丁目标）仍没定位，但“让 autoload 必崩”这条路先切断：`frame_gen.cpp`
的 `VapourSynthPluginInit2` 在注册前查 `VAPOURSYNTH_EXTRA_PLUGIN_PATH`，只要里面有本 DLL 所在
目录（大小写、`/` 与 `\`、结尾分隔符都归一化）就**不注册**，往 stderr 打一行说明并给出
`core.std.LoadPlugin(...)` 的正确用法；`VDLSSG_ALLOW_AUTOLOAD=1` 可强制放行。只对
`FG_PLUGIN_VDLSSG` / `FG_PLUGIN_VXESSFG` 生效（vvfg/driver 这些不挂 `version.dll` 代理的引擎
autoload 一直正常）。

实测（dev/mpv，`--frames=8`）：设 `EXTRA_PLUGIN_PATH=…\vs-plugins` 后 3/3 `rc=0`（不再是 139），
输出

```
[vdlssg] refused to register: this DLL sits in VAPOURSYNTH_EXTRA_PLUGIN_PATH
(E:\code\dlssg-vfi\dev\mpv\vs-plugins) and would be autoloaded. ... Load it explicitly instead,
e.g. core.std.LoadPlugin(r"…\vs-plugins\vdlssg.dll") (k7sfunc's VPY_LOAD_PLUGIN already does).
Set VDLSSG_ALLOW_AUTOLOAD=1 to try anyway.
```

显式加载不受影响：`82-vdlssg-e2e.sh` 24 帧 PASS（驻留帧 16、`GPU path enabled`、0 下载）；
`dev/mpv` 的 k7f 模板 12 帧 `rc=0`、无 refusal。

**代价**：把 `vdlssg.dll` 当普通 VS 插件（丢进标准 plugins 目录）用的脚本会在初始化时报错，
必须显式 `LoadPlugin`。产品与 k7sfunc 都是显式加载，不受影响。

- 退出段 AV（§9.2，17.5%、主线与 interop 同签名）与本次无关，仍按“环境竞态、记录不修”。
