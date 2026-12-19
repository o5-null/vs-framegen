# vk-interop 工作区规则（AGENTS.md）

本目录是「mpv 通过 Vulkan / D3D11 / D3D12 互操作直接吃下 VapourSynth GPU 帧」的实验工作区。
所有源码、构建目录、文档都在仓库根的 `vk-interop/`（2026-12-09 从 `work/vk-interop/` 迁来；
`vk-interop/` 已 gitignore，不入库）。本地测试包：`vk-interop/dev/mpv-playkit-resident/`，
归档与 sha256：`vk-interop/dist/`。

## 路径速查（与根 `..\AGENT.md`「两份本地播放器」一致）

| 概念 | 路径 |
|---|---|
| 本工作区（互操作 mpv 源码 `mpv-src/` 用，注意与根 `..\mpv-src` 不是同一棵源码树） | `E:\code\dlssg-vfi\vk-interop\` |
| **GPU 驻留 / VK 互操作测试包**（interop mpv + R82 驻留补丁 + FFmpeg PR #24316） | `E:\code\dlssg-vfi\vk-interop\dev\mpv-playkit-resident\` |
| GPU 驻留 vpy 模板（只保留两个，默认 `Resident=2`） | `...\portable_config\vs\MEMC_DLSSG_NV.vpy`、`MEMC_VFG_NV.vpy` |
| 一键构建（同步进上面的包） | `vk-interop\build.ps1 [-Target list|all|engines|mpv|vsxexport|ffmpeg|vs]` |
| 插件源码（vsxexport） | `vk-interop\vs-plugin\vsxexport.c`、`vsx_ring.h` |
| interop mpv 滤镜源码 | `vk-interop\mpv-src\video\filter\vf_vapoursynth*.c`、`vf_vsgpu*.c` |
| 引擎源码（不在本目录） | `..\vs-fg\src\`（`build.bat`）；产物同步进 `dev\mpv-playkit-resident\vs-plugins\` |
| 对比：playkit-pre 主线 CPU 驻留包（**不是这里的**） | `..\dev\mpv\`（`vsdlssg` 档位，`Resident=0`；由 `mpv-playkit-build.bat d vsdlssg --no-archive` + `dev\sync.cmd` 更新） |

不要把这里的 `dev\mpv-playkit-resident` 与 `..\dev\mpv` 混用：前者是实验性 GPU 驻留（`Resident=2` 默认），
后者是 playkit-pre 主线 CPU 驻留（`Resident=0`）。报告结果须写明宿主、`Resident` 值、脚本名。


## 0. 编程前必须查阅规范（硬性要求）

**动手写或改任何代码之前，先按下表找到对应规范并核对；不要凭记忆写 Vulkan/CUDA 的结构体字段、
枚举值、扩展名和函数签名。** 规范全文在本目录 `docs/`：

| 改动对象 | 规范文件 | 必查点 |
|---|---|---|
| `mpv-src/video/filter/*.c` | `docs/style/mpv-code-formatting.md` | C11/K&R、4 空格无 tab、80/100 列、花括号规则 |
| `ffmpeg-src/**` | `docs/style/ffmpeg-coding-rules.md` | `indent -i4 -kr -nut`、不动无关格式、公共 API 兼容 |
| Vulkan API / 结构体 / 扩展 | `docs/vkspec.txt`（1.4.370 全文） | `grep -n -C2 '<符号>'`，以规范为准；特性需显式启用 |
| Vulkan 文档与注释写法 | `docs/style/vulkan-docs/{styleguide,writing,naming,markup}.adoc` | 术语大小写、命名、`monospace` 代码格式 |
| CUDA Driver / Runtime API | `docs/cuda-driver-api.txt`、`docs/cuda-runtime-api.txt` | interop 章节 = **External Resource Interoperability** |
| CUDA / C++ 代码格式（vs-fg） | `docs/style/nvidia-cuda/.clang-format` | 4 空格、120 列、指针右对齐、include 分组 |
| C++ 语言级写法 | `docs/style/cpp-core-guidelines.html` | 仅语言层参考，冲突时以项目现状为准 |

检索短例（规范不要整份读）：

```bash
cd vk-interop/docs
grep -n -C3 'cuImportExternalMemory'            cuda-driver-api.txt
grep -n -C3 'CUDA_EXTERNAL_MEMORY_MIPMAPPED_ARRAY_DESC' cuda-driver-api.txt
grep -n 'VkExternalMemoryImageCreateInfo'       vkspec.txt | head
```

PDF 转出的 txt 会把长标识符换行拆断（`cuExternalMemoryGetMapped-` + `Buffer`），
grep 不到时改查 `docs/cuda-extres-interop.html`、`docs/vkspec.html`。
规范/指南清单见 `docs/README.md`，写法规范索引见 `docs/style/00-README.md`。

## 1. 分支与构建

| 目录 | 分支 | 说明 |
|---|---|---|
| `mpv-src/` | `interop` | mpv 0.41.0-912-g229947492 + PR #18300/#18301 的 6 个提交（`e823f837b`、`7b8915bc1`、`ce87c2ffa`、`390ebe2ea`、`72d912de0`、`4d171211a`） |
| `ffmpeg-src/` | `pr24316` | FFmpeg PR #24316 分支（Vulkan/CUDA/D3D11 互操作支持），tip `022320ebd3` |
| `prefix/` | — | 自建 FFmpeg 安装前缀，mpv 用 `--pkg-config-path=prefix/lib/pkgconfig` |

构建目录（**互不共享**，避免 Windows 上 exe 被占用导致 `cc: error: unable to remove file`）：

| 目录 | 使用者 | 重建 |
|---|---|---|
| `mpv-src/build-interop` | 子代理 / 旧二进制 | `03-mpv.sh` |
| `mpv-src/build-main` | 主代理 | `37-mpv-main-build.sh` |

改了 `mpv-src` 代码后只重建自己那一份；需要对比时用不同 `build-*`，不要覆盖别人正在跑的 exe。

**一键构建**：`build.ps1`（根目录）封装了上表与 vsxexport / 引擎 / FFmpeg / VS 核心的重建，
并把产物自动同步进 `dev/mpv-playkit-resident`；用法见 `agent.md`。
`-Target mpv|vsxexport|engines|ffmpeg|vs|all|list`，`-DryRun` 只打印命令，`-NoSync` 只编译。

## 2. 脚本编号约定

| 段 | 用途 |
|---|---|
| `01-prep` / `02-ffmpeg` / `03-mpv` | 从零构建（MSYS2 CLANG64、clang 23、meson、ninja） |
| `09`–`13` | VapourSynth 早期探针 |
| `18`–`29` | 格式矩阵、硬件解码矩阵、截图/帧比对 |
| `36`–`42` | Vulkan↔CUDA 原型、mpv 滤镜探针与回归截图 |
| `50`–`55` | 文档下载与 PDF→txt |
| `56`–`59` | 写法规范采集与 texi→md |
| `63`–`67` | CUDA 零拷贝：回归脚本、严格模式单帧截图对比（1080p / 4K） |

实验结果放 `results/`，矩阵素材放 `matrix/`，探针源码放 `test/`。新增脚本按段续号，头部注释写清用途。

## 3. 硬性技术约束（实测得出，勿走回头路）

**改 slot / 时间线信号量 / 帧池相关代码前，先读 `docs/GPU-SLOT-PIPELINE.md` §3 的 I1–I9 不变量**（那是本轮静态审查沉淀的设计契约）。

1. **导出的 VkImage 用 `OPTIMAL`**（2026-12-08 修正）：CUDA 导入走
   `cuExternalMemoryGetMappedMipmappedArray` + `CUDA_ARRAY3D_DESCRIPTOR`（CUarray），
   `OPTIMAL` 才能成功映射；改成 `LINEAR` 反而返回 `rc=1 invalid argument`。
   早期"必须 LINEAR"的结论来自把图像内存当线性指针直接 `cuMemcpy`，那条路已废弃。
   单平面 1920×816 实测：`OPTIMAL` mem 1720320、读回 MATCH；`LINEAR` mem 1566720、map rc=1。
2. **导出内存必须独占**：`VkMemoryDedicatedAllocateInfo` + `VkExportMemoryAllocateInfo`
   （`OPAQUE_WIN32`），否则 CUDA map 失败。
3. **跨 API 时间线信号量**：CUDA 侧句柄类型只认
   `CU_EXTERNAL_SEMAPHORE_HANDLE_TYPE_TIMELINE_SEMAPHORE_WIN32`（=10），`OPAQUE_WIN32` → `CUDA_ERROR_INVALID_VALUE`；
   CUDA 13 的 signal 参数用 `params.fence.value`，信号量数组单独传。
4. **CUDA context**：必须用 `cuDevicePrimaryCtxRetain` + `cuCtxSetCurrent`（或 `cuCtxCreate` 后 set）并保持单一线程内一致；
   在错误 context 上 `cuMemAlloc`/`cuMemcpy2D` 会返回 `201 CUDA_ERROR_INVALID_CONTEXT`。
5. **`AVVkFrame` 契约**：`sem[]`/`sem_value[]`/`layout[]`/`access[]` 必须逐帧维护；
   图像被 VO 使用期间不得重写 —— 先 `vkWaitSemaphores(sem_value + 1)`。
6. **ffmpeg Vulkan 帧池**：默认 NV12 建成单张 multiplane 图；CUDA 互操作需要
   `AV_VK_FRAME_FLAG_DISABLE_MULTIPLANE`（`hwcontext_vulkan.h:163`）。
7. **环形缓冲必须有界**：等待循环用固定常量上限，禁止用自增计数器当边界（曾导致越界读）。
8. **命令缓冲**：所有校验必须在 `vkBeginCommandBuffer` 之前；任何中途 `return` 都要 `vkEndCommandBuffer`。
9. **复用暂存缓冲前先等上一提交完成**（时间线信号量），否则 CPU memcpy 与 GPU 拷贝竞争。
10. **退出顺序**：mpv 先销毁 VO，滤镜 `destroy` 时不要 `vkDestroy*`/`av_buffer_unref` 可能仍在用的对象；
    原型阶段宁可泄漏，正式版用 `vkDeviceWaitIdle` 后再释放。
11. **CUDA 互操作调用必须在 current context 下**：`cuImportExternalSemaphore` /
    `cuImportExternalMemory` / `cuExternalMemoryGetMappedMipmappedArray` 前先 `cuCtxPushCurrent`
    （ffnvcodec 的函数表里只有 Push/Pop，没有 `cuCtxSetCurrent`），否则 import 静默失败。
12. **`CUmipmappedArray` 必须活到 CUarray 用完**：`cuMipmappedArrayGetLevel` 取出的 `CUarray`
    由它派生，销毁 mma 后 `cuMemcpy2DAsync` 会段错误。生命周期与 slot 一致。
13. **输出给 VO 的 Vulkan 帧必须带 `AVHWFramesContext`**：`mp_image_from_av_frame` 没有
    `hw_frames_ctx` 时 `hwdec_vulkan` mapper 不认帧，表现为 filter 等 slot 回收超时、VO 不消费；
    帧上下文可 `initial_pool_size=0` 仅作元数据（实际图像自管）。
14. **ffmpeg 头文件顺序**：`<libavutil/hwcontext_cuda.h>` 里有 `#ifndef CUDA_VERSION #include <cuda.h>`，
    本机没有系统 `cuda.h`；先 `#include <ffnvcodec/dynlink_cuda.h>`（定义 `CUDA_VERSION`）再包含它。
    `#include <ffnvcodec/dynlink_loader.h>` 需要先定义 `FFNV_LOG_FUNC`/`FFNV_DEBUG_LOG_FUNC`
    （用 `mp_msg`，级别用 `MSGL_V`/`MSGL_DEBUG`，mpv 没有 `MSGL_DBG2`）。
15. **滤镜里引用未声明的结构体做原型会踩 C 作用域**：参数列表里首次出现的 struct 标签是
    "函数原型作用域"，与后面的文件作用域定义冲突；前向声明要放在结构体定义之后。
16. **判零要用 -1 不能用 0**：`AV_PIX_FMT_YUV420P == 0`，`imgfmt2pixfmt` 失败判断见
    `vf_vsgpu.c` 的 `swfmt_from_imgfmt()`。
17. **slot 等待分两遍**：先找从未用过的 slot 直接返回，再进入等待。VO 首次初始化 swapchain
    可能要 2 s 以上，单遍顺序等待会让第一帧就白等。
18. **GPU 输出帧必须带输入帧的色彩元数据**（2026-12-10）：`vsxexport` 只搬平面，色彩全靠
    `vf_vapoursynth_gpu.c` 的 `setup_image()`；那里写死的 BT.709/SDR 是占位，必须由
    `vf_vapoursynth.c` 的 `vs_frame_done()` 用当帧输入参数覆盖（color / repr / chroma_location /
    light / `*_orig`）。否则 HDR 源被当 SDR 渲染，`target-colorspace-hint=auto` 也永远走不到 HDR 直通。
19. **DV 帧要把 dovi 元数据一起搬**（同上）：`repr.sys = PL_COLOR_SYSTEM_DOLBYVISION`（ICtCp）
    而 `repr.dovi == NULL` 时 libplacebo 会崩（0xC0000005）。做法是滤镜里 `av_buffer_ref`
    持一份 `mpi->dovi`，输出帧挂 `gimg->dovi` 并把 `params.repr.dovi` 指到它的 `data`；
    `repr.dovi` 是指针，不能像其它字段那样直接按值复制。

## 4. 验证纪律

- **验证 GPU 帧路径不能用编码模式**：`--o=xxx.mkv` 没有 VO，滤镜根本不运行。
- 确定性取帧：`--start=1.0 --pause` + `test/shot_pause.lua`（`playback-restart` 后 0.2 s 截图再 0.2 s 退出），
  然后 plain 与滤镜版 PNG 逐字节比对（`66-zc-shot.sh`、`67-zc-shot4k.sh`）。
- **证明"没有走回退路径"要用严格模式**：`vsgpu=zero-copy=2` 让上传失败直接终止播放；
  只校验 MD5 不够，回退到 CPU 下载同样会 MATCH。暂停时 VO 不消费帧，会出现 slot 超时，
  这是正常现象，不代表零拷贝没生效。
- 计时看 "CUDA x ms/帧"，不要看壁钟："滤镜 y ms/帧" 在 `--untimed` 下仍被 VO 消费速度限制
  （约 6–7 ms/帧），CUDA 提交侧实际 0.07–0.12 ms/帧。
- 读回比对也要 Verif：Vulkan 侧 `vkCmdCopyImageToBuffer` + host map 后逐像素比较，不要只看"没崩"。
- 日志写文件（`--log-file=results/xxx.log`），本会话 shell 直传的 stdout 常被吞掉，靠产物判断结果。

## 5. 运行安全

- **测试 mpv 一律不抢焦点，且不要有可见窗口**。实测三种组合（mpv 0.41.0-912，RTX 3080）：
  | 组合 | 结果 |
  |---|---|
  | `--window-minimized=yes` + `--gpu-api=vulkan` | **失败**：`Could not initialize video chain.`，截图与 VO 都起不来 |
  | `--window-minimized=yes` + `--gpu-api=opengl --gpu-context=win` | 可用，但换了后端，不能用于 Vulkan 路径测试 |
  | `--geometry=4000:3000 --no-border --focus-on=never` + Vulkan | **可用**，窗口在屏幕外、不抢焦点，截图正常 |
- 因此约定：
  - 纯解码/计时、不需要 VO → `--vo=null`（完全无窗口）；
  - 需要 VO 渲染或截图（Vulkan 路径）→ `--focus-on=never --geometry=4000:3000 --no-border`；
  - 不要对 Vulkan 测试加 `--window-minimized=yes`；确实需要最小化且不关心后端时才用（配 opengl）。
- 这条对主代理和所有子代理都生效：测试期间反复抢焦点会打断用户操作。
- **绝不准全局终止 mpv**：用户随时可能正在用 mpv 播放。排查/调试时只为本次测试启动的 mpv 记录 PID，收尾只按该 PID（或该测试启动的进程树）结束，禁止 `taskkill /im mpv.exe`、`Stop-Process -Name mpv`、`killall mpv` 这类全局操作（2026-12-16 用户明确要求）。


## 6. 相关文档

- `GPU-FRAME-PATH-PLAN.md` — 帧路径架构方案
- `docs/GPU-SLOT-PIPELINE.md` — 槽与流水线设计：三条时间线的语义、I1–I9 不变量、
  已知缺陷映射表、验证清单。**改 `vf_vsgpu.c` / `vf_vapoursynth_gpu.c` / `vf_vsgpu_cuda.c`
  前必读。**
- `docs/README.md` — 规范与指南清单（Vulkan 1.4.370 / CUDA 13.5，本机 headers 1.4.363 / Toolkit 13.2）
- `docs/style/00-README.md` — 写法规范索引
- `../docs/vk-cuda-docs-2026-12-08.md` — 仓库内文档说明（可入库部分）
- `../docs/vk-interop-mpv-playkit-resident-2026-12-09.md` — 全驻留测试包（dev/ 与 dist/）的来源、
  哈希与验证状态

## VS -> mpv GPU 零拷贝（vf_vapoursynth_gpu）

- 约定：`.vpy` 不变；是否走 GPU 由脚本自己决定（输出节点驻留 GPU，例如 `core.std.GPUUpload`）。
- mpv 侧：`video/filter/vf_vapoursynth.c` 用 `getOutputNodeEx(..., sgfAllowGPUResident)` 取节点，
  `video/filter/vf_vapoursynth_gpu.c` 消费 `vsxexport` 导出的平面（共享内存 + 时间线信号量），
  拷进 AVVkFrame 后返回 `IMGFMT_VULKAN` 帧；GPU 帧没有 `_MP_IMAGE` 属性，不要读属性表。
- VS 侧：`vs-plugin/vsxexport.c` 的 Export 滤镜把每帧平面压进环形队列；NT 句柄每帧
  `DuplicateHandle` 重新给，消费者 import 后负责 `CloseHandle`（句柄不能跨帧复用）。
- 构建/验证：`bash 70-build-vsxexport.sh`、`bash 74-mpv-gpu.sh`（320x240 冒烟）、
  `bash 77-mpv-gpu-real.sh`（真实视频，`CLIP=`/`HW=` 可切换）、`bash 78-real-video-bench.sh`（吞吐对比）。
- 依赖前提：mpv 必须能找到 R82 的 `VSScript.dll`（同目录或 `%APPDATA%/vapoursynth/vapoursynth.toml`），
  且 `VAPOURSYNTH_EXTRA_PLUGIN_PATH` 指向 `vs-plugin`（`vsxexport.dll`）。
- **原则：上传/回读耗时要用流水线隐藏，不要每帧同步等**。做法是预分配环 + 双缓冲 +
  时间线信号量，把 `vkCmdCopyImageToBuffer`/`cuMemcpy2D` 与计算重叠；实测单帧上传 0.6–1.6 ms
  在 30–60 fps 下必须靠重叠吃掉，否则直接反映到帧时间。
- **resident 包的 vpy 自己插 GPU 链（硬性）**：`dev/mpv-playkit-resident/portable_config/vs/` 的两个模板
  在链头显式 `vs.core.std.GPU` + `Upload(video_in)`、`Resident=1` 时链尾 `std.GPUDownload`，
  再把 `resident=` 与 `stack=True` 交给 `k7f.FRAMEGEN_VPY`（模块只传插件参数、不再插 head/tail）。
  上传函数名是 `GPU` + `Upload`（小写 l）；写成 `GPUUpLoad` 会让 `hasattr` 静默为假、输出悄悄退回 CPU。
  另：`mpv.exe`（GUI 子系统）里 `sys.stdout.flush()` 会抛 `OSError(22)`，k7sfunc 的 `_warn()`
  已改成经 `_console_stream()` 并吞掉该异常（已提交 k7sfunc `2980ca1`，写法见 wiki 的 `4_FrameGen_GPU驻留`）。
- **旧核心兼容（硬性）**：声明 `vnode:all`/`vnode:gpu` 的插件在 API < 4.3 的核心上会注册失败，
  表现为 `API MISUSE! ... unknown argument modifier 'all'` 且命名空间为空。必须先用
  `getAPIVersion()` 判断：老核心退回普通 `clip:vnode;` 注册，并在控制台打一次性 warning
  （当前 core 版本/API、需要 R82/API 4.3、GPU 驻留禁用、已退回 CPU 路径），禁止静默或只留 API MISUSE。
- **帧生成插件必须显式加载（硬性）**：把 `vdlssg.dll` 放进 `VAPOURSYNTH_EXTRA_PLUGIN_PATH`
  走 autoload，会让 sm86 代理把 hook 打进错误的模块，进程在 `NVSDK_NGX_D3D12_Init` 里直接 AV
  （旧 `dev/mpv` 与 interop 都复现，12-03 旧 DLL 同样；`resident` 无关）。所有测试 vpy 用
  `test/_vfg_load.py`（`vfg.load("vdlssg")` / `vfg.engine()`）或 `core.std.LoadPlugin` 显式加载，
  插件目录用 `VDLSSG_PLUGIN_DIR` 传；该 helper 检测到 autoload 环境变量会直接报错。
  证据见 `vs-fg/docs/vdlssg-gpu-resident.md` §16。
- 插件侧已自带拦截：`vdlssg.dll`/`vxessfg.dll`（挂 `version.dll` 代理的两个引擎）在
  `VapourSynthPluginInit2` 里比对 `VAPOURSYNTH_EXTRA_PLUGIN_PATH`，命中就不注册并打印显式
  `LoadPlugin` 的用法；要临时绕过设 `VDLSSG_ALLOW_AUTOLOAD=1`。
