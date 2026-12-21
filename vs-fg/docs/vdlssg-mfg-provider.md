# vdlssg MFG-Unlocker style provider（`provider=mfg`）

`vdlssg` 的第二个 NGX provider：不走 `dlssg_for_sm86` 的 `version.dll` 代理 + `dlssg_sm86`
后端，而是直接加载一份 NVIDIA 签名的 `nvngx_dlssg.dll`（310.x），在内存里声明 Ampere 架构、
把它的 26 个 sm_89 PTX 程序替换成 sm_86 版本，然后经驱动 NGX runtime（`_nvngx.dll`）的导出
调用它。实现在 `src/engines/ngx/ngx_provider_mfg.cpp`、`ngx_provider_mfg_scan.cpp` 和
`src/engines/ngx/mfg/`。

## 调用链

1. **发现 / 检查**（`ngx_provider_mfg_scan.cpp`）：在 `proxy_dir\mfg\*.dll`（或 proxy_dir 下
   MFG-Unlocker 风格布局）里挑 PE 身份、版本 310.x、Authenticode 为 NVIDIA 的 provider。
2. **加载 provider 与驱动 runtime**：`LoadLibraryW(provider)` 后由 `mfgLoadDriverRuntime`
   把 DriverStore 的 `_nvngx.dll` 以 `%TEMP%\nvngx_mfg\nvngx.dll` 别名加载（模块钉住整个
   进程生命周期）。
3. **Ampere 准备**：`ampere_gpu::ObserveD3D12Device`（要求 RTX 20/30 / SM86）、
   `ampere_provider_arch::Declare`（改 `NVSDK_NGX_GetGPUArchitecture` 与
   `GetFeatureRequirements` 记录）、`ampere_gpu::PatchProvider` + `BindProvider`（26 个 PTX
   slot 重定向并发布）。
4. **IAT 重定向**：provider 的 `Init_Ext` 会通过 `RtlPcToFileHeader` / `GetModuleHandleExA/W`
   检查调用方模块名是否以 `nvngx` 开头（"Error: Not called from NGX runtime"）。这里把 provider
   IAT 的三个槽换成 `RuntimeCallerHeader` / `RuntimeHandleExA/W`，只在 thread-local
   `gActiveRuntime` 非空的调用作用域内把 FROM_ADDRESS 查询改写为 runtime 模块。
5. **Init**：调用 runtime 的 `NVSDK_NGX_D3D12_Init_Ext`，由 runtime 去加载并调用 provider 的
   `Init_Ext`（provider 侧第 5 参是 runtime 自己的 `NVSDK_NGX_Parameter`，与我们无关）。
6. **CreateFeature / EvaluateFeature**：走 runtime 导出的同名函数。`CreateFeature` 的参数字段
   （CreationNodeMask、VisibilityNodeMask、Width、Height、BackbufferFormat、InternalWidth、
   InternalHeight、DynamicResolution）写入 runtime 分配的 parameter 对象；能力参数来自
   runtime 的 `GetCapabilityParameters`；feature 的 eval 参数表由 host 自己持有
   （`mfg/host_ngx_parameter.h`），provider 从这张表读回资源与选项。

## 关键坑：Init_Ext 第 5 参必须带 PathListInfo

`NVSDK_NGX_D3D12_Init_Ext` 在 SDK 头里把第 5 参命名为 `InParameters`，但 runtime 实际按
`NVSDK_NGX_FeatureCommonInfo` 读取它（与 `nvsdk_ngx_defs.h` 的布局一致，0x28 字节）。

- 传 `nullptr` 或 `PathListInfo.Length == 0` 时，runtime 只在 app 目录和模型缓存里找
  `nvngx_dlssg.dll`，找不到就回退加载 DriverStore 自带的未修补 provider；
- 此时我们加载并打过补丁的 `proxy\mfg\nvngx_dlssg.dll` 从未被 Init，provider 的 manager 表
  里没有设备记录，后续 `CreateFeature` 查表失败，返回 `0xBAD0000B`
  （`UnableToInitializeFeature`；provider 内部是 `0xBAD00007`）。

因此 `activate()` 构造 `NVSDK_NGX_FeatureCommonInfo`：

- `PathListInfo.Path` = `[<provider 所在目录>, <proxy_dir>]`；
- `InternalData` 指向一个静态空宽字符串 `L""`（与 stock shim 一致；runtime 只读它的首字符
  作为日志开关）。

## 验证

R82 核（`C:\msys64\clang64\bin\python.exe`），`sintel_trailer_1080p.mp4` 第 90 帧起 8 帧、
`multi=2`、`provider=mfg`、`proxy_dir=<带 mfg\nvngx_dlssg.dll 的目录>`：

- 日志出现 `driver runtime ... loaded and redirected`、
  `activated ... (version 310.9.16, ..., multiFrameCountMax=1)`、
  `NGX: feature created (provider=mfg)`，进程退出码 0；
- 16 帧输出与 `provider=sm86` 逐帧数值完全一致（160×90 RGB24 采样：帧均值 67.27 → 70.91，
  相邻帧 MAD 0.78–0.97，仅最后一帧与前一帧相同）。

## 6× 解锁（多帧生成上限）

runtime 报告 Ampere 的 `DLSSG.MultiFrameCountMax` 只有 1（仅 2×），原因有两处：

1. provider 设备门（`ampere_backend.cpp FindDeviceGatePlan` 的 modern 形态）：
   `test dl,dl; jz count==1; mov esi,5`（provider 310.9.16 文件偏移 0x61ab2），
   非 Ada 设备走 count==1 分支。`mfg/ampere_device_gate.cpp` 把 `0f 84` 改写为
   `eb 04`（jmp +4 跳过旧位移），保留 count≤5 的受检路径；
2. 能力引导（`PublishStartupCapabilities`）：在 runtime 返回的 capability 参数对象上
   `Set("DLSSG.MultiFrameCountMax", 5)` 与 `Set("FrameGeneration.Available", 1)`，
   再 `Get` 回读。

门补丁失败（provider 版本模式不匹配）时只记日志并保持原生上限，不影响 2×。

验证（R82 核，`sintel_trailer_1080p.mp4` 第 90 帧起 3 帧，`multi=6`、`provider=mfg`）：
日志出现 `device count gate: extended to generated count 5`、`activated ... multiFrameCountMax=5`，
36 帧全流程无错（每对源帧 5 个生成帧 slot=1..5/5）；相邻帧 MAD 0.14–0.48（2× 时为 0.78–0.90，
步长为 1/6 与 1/2 之比），最后输出帧与前一帧相同（与 2× 的收尾约定一致）。

## 流水线 look-ahead（两通道）与 host unpack 优化

共用 `fg::HostScheduler`（`common/cpu_schedule.*`）在两通道上统一驱动预取：

- 同对预取：`hostSubmit` 前对下一个 in-between（`mfIndex < mfCount`）先 `hostPreparePair` 到另一槽；
- 跨对 look-ahead：同对预取完成（`mfIndex == mfCount`）且引擎实现 `hostCanPrefetchNextPair` 时，
  调度器用 `nextSlot_`（下一对的 `firstSlot`）调用 `hostPrefetchNextPair` 预提交下一对。`fg_filter.cpp`
  在 `slot=mult-1` 多取 `srcA+2` 帧与光流（`profiles.h` 的 `FG_SESSION_LOOKAHEAD=1`），经
  `NgxSession::setNextPairHint` 交给会话。
- D3D12 通道的 `hostPrefetchNextPair` 把下一对的 cur/光流上传（`uploadColor`/`uploadMotion`），
  在一个 command list 里记录下一对的 reset pass（prev = 本对 cur，affine 用本对 `affineCur`）与
  第一个 in-between（`copyColor=true`，`copyMotion=nextHint.hasMv`），提交到 prefetch 槽；该槽的
  in-between 在下一对首个 `hostWait` 时正常读回（结果有效，不是丢弃），随后的 in-between 走
  `firstOfPair=false` 路径。`lookaheadSeeded`/`lookaheadPairIndex` 跟踪状态；look-ahead 失效
  （seek、乱序、尾对、`mfCount`/格式变化、SR 模式、`VDLSSG_ASYNC=0`、`nextHint.hasMv` 与当前流
  不一致）时回落普通 `hostPreparePair`。
- 关闭开关：`VDLSSG_LOOKAHEAD=0` 对两通道关闭跨对 look-ahead；`VDLSSG_VK_NOSPEC` 等价（保留旧名）。
- host unpack 优化（`common/yuv.h`）：新增共享解包 helper
  `unpackRgbaHalf8` / `unpackRgba16fRowRgb` / `unpackRgba16fToYuvRows` 与 `halfFromLinearLut`
  （PQ/HLG 的 65536 项 half→curve 表，位精确保），Vulkan 通道（`ngx_vk_runner.h::unpackColor`）
  与 D3D12 通道（`ngx_color_io.cpp::ReadbackColorImpl`）共用；YUV 4:2:0 用 AVX2 8px/步 + 2×2
  色度块平均，HDR 走查表不再逐样本 `fromLinear`。
- host upload 优化（HDR 曲线向量化）：`common/transfer.h` 新增 `fg::simd::toLinear8`（PQ 用双精度
  4 路 log2/exp2 多项式，HLG 用双精度 exp2 后按标量 float 语义混合；对 1258 万样本与标量
  `toLinear` 比对，PQ 3 处、HLG 127 处差 1–2 ulp，均在 half 转换下不可见）；`common/yuv.h` 新增
  `yuvRowToRgbHdr420Avx2`（4:2:0 8/10-bit PQ/HLG 行：色度双线性 + 矩阵 + 曲线，按标量运算顺序，
  支持 left/center 色度位置，AVX2 8px/步）；`common/color_pack.h` 新增 `packRgba16f8<Truncate>`
  （8px 打包，`Truncate=true` 对应 Vulkan 通道软件 `vkmfg::floatToHalf` 截断，`false` 对应 D3D12
  `floatToHalfFast` RNE）。接入点：`yuvRowToRgb` 的 HDR 4:2:0 快路径（两通道共用）、
  `ngx_vk_runner.h::packColor` 的 RGBS HDR decode 路径、`ngx_color_io.cpp::UploadColorImpl` 的
  RGBS HDR 分支。

## Vulkan NGX 通道（默认；`VDLSSG_CHANNEL=d3d12` 可退回 D3D12）

mfg provider 支持第二条 NGX 通道：不经过 D3D12 设备，而是自建一套私有 Vulkan 设备，直接调用
provider 的 `NVSDK_NGX_VULKAN_*` 导出生成帧。`provider=mfg` 时默认走 Vulkan（`ngx_session.cpp`
按 `NgxProviderConfig::channel` 选择）；设环境变量 `VDLSSG_CHANNEL=d3d12` 退回 D3D12 通道。
新增文件（header-only，无需改 `CMakeLists.txt`）：

- `src/engines/ngx/mfg/vk_dyn.h`：动态加载 `vulkan-1.dll`，实例/设备/队列/命令/内存/图像/读回
  所需函数指针与最小 Vulkan 结构体声明（不链接 `vulkan-1.lib`，不依赖 Vulkan SDK 头）；
- `src/engines/ngx/mfg/mfg_vulkan_backend.h`：`InitVulkan`（枚举物理设备，按 mfg 设备门核验出的
  适配器 LUID 选同一块卡，创建 VkDevice/queue、descriptor pool、allocator 等）、provider 的
  Vulkan 导出解析与直调封装；
- `src/engines/ngx/mfg/ngx_vk_runner.h`：帧级执行器（上传、reset/generate pass、读回）；
  `src/engines/ngx/mfg/ngx_vk_runner_device.h` 拆出设备初始化与资源生命周期（均 header-only）。

### 设备与帧路径

- VapourSynth 侧仍是 CPU 帧（RGBS float32 或平面 YUV，8/10/12/16-bit）：`NgxRunner` 不消费 VS
  Vulkan 导出图像；每对源帧把两个帧（以及 CPU 光流 mvec）上传到私有设备上的 `VkImage`
  （`VK_FORMAT_R16G16B16A16_SFLOAT`，按 DXGI 枚举值 10 报给 provider），输出读回同格式。YUV 走
  `common/yuv.h`（`yuvRowToRgb` 逐行转 float RGB 再走 F16C 打包；读回复用 D3D12 的
  融合 half→YUV 算术：luma 逐像素、chroma 做 subW×subH 块平均）。当前没有 VK 互操作/外部内存路径，
  先打通 CPU 上传版本。
- HDR 语义与 D3D12 通道对齐（`ngx_color_io.cpp` 上传/读回）：默认 RGBA16F 缓冲存线性光——YUV 经
  `yuv.h` 解码 PQ/HLG，RGBS 在上传 `toLinear`、读回 `fromLinear`；设 `VDLSSG_HDR_RGB10` 时按 HDR10
  约定置 `DLSSG.ColorBuffersHDR`、缓冲存 PQ/HLG code 值——RGBS 原样，YUV 上传 `fromLinear` 回
  code 值、读回不再 `fromLinear`（与 D3D12 的 R10G10B10A2 路径同内容，仅缓冲精度为 half）。
- 设备扩展：在原有白名单外，把物理设备支持的全部设备扩展都启用（私有设备，不影响核心）。原因：
  provider 在设备上创建 `VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT` 布局，需要
  `VK_KHR_push_descriptor`，否则 `CreateFeature1` 返回 `0xBAD00002`（`PlatformError`）。
- 同步：`memoryBarrier` 在 src/dst access 含 `HOST_READ|HOST_WRITE` 时改用
  `ALL_COMMANDS | VK_PIPELINE_STAGE_HOST_BIT`；上传/读回都加对应 stage 与 host barrier。
- 会话层（`ngx_session.cpp` / `ngx_session_impl.h` / `ngx_generate.cpp`）：当 provider 激活的通道是
  Vulkan 时 `s.gpu`（D3D12）为空，`s.vkRunner` 持有 runner；`generate()` 与 D3D12 通道一样把 `PlaneView`
  （RGBS 或平面 YUV）交给共用 `fg::HostScheduler`（`common/cpu_schedule.h`），slot 语义与 D3D12 相同
  （`multiFrameCount`/`multiFrameIndex`，多帧上限穿过 `capabilities()`）。runner 的
  `preparePair`/`submitPass`/`waitSlot`/`unpackSlot` 分别挂在 `hostPreparePair`/`hostSubmit`/`hostWait`/`hostUnpack`。
- 流水线化（`ngx_vk_runner.h` + `common/cpu_schedule.*`）：runner 记录纹理持有哪些帧
  （`texValid_`/`texStreamId_`/`texPairIndex_`），用两块（`kSlots=fg::kHostSlots=2`）staging、command buffer
  与 fence 交替提交，纹理里上一对的 cur 即本对的 prev。同对预取由调度器在 `hostSubmit` 前调用
  `hostPreparePair` 完成（把下一个 in-between 所需的 cur 打进另一槽）；跨对 look-ahead 由 `fg_filter.cpp`
  在 `slot=mult-1` 多取 `srcA+2` 与光流（`profiles.h` 的 `FG_SESSION_LOOKAHEAD=1`，`camera≥2` 时拟合
  affine，交给 `NgxSession::setNextPairHint`），调度器在同对预取完成后（`mfIndex==mfCount`）经可选钩子
  `hostCanPrefetchNextPair` / `hostPrefetchNextPair` 调用 `vkRunner->prefetchNextPair` 预提交下一对第一槽
  （look-ahead 缺失、seek、乱序、尾对时钩子不成立，回落到同步提交）。`VDLSSG_LOOKAHEAD=0` /
  `VDLSSG_VK_NOSPEC` 只关闭跨对 look-ahead（同对预取由调度器统一控制，仍启用）。读回：`waitSlot` 等 fence 后 `unpackSlot` 解包到
  `sink`；`hostDrain` → `vkRunner->drain()` 等两槽空闲。
- `generateTextures` / `generateTexturesMulti`（共享纹理）和 `prepareResident`（GPU 驻留）在该通道
  返回明确错误（没有 D3D12 设备/CUDA 互操作）。

### Provider 直调（不走 runtime）

Vulkan 通道的 `NVSDK_NGX_VULKAN_*` 同样存在两处 provider 门：

1. driver runtime `_nvngx.dll` 的 `NVSDK_NGX_VULKAN_CreateFeature1` 返回 `0xBAD00002`
   （`NVSDK_NGX_Result_FAIL_PlatformError`，见 `ngxsdk/include/nvsdk_ngx_defs.h:113`），与该调用的
   Vulkan 侧设备/参数约定不匹配；参考 MFG-Unlocker `dlss5_provider.cpp` 的 `VulkanDirectProvider`，
   Vulkan 通道改为直接调用 provider 导出：`Init_Ext2`、`AllocateParameters`、`DestroyParameters`、
   `GetCapabilityParameters`、`PopulateParameters`、`CreateFeature1`、`EvaluateFeature`、
   `ReleaseFeature`、`Shutdown1`；
2. provider 的 `Init` 门仍检查调用方模块名（`RtlPcToFileHeader` / `GetModuleHandleExA/W`），因此
   每次 provider 调用仍包在 `MfgRuntimeScope(runtimeModule)`（thread-local runtime + IAT 调用者
   重定向）里；`Init_Ext2` 的 `FeatureCommonInfo` 末参传 `nullptr`（传指针会在 provider 内部 fault）。
   能力引导（`DLSSG.MultiFrameCountMax=5`、`FrameGeneration.Available=1`）和 6× 设备门
   （`ExtendProviderCountLimit`）与 D3D12 共用。

`CreateFeature1` 的参数键按 `ngxsdk/include/nvsdk_ngx_helpers_dlssg_vk.h` 的
`NGX_VK_CREATE_DLSSG`：只写 `CreationNodeMask=1`、`VisibilityNodeMask=1`、`Width`、`Height`、
`DLSSG.BackbufferFormat`；Vulkan 下 BackbufferFormat 仍是 DXGI 枚举值，映射：
`VK_FORMAT_R16G16B16A16_SFLOAT→10`、`R8G8B8A8_UNORM→28`、`R8G8B8A8_SRGB→29`、
`B8G8R8A8_UNORM→87`、`A2B10G10R10_UNORM_PACK32→24`。feature 的 `NVSDK_NGX_VK_DLSSG_Eval_Params`
由 runner 持有 `VkImage`/`VkImageView`/`VkCommandBuffer` 等，资源参数表与 D3D12 同名。

### 验证（RTX 3080 / LUID 0xEE29，R82 核 `C:\msys64\clang64\bin\python.exe`）

`run_one.py`（`sintel_trailer_1080p.mp4` 第 90 帧起，`T_PROVIDER=mfg`、`T_PROXY=<proxy>`、
`T_MULTI=6`、`T_FRAMES=6`、`VDLSSG_LOG=info`、`VDLSSG_CHANNEL=vulkan`，`runner.py` 包装）：

- 退出码 0；`created node in 0.81s, frames=36`、`frame 0: 1920x1080 fmt=RGBS`、`OK frames=36`、
  `after release`；
- 关键日志：`provider mfg: selected ...\proxy\mfg\nvngx_dlssg.dll (version 310.9.16)`、
  `ampere Ampere vulkan adapter verification: luid=0x000000000000EE29 capability=8.6 verified=1`、
  `device count gate: extended to generated count 5`、
  `activated vulkan ...\nvngx_dlssg.dll (version 3, LUID 0x000000000000EE29, multiFrameCountMax=5, runtime=1)`；
- 帧日志：每对源帧 slot=1/5..5/5（`frame: n=29 src=4/5 slot=5/5 eval_ms=1.77 up_ms=0.00 rb_ms=1.68 wall_ms=3.45`，
  首槽 `eval_ms≈6–7 up_ms≈0.7–0.9`）；Vulkan 读回 `rb_ms≈1.6–2.1 ms`、上传 `up_ms≈0.7–0.9 ms`（持久线程池
  与 AVX2/F16C pack/unpack；初版未加 `HOST_CACHED` 时 `rb_ms≈50–76 ms`，见下）。
- 帧数值：`check_multi6.py`（Trim 90–92、`multi=6`）`out frames: 18`，相邻帧 MAD Vulkan
  `0.326/0.349/0.251/0.290/0.157/0.475/0.305/0.308/0.220/0.271/0.136/0.435`（12–17 为 0；F16C 舍入后与
  D3D12 的 `1-2..11-12` 几乎一致），D3D12 旧记录 `0.334/0.226/0.290/0.146/0.393/0.305/0.308/0.220/0.271/0.136/0.435`；
  `compare_first.py`：源帧位置 `out[0]/out[6]/out[12]` 与对应源帧 MAD 均 0.000，插帧误差
  Vulkan `out[5] vs src[1]=0.391`、`out[11] vs src[2]=0.441`，D3D12 为 `0.393`/`0.435`。
- D3D12 回归（`VDLSSG_CHANNEL=d3d12`，同 env）：退出码 0、`frames=36`、slot=1/5..5/5、日志
  `activated ... (version 310.9.16, ..., multiFrameCountMax=5, ngx=0x00000001)`，MAD 与上一致。
- 乱序/seek（`order_test.py`，Trim 90–96、`multi=6`、节点 A 顺序取全部 42 帧，节点 B 首次乱序
  29/5/41/0/17/35/11/23 再重排）：退出码 0，所有采样帧 MAD 为 0.0000，乱序不改变输出。
- 10-bit/HDR（`hdr_test.py`，`VDLSSG_HDR_RGB10=1`）：`output3.mkv`（1080p 10-bit）`multi=2` 输出
  6 帧正常（插帧 MAD 0.035/0.034/0.031/0.031）；`output2.mkv`（4K 10-bit PQ BT.2020，`T_MATRIX=2020ncl`）
  `multi=2` 输出 4 帧，Vulkan 与 D3D12 帧均值（0.1699/0.1698/0.1699/0.1699）一致、MAD 0.0010/0.0009/0.0000
  一致，4K 下 `up_ms≈17`、`rb_ms≈12`、`wall_ms≈54`（单插帧）。
- 4K 性能对比（`bench_4k.py`，3840x1632 10-bit HEVC `2160p_hevc_yuv420p10_10bit_sdr_189s_src_崩坏星穹铁道星神★阿哈角色PV——让骰子飞[rB.mp4`
  第 100 帧起 16 帧，源帧预解码进 VS 缓存 `max_cache_size=2048`，两轮取中位；mfg 走 Vulkan 通道，
  `proxy\mfg` 310.9.16）：
  - `multi=2`（15 个插帧）：sm86 wall `34–36 ms`（eval `12–14`、up `4.3`、rb `18–20`），端到端 `49–53 fps`；
    mfg Vulkan wall `24 ms`（eval `16`、up `1.2`、rb `6.5–7.0`），端到端 `62–69 fps`；
  - `multi=6`（75 个插帧）：sm86 wall 中位 `10 ms`（均值 `14–15`，gpu `6–8`+cp `4`，批处理重叠），端到端 `52–56 fps`；
    mfg Vulkan wall 中位 `13–15 ms`（均值 `15–16`，eval `7`+rb `6–7` 逐帧），端到端 `50–57 fps`；
  - 创建节点：mfg `0.75–0.9 s`，sm86 `4.0–4.4 s`；sm86 测试进程退出时 teardown 崩溃（`-1073741819`），结果行完整。
- YUV 支持（`yuv_test.py`，1080p Trim 90–96、`multi=2`、16 帧抽样每平面每 `w//64` 像素，Vulkan 默认通道
  对 `VDLSSG_CHANNEL=d3d12`）：
  - YUV420P8（`sintel_trailer_1080p.mp4`）：两通道输出逐帧一致（MAD 0，maxdiff 0）；
  - RGBS 回归（同上 SDR）：两通道逐帧一致（MAD 0，maxdiff 0）；
  - YUV420P10 PQ（`测试数据\hdr10.mkv` 降到 1920×1080 第 30 帧起）：默认 RGBA16F 路径生成帧
    MAD ≤ 0.0023、maxdiff 1（10-bit 1 LSB）；`VDLSSG_HDR_RGB10=1` 路径生成帧 MAD ≈ 0.19、
    首帧 maxdiff 7（D3D12 走 10-bit 缓冲量化、Vulkan 走 half 缓冲的精度差）；
  - RGBS PQ（同源，`T_MATRIX=2020ncl`）：两通道逐帧一致（MAD 0，maxdiff 0）。
- 流水线化验证（同一 `yuv_test.py` 抽样，对比默认与 `VDLSSG_VK_NOSPEC=1`）：
  - YUV420P8 1080p `multi=6`（36 帧，含同对推测）与 `multi=2`（12 帧，含跨对推测）、RGBS SDR、
    YUV420P10 PQ（`hdr10.mkv`）、`VDLSSG_HDR_RGB10` 路径、RGBS PQ：spec 与 nospec 全部逐位一致
    （maxdiff 0，nz 0）；流水线化前的构建与现构建在可比帧（0–10）也逐位一致。
  - 4K RGBS `bench_4k.py`（3840×1632、`T_FRAMES=12`）在后台有游戏/模拟器占用（GPU 36–40% util、
    VRAM 7.8 GB）时交错 A/B 三轮：m2 中位 19.04 vs 16.37 fps，m6 中位 20.30 vs 17.26 fps（spec +16–18%）；
    绝对 fps 受后台占用影响，不能与 22:54 的 68/57 fps 基线直接比较。
- 接入共用 `HostScheduler` 后复测（`yuv_test.py` 抽样，`cmp2.py` 比对）：1080p YUV420P8 `multi=6`（36 帧）
  与接入前流水线构建、更早的同步构建逐位一致（maxdiff 0）；YUV420P8 `multi=2`、RGBS SDR 与接入前一致；
  4K HDR `hdr10.mkv`（3840×2160 YUV420P10 PQ、`multi=2`）YUV420P10 默认路径、`VDLSSG_HDR_RGB10=1`
  路径与 RGBS PQ 路径默认/nospec 逐位一致；YUV420P10 默认路径对 D3D12 通道 maxdiff 1（nz 6/41472 采样），
  D3D12 两次运行逐位一致。
- D3D12 look-ahead 验证（`yuv_test.py`，`VDLSSG_CHANNEL=d3d12`、`provider=mfg`）：1080p YUV420P8
  `multi=2`（12 帧）与 `multi=6`（36 帧）在 `VDLSSG_LOOKAHEAD=0` 与默认下逐位一致（maxdiff 0）；
  `multi=2` 第 5 插帧 wall 由 7.43 ms 降到 2.16 ms（eval 5.26→1.13 ms）。
- 端到端基准（`bench_all_engines.py --engine vdlssg/vvfg --multi 2,4,6 --best 2`，1080p RGBS，
  ms/output，机器有后台负载、噪声较大）：mfg D3D12 look-ahead ON `5.23/4.41/3.64`、OFF `6.52/4.32/4.08`；
  sm86 `4.57/4.07/3.80`；vvfg `5.94/4.66/4.31`；mfg 默认 Vulkan 通道 `4.58/4.01/4.02`。
- host unpack 优化验证（`yuv_test.py`，mfg 默认 Vulkan 通道，`rb_ms` 为 host 解包区间）：
  - 1080p YUV420P8 `multi=6`：`rb_ms` 由 1.3–2.2 降到 0.7–1.2 ms，输出与优化前逐位一致（36 帧
    124416 采样 maxdiff 0）；
  - 1080p YUV420P10 `multi=2`、RGBS `multi=2`：与优化前逐位一致（maxdiff 0）；RGBS `rb_ms`
    2.0–2.9 ms 未变（内存带宽受限；NT store 试验无收益已回退）；
  - 4K HDR（`hdr10.mkv`，3840×2160 YUV420P10 PQ，`multi=2`）：`rb_ms` 由 95–104 ms 降到 4.2–5.8 ms，
    输出与优化前逐位一致（maxdiff 0）；4K RGBS `rb_ms` 9.7–10.1 ms 未变；
  - 奇数尺寸 1918×1078 YUV420P8 对 D3D12 通道 maxdiff 1（nz 27/46056，预存在通道差）；1080p
    vk vs d3d12、sm86 vs vk 全部 maxdiff 0。
- host upload 优化验证（`yuv_test.py`，`provider=mfg`，与优化前 DLL 对比）：
  - 4K HDR（`hdr10.mkv`，3840×2160 YUV420P10 PQ，`multi=2`，Vulkan 通道）：稳态 `eval_ms` 由
    87–89 降到 23–24 ms，`wall_ms` 由 91–93 降到 28–29 ms（`eval_ms` 含 `packColor(cur)` 与 GPU
    等待），输出逐位一致（maxdiff 0）；
  - 与优化前逐位一致（maxdiff 0）：1080p YUV420P8 `multi=6`、YUV420P10 `multi=2`、RGBS `multi=2`；
    4K `hdr10.mkv` YUV420P10/RGBS `multi=2`；合成 PQ/HLG × `_ChromaLocation` 0/1/2/3（1080p
    YUV420P10 `multi=2`，`SetFrameProp` 改 `_Transfer`/`_ChromaLocation`）；D3D12 通道
    （`VDLSSG_CHANNEL=d3d12`）合成 PQ/HLG × YUV420P10/RGBS；
  - 全部目标（`build.bat` 无参数）编译通过。

## 限制

- Vulkan 通道仅支持 CPU 帧（RGBS 或平面 YUV，上传/读回），不支持 shared texture 路径、GPU 驻留、
  SR、NVOF；D3D12 通道保持原行为；
- Vulkan 读回走主机可见 staging（`HOST_CACHED` 主机内存 + 持久线程池 + AVX2/F16C pack/unpack；
  初版未加该标志时读回约 50–76 ms）；流水线化（共用 `HostScheduler` 的两槽预提交）把下一帧的
  GPU 评估与上一帧的 host unpack 重叠，但没有 GPU 侧回写/VK 互操作，读回仍要经过 host 内存拷贝，
  且 `hostWait` 需要 `vkWaitForFences` 等整槽完成，`eval_ms`/`rb_ms` 仍按 host 侧调用区间记录；
- 一个 provider 一个 feature；DLSS 超分仍走 Sm86，mfg 会话拒绝 SR；
- provider / runtime DLL 进程内常驻；
- 6× 仅在 provider 310.9.16 上实测；其他版本若缺少 modern 门模式则回退原生上限。
