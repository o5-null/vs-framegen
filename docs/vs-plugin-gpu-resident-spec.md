# 全驻留 VS 插件接入规范（v1，2026-12-09）

本文是「帧生成类 VapourSynth 插件」参与**全驻留链路**的接入契约，供本仓库
（vvfg / vdlssg / vxessfg / vsaji）以及后续新引擎照此实现与验收。

当前状态：`vvfg`、`vdlssg`（DLSS-G）、`vsaji` 三件均已实现 `resident` 并验收通过；
`vxessfg` 的驻留路径代码已随族化落地但**未部署、未实测**。证据与数字见
`docs/vs-gpu-resident-status-2026-12-09.md`、`vs-dlssg/docs/vdlssg-gpu-resident.md`、
`docs/vvfg-interop-e2e-2026-12-09.md`、`vsaji/docs/gpu-resident.md`。

---

## 0. 术语

| 词 | 含义 |
|---|---|
| 全驻留 | 解码 → VS 滤镜 → 渲染出口全程 GPU，像素不经过主机内存（D2H 次数 0） |
| 驻留帧 | 由 VS 核心管理的 GPU frame，平面内存由 Vulkan 分配并可导出 NT 句柄 |
| `vnode:all` | VS API 4.3 的节点类型修饰符：插件收/发**原样**帧，核心不得自动插入 `GPUUpLoad`/`GPUDownload` |
| 边界 | `GPUUpLoad`（进设备）/ `GPUDownload`（回主机）是显式步骤，只能由脚本或宿主调用 |
| stage | 插件内部的一次性 GPU 侧设施：会话、导入、时间线、内核 |

全驻留不是插件的开关，而是**插件 + 内核 + 宿主**三方的共同属性：插件支持 `vnode:all`，
内核 ≥ R82 且能导出平面/信号量，宿主把驻留帧直接交给渲染出口（本仓库用
`mpv-src` 的 `vf_vapoursynth_gpu` + `vsxexport`，见 `docs/vs-mpv-zerocopy-2026-12-08.md`）。

---

## 1. 前置条件

1. **API 4.3 及以上的头文件**（VapourSynth R82）：`VapourSynth4.h` 带 `ffGPUOutput`、
   `createVideoFilterEx2`、`newGPUVideoFrame`，并有 `VSVulkan4.h`。
2. **构建环境**：Vulkan SDK + CUDA toolkit（`nvcc` 产 `*_gpu.cubin`），cubin 与 DLL **同层**
   （插件按自身模块目录查找）。当前内核固定 `-arch=sm_86`，上 Ada/Blackwell 需另编。
3. **运行时**：驱动支持的 Vulkan 设备能导出内存句柄与时间线信号量
   （`exportHandleType != 0`、`semaphoreExportHandleType != 0`）。
4. **宿主**：主线 mpv 只有 `vf_vapoursynth`，会在出口自动 `GPUDownload`；要看全驻留必须用
   Vulkan 感知的宿主（本仓库 `build-interop/mpv.exe`）或直接在 VS 内消费驻留帧。
5. **构建开关**：驻留分支必须是可选编译（`FG_RESIDENT_BUILD` / `AJI_GPU_RESIDENT`），
   同一个 DLL 在没有 CUDA/4.3 头的构建里仍能出 CPU 版。

---

## 2. 注册契约（硬性）

### 2.1 类型必须是 `vnode:all`

GPU 构建的输入与返回都写 `clip:vnode:all;`：

- 输入写 `vnode`：核心会补一个 `GPUDownload`，插件永远拿不到设备帧，驻留失效；
- 返回写 `vnode`：核心把 GPU 节点当 CPU 节点处理，属于 fatal，进程直接死。

参考：`vs-dlssg/src/frame_gen.cpp:213-231`（族内共用）、`vsaji/src/plugin.cpp:1225`。

### 2.2 按核心版本选类型，旧核心显式回退

`vnode:all` 自 API 4.3（R82）才存在。旧核心不认识该修饰符，会**整条注册作废**并打印
`API MISUSE! ... unknown argument modifier 'all'`，用户看到的只是「函数不存在」。

因此 `VapourSynthPluginInit2()` 里必须先读 `vspapi->getAPIVersion()`：

```
coreApi >= VS_MAKE_VERSION(4,3)  → 注册 clip:vnode:all; 并带 resident 参数
否则                              → 注册 clip:vnode;（CPU 契约），不注册 resident
```

- 回退时**必须**在 stderr 打一次 warning（`static std::atomic<bool>` 防重复），内容要说明：
  核心版本、需要 R82/API 4.3、本进程驻留失效、怎么修（换核心）。
  文案不放在 `log=` 开关后面——此时用户还没有滤镜可开日志。
  参考：`vs-dlssg/src/frame_gen.cpp:232-246`、`vsaji/src/plugin.cpp:1206-1220`。
- `configPlugin` 申报的 API 必须取 `min(核心, 头)`，不要谎报 4.3。
- **禁止**在 CPU-only 构建里申报 `vnode:all`，也禁止 GPU 构建在旧核心上硬注册 `:all`。

### 2.3 参数只在可用时注册

`resident:int:opt` 只随 `vnode:all` 一起注册（vsaji 的 `residentArg` 做法），
避免旧核心拿到一个永远不会生效的参数。

---

## 3. 参数契约：`resident`

| 值 | 语义 | 不满足时 |
|---|---|---|
| 0（默认） | 跟随输入：输入在设备上就走设备，否则走 CPU | — |
| 1 | 只用 CPU 路径 | 输入是驻留帧 → 报错（GPU 帧没有可读的主机平面） |
| 2 | 必须走 GPU 路径 | 核心 < 4.3 / 输入非驻留 / 设备不能导出 / 格式不支持 → 报错 |

错误必须是**可执行的**：指名哪个条件不满足、给出修法。范例（`vs-dlssg/src/vfg_gpu.cpp:104-147`）：

- `"resident=2 needs VapourSynth API 4.3 (Vulkan GPU frames), and this core reports 4.2"`
- `"this clip's frames are GPU resident but not planar YUV, and RGBS only has a CPU path; put std.GPUDownload() after FrameGen, or convert before it"`
- `"resident=2 needs a Vulkan device that can export memory and timeline semaphores to CUDA"`

负路径禁止三种行为：静默回退、静默下载、崩溃。

**辅助输入同样受约束**：例如 DLSS-G 的 `mv` 剪辑，驻留时必须也在 GPU 上
（host `mv` 直接报错），不做隐式上传。

---

## 4. 帧处理契约

### 4.1 判定（建滤镜时一次）

- 输入是否驻留：`vsapi->getNodeResidency(node) == nrGPU`；
- 设备能否导出：从 `VSVulkan` 取设备信息，两个导出 handle 类型都非 0；
- 与配置是否冲突：桥自身的限制（HDR 传输、RGBS、超分、相机运动等）在这里判断，
  错误信息要点名**具体选项**，不能只说 "unsupported"。

`canUse()` 必须只做判定，不建资源；真正的 GPU 资源在 `createStage()` 里建，
失败时回落到 CPU 或按 `resident` 报错。

### 4.2 输入帧

- 用 `vk->getExportableFrameFilter(n, node, frameCtx, ...)` 取「本滤镜可以等待的帧」，
  再导出平面句柄。直接用 `getFrameFilter` 会拿到未就绪的帧。
- **跨 API 读之前必须等生产者**：导出平面句柄后，把 VS 的时间线值映射到自己的信号量/栅栏，
  等它到达再让 CUDA/D3D12 读；自己刚创建、自己会写的帧不等待。
- 平面导出必须按 `memoryId` 分平面处理（Y/U/V 各自句柄），不能假设连续。

### 4.3 输出帧

- 滤镜用 `createVideoFilterEx2(..., ffGPUOutput, ...)` 注册，帧函数里
  `vk->newGPUVideoFrame(&vi.format, w, h, ...)` 分配输出；
- 写完每个平面后 `vk->setGPUPlaneProducer(frame, plane, timeline, value)` 发布完成值，
  消费者的等待以该值为准；时间线值单调递增，一帧内各平面一致；
- 输出格式、尺寸必须与 `vi` 完全一致；10-bit / HDR 需要明确的转换层，不能靠隐式拷贝。

### 4.4 资源桥（两种已验证形态）

| 形态 | 说明 | 参考 |
|---|---|---|
| Vulkan 平面 NT 句柄 → CUDA 线性内存 | vvfg / vsaji：直接导入平面，内核就地读写，输出写进自己持有的 GPU 帧 | `vs-dlssg/src/vfg_gpu.cpp`、`vsaji/src/aji_gpu.cpp` |
| Vulkan → D3D12 共享 buffer → CUDA | vdlssg：会话自建 5 个共享 buffer（颜色 ×2 = R10G10B10A2、运动 ×2 = R16G16_FLOAT、输出 ×1）+ 可共享 fence，CUDA 导入后内核读写 | `vs-dlssg/src/dlssg_gpu.cpp` |

D3D12 导入的硬性取值：`flags = CUDA_EXTERNAL_MEMORY_DEDICATED`、`size = 真实分配字节数`
（用分配尺寸而不是逻辑尺寸；取错会得到 `CUDA_ERROR_INVALID_VALUE`）。

### 4.5 禁止项

- 对驻留帧调用 `getReadPtr` / 任何主机读接口；
- 依赖隐式同步（例如 `cuMemcpy2D` 走 null stream，与 non-blocking stream 无隐式顺序，
  D2H 前必须显式 wait）；
- 在帧函数里做主机阻塞等待（会拖垮整条时间线）；
- 把「提交耗时」当成「完成耗时」（见 §7 的 multi>2 计时疑点）。

---

## 5. 生命周期与释放

- `free` 回调里按逆序释放：等在飞的提交 → 清导入 → 释放时间线 → 释放 stage；
  释放顺序错会在退出期触发 AV（vdlssg 在解释器退出时才 `freeFilter` 的历史问题）。
- 插件对输入节点持有的引用必须自己 `freeNode`，否则宿主换滤镜/换片时断言 abort。
- 已知且**不由插件修复**的缺陷：NGX 系（vdlssg/vxessfg）在进程退出阶段
  `sm86_backend.dll+0x2b027` 处 AV，约 17.5%（7/40），崩点在插件清理完成之后。
  这是 NGX 拆除竞态，验收时单独统计，不混入功能结论。
- 不要在 `free` 里重新初始化引擎（`Shutdown1` 之后同进程再 `Init` 不再服务同一 snippet，
  两段式创建已否证）。

---

## 6. 加载方式（硬性）

**帧生成插件一律显式 `core.std.LoadPlugin(path)`，禁止 autoload。**

原因：挂 `version.dll` 代理的引擎（vdlssg/vxessfg 的 sm86 代理）被
`VAPOURSYNTH_EXTRA_PLUGIN_PATH` autoload 时，代理会把写操作打进「当前被当作渲染入口的模块」
只读段（dev/mpv 里是 `vvfg.dll+0x38d50`，interop 里是 `dlss45\version.dll+0xb8d50`），
必然 SIGSEGV；与 `resident`、与宿主构建无关，12-03 旧 DLL 同样崩。

落地做法：

- 插件自检：注册前扫 `VAPOURSYNTH_EXTRA_PLUGIN_PATH` 与自身目录（忽略引号/空格、
  `/`→`\`、尾分隔符、大小写）比对，命中则不注册，打印正确的 `LoadPlugin` 用法；
  `VDLSSG_ALLOW_AUTOLOAD=1` 放行。参考 `vs-dlssg/src/frame_gen.cpp` 的 `fgAutoloadBlocked()`。
  只对代理类引擎生效；普通 VS 插件不必拦。
- 宿主/脚本侧：把插件目录作为参数传入（`VDLSSG_PLUGIN_DIR`），并 `unset`
  `VAPOURSYNTH_EXTRA_PLUGIN_PATH`；检查 `hasattr(core, "vdlssg")` 不能证明加载成功，
  必须确认没有拒绝信息。
- 代价：把 DLL 直接丢进标准 `plugins` 目录的旧脚本会失效，需改成显式加载——这是有意的取舍。

---

## 7. 验收清单

一条驻留路径只有在**全部**有证据时才算完成：

| # | 项目 | 判据 | 方法 |
|---|---|---|---|
| 1 | 数值一致 | CPU 与 GPU 路径 `max |cpu-gpu|` ≤ 1；源帧应逐像素相等 | 双路径跑同一素材逐帧比较 |
| 2 | 零下载 | `GPUDownload` 计数 0、`cp 0.00` | 插件日志 / 宿主统计 |
| 3 | 真驻留 | 每帧节点 `gpu_resident == True`，日志出现 `GPU path enabled` | 属性检查 + 日志 |
| 4 | 真素材 | 1080p 与 4K、真实解码内容、有真实运动 | 播放或脚本解码灌帧 |
| 5 | 吞吐 | 记录引擎耗时与每帧总耗时，与 CPU 路径对照 | 插件计时（完成耗时，不是提交耗时） |
| 6 | 负路径 | `resident=1/2` 在不可满足时报出点名错误，不崩不静默 | 构造 host clip / 旧核心 / RGBS |
| 7 | 旧核心 | R74（API 4.2）加载后函数齐全、无 `API MISUSE`、有一次性 warning | `plugins_load*.py` |
| 8 | CPU 回归 | host clip 的 CPU 输出与改动前逐帧 sha256 相同 | 基线对比 |
| 9 | 多倍率 / seek | multi=2..6、seek 后帧数 = `in*multi`，槽位分配正确 | 帧数校验脚本 |
| 10 | 退出 | 记录 AV 良率，与功能结论分开 | 重复启停统计 |

已验数字（2026-12-09）：

- vvfg：interop mpv 60 帧 → 34 帧驻留、0 下载、引擎 4.29 ms（CPU 10.37 ms）；
  300 帧 0 下载、`imports live ≤ 4` 无增长。
- vdlssg：interop 1080p 48 帧 → 28 驻留帧、0 下载、`finished playback, success`；
  真实 1080p 源帧 `max=0`，插值帧 `max 8/255` 仅 10/24960 采样点；1080p 4.58 → 2.99 ms/帧。
- vsaji：Rife/Upscale/TemporalFix 三函数 `max|cpu-gpu| = 0`，CPU 路径 sha 全等。

待补：`vxessfg` 驻留（未部署）；multi>2 时计时出现 `0.02–0.05 ms` 的提交级读数，
内容正确性尚未用真实运动素材验证——新引擎验收时按第 4、5 项补齐。

---

## 8. 参考实现映射

| 引擎 | 注册 | 判定 | 桥 | 注 |
|---|---|---|---|---|
| vvfg | `vs-dlssg/src/frame_gen.cpp`（FG_NS=vfg） | `vfg_gpu.cpp:82` | Vulkan 平面 → CUDA 线性内存 | 已部署 `dev/mpv/vs-plugins` |
| vdlssg | 同上（FG_NS=dlssg） | `dlssg_gpu.cpp` `canUse` | D3D12 共享 buffer + fence | 需显式加载；退出 AV 已知 |
| vxessfg | 同上（FG_NS=vxessfg） | 同构 | 走 `version.dll` 代理 | 驻留未实测 |
| vsaji | `vsaji/src/plugin.cpp:1206` | `aji_vs_gpu.cpp` `decide` | Vulkan 平面 → CUDA（按 memoryId） | 需 `aji_gpu.cubin` 同层 |

---

## 9. 反例清单（都真实踩过）

1. **autoload 代理引擎** → 代理改写只读段，加载即崩（见 §6）。
2. **返回帧用 `vnode`** → 核心把 GPU 节点当 CPU 节点，fatal。
3. **D3D12 导入取值**：漏 `CUDA_EXTERNAL_MEMORY_DEDICATED` 或用逻辑尺寸 → `INVALID_VALUE`。
4. **拿提交时间当耗时** → multi>2 出现 `0.05 ms` 的假数据（§7 待补项）。
5. **`static` 局部变量的警告文案**：返回栈上 `std::string` 的指针 → 消息里路径乱码/崩溃。
6. **硬链接克隆后 `Copy-Item -Force`** → 写穿源文件（部署核对 SHA 时注意）。
7. **包作者核对 SHA 时只看大小** → 生成包与源码不一致（`vdlssg.dll` 曾出现 516KB 包对 432KB 源）。
8. **未等生产者就读导出平面** → 读到上一帧内容，表现为偶发花屏而非崩溃。

---

## 10. 变更流程

改驻留路径后至少跑：

```bash
cd work/vk-interop
# 单元级（R82；interop 宿主目录按 env.sh）
python test/vdlssg_resident.py --frames 4      # vvfg 对应 vvfg_resident.py，vsaji 用 scripts/test-resident.py
# 端到端（interop 宿主，显式加载）
bash 82-vdlssg-e2e.sh
# 旧核心回退（R74 / API 4.2）
python test/plugins_load.py
```

以上任一失败都不得部署；部署前备份目标 DLL（`.bak-<时间戳>`），部署后核对 SHA256。
