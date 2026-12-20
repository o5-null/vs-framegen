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

## 限制

- 仅 D3D12 通道（Vulkan 通道未实现）；
- 一个 provider 一个 feature；DLSS 超分仍走 Sm86，mfg 会话拒绝 SR；
- provider / runtime DLL 进程内常驻；
- 6× 仅在 provider 310.9.16 上实测；其他版本若缺少 modern 门模式则回退原生上限。
