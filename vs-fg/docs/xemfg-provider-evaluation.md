# MFG-Unlocker XeMFG 作为 XeSS-FG provider 的调研（2026-12-24）

调研对象：`参考插件/MFG-Unlocker`（v1.7.1 源码，`source/native/xess/`）。
目标：评估用 MFG-Unlocker 的 XeSS 帧生成方案（**XeMFG**）替换/增强当前 `vxessfg` 的
`dlssg_for_sm86` 代理路线（当前 2–4×，model 15/18）。

## 1. 结论摘要

- MFG-Unlocker 把 Intel XeFG 包装成 NGX DLSS-G（feature 11）provider，称为 **XeMFG**：
  `MfgXeMFGProviderApi`（ABI v1）对外，最多 6×（`kMaxGenerated = 5`，见
  `source/native/xess/ngx_provider_policy.h:15`），**不捆绑 Intel 运行库**，需要 XeSS SDK 3.0.2
  的 `libxess_fg.dll` + `libxell.dll`。
- 它的 D3D12 通道与我们的 `NgxProvider` 接口形状几乎一一对应：`D3D12Init` /
  `D3D12CreateFeature` / `D3D12Evaluate` / `D3D12ReleaseFeature` / `D3D12Shutdown`，参数键就是
  DLSS-G 的 `DLSSG.*` 键，而本仓库 `ngx_provider_mfg_params.cpp` 已有完整的键写入实现。
- 硬件门槛：D3D12 路线按 Shader Model ≥ 6.4 放行（`xess/adapter_support.h`），不限 RTX 20/30；
  Intel 适配器走 Intel 原生 provider，NVIDIA/AMD/其它走同一套 portable DXIL 模型。RTX 3080
  完全支持，并可开 TensorCores（int8 层走 CUDA kernel，与 Intel 逐位相同）。
- 运行库版本锁死：只认 `1.3.1.78`（XeSS SDK 3.0.2，`fg78`）或 `1.3.4.95`
  （`fg95`），按 PE 身份（TimeDateStamp / SizeOfImage / CheckSum）+ 入口 32 字节校验
  （`xess/vulkan/xefg_internal_profiles.h`）。**本机
  `参考插件/rtx-encore/runtimes/intel-xess/3.0.2/libxess_fg.dll` 的 TimeDateStamp
  `0x69CB0F4D`、SizeOfImage `0x015ED000` 与 `fg78` 画像完全一致，可直接使用。**
- 最大现实障碍：MFG-Unlocker **只构建一个单体 DLL `MFGUnlocker.dll`**（`RTXMFGUnified`，无独立
  `mfgunlocker_xemfg.dll` 目标），且其构建依赖外部未随源码分发的 pinned build inputs：
  XeSS 程序集 `programs/programs.tsv` + 54 个 DXIL 程序、native-cache fatbin、Streamline 2.14.1、
  ImGui、Vulkan SDK 1.4.363.0 头与 dxc、XeSS SDK 3.0.2 头、CUDA 13.2 nvcc、Windows SDK dxc 等
  （见 `参考插件/MFG-Unlocker/BUILD.md:14-58`："A source checkout alone cannot reproduce the DLL
  without them"）。本机目前**没有**这些 build inputs，也没有预编译的 `MFGUnlocker.dll`。
- `MfgXeMFGProviderGetApi` 是 `__declspec(dllexport)`（`xess/ngx_provider.cpp:131`），所以拿到
  预编译 `MFGUnlocker.dll` 后可以用 `LoadLibraryW` + `GetProcAddress` 直接取 API 表，不需要
  把 provider 源码编进 vs-fg。

## 2. XeMFG 架构

### 2.1 形态与对外 ABI

- 头文件 `source/native/xess/vulkan/mfg_xemfg_provider.h`：`MfgXeMFGProviderGetApi(version)`
  返回 `const MfgXeMFGProviderApi*`（append-only，v1）。
- 函数表：`VulkanInit` / `VulkanCreateFeature` / `VulkanEvaluate` / `ReleaseFeature` /
  `Shutdown` / `MaxGeneratedFrames`（= 5，即 6×），以及 D3D12 侧
  `D3D12Init(ID3D12Device*)` / `D3D12CreateFeature(list, params, void** feature)` /
  `D3D12Evaluate(list, feature, params)` / `D3D12ReleaseFeature(feature)` / `D3D12Shutdown()`；
  另有 `Refusal(char*, capacity)` 供 OptiScaler 回退判断。
- 每次 evaluation 生成一帧：`DLSSG.MultiFrameIndex`（1..`MultiFrameCount`）→
  `DLSSG.OutputInterpolated`。环境变量 `RTXMFG_PROVIDER_WHOLE_BATCH=1` 时，首个 evaluation
  一次记录整批输出（`WholeBatch` / `ExecuteRange`）。
- 旧版独立 shim `mfgunlocker_xemfg.dll` 已弃用（文档要求删除该目录），现为编进
  `MFGUnlocker.dll` 的 in-process provider（`xess/vulkan/xemfg_provider_inprocess.cpp` 通过
  `ngx_provider_registration` 转发到同一 API 表）。

### 2.2 D3D12 通道（`xess/d3d12_provider.cpp`）

- `PrepareDevice`（259-274 行）：
  1. `xess_vulkan::ProviderRuntime(why)` 找到 `libxess_fg.dll`；
  2. `xess_mod::PrepareProvider(device, why)` 做帧数解锁补丁（`host_unlock` 定点字节补丁）+
     移植模型准备；
  3. `xefg_internal::Resolve(fg, api, why)` 按精确镜像画像解析非导出内部 API
     `CreateContext / Init / Execute / Destroy`（`xess/xefg_internal.h`，`InitParams` 0x50 字节、
     `Frame` 0x118、`ExecuteParams` 0x260）；
  4. `xess_mod::InstallProviderTensorCores(fg, device)`。
- 每个 evaluation：index 1 时把 backbuffer / depth / motion vectors / hudless 拷进内部 slot，
  XeFG `Execute` 输出整批到 provider 自己的 `outputs` 纹理；index k 把 output k 拷到
  `DLSSG.OutputInterpolated`；backbuffer 拷到 `DLSSG.OutputReal`。
- 输入必需 `DLSSG.Backbuffer` / `DLSSG.Depth` / `DLSSG.MotionVectors`（缺 `inputs_missing`），
  `DLSSG.Hudless` 可选（`d3d12_provider.cpp:588`）。
- 资源状态约定：backbuffer 进出 `NON_PIXEL_SHADER_RESOURCE`；depth/motion/hudless 进出
  `COPY_DEST`；`OutputInterpolated` / `OutputReal` 进出 `UNORDERED_ACCESS`；XeFG 输入
  `NON_PIXEL_SHADER_RESOURCE`、输出 `UNORDERED_ACCESS`。
- `Retire` 在释放 feature 后延迟 2 秒销毁 XeFG context/纹理（未知队列）。
- 设备：一进程一设备，第二设备仅在无活跃 feature 时切换（`EnsureDevice`）。

### 2.3 Vulkan 通道（不推荐优先考虑）

- `xess/vulkan/vk_provider.cpp` + 私有 xvk（D3D12-on-Vulkan 转译层，`vk_host.cpp` 149 KB、
  `xvk_*.cpp`），在私有 VkDevice 上跑同一套 D3D12 XeFG 内部 API。
- 体量巨大，且我们现有 `vxessfg` 的 D3D12 通道已经够用，评估时可不走这条。

### 2.4 硬件门槛与运行库查找

- `xess/adapter_support.h`：D3D12 路线按能力放行（SM ≥ 6.4、单节点、LUID 一致、非软件/远程
  适配器）；`Route::{Nvidia,Amd,Other}` → `nvidia_dxil/amd_dxil/portable_dxil`。
  Intel 适配器抛 `intel_adapter_uses_native_provider`，走 Intel 原生分支
  （`xess/intel_native.cpp`，要求加载 `libxell.dll` / `igxell.dll`）。
- `xess/runtime_search.h`：D3D12 搜索顺序为每个 base 的 `RTXMFG-XeSS` 子目录 → base 本身 →
  `OptiScaler` 子目录；base 包含模块目录、游戏 EXE 目录等（`d3d12_host.cpp:123`）。在 VapourSynth
  宿主里"游戏 EXE"即宿主进程 EXE，因此应把 `libxess_fg.dll` + `libxell.dll` 放在我们 DLL
  同级 `RTXMFG-XeSS\` 目录，确保模块目录优先命中。
- 模型与开关：默认跑 MFG-Unlocker 移植的 MFG 模型（port），`XeFGModel` 可切换；默认
  scene-change 检测关（阈值 0.7 易误判）、HDR10 关、UI composition 按游戏默认
  （`RTXMFG_XESS_UI_COMPOSITION=off`）、MV 填充默认按相机运动（`RTXMFG_XESS_MV_FILL`）、
  Hudless 默认用游戏自带或 provider 填充（`RTXMFG_XESS_HUDLESS`），见 `xess_mod.cpp:2002-2035`。

### 2.5 帧数解锁与补丁

- `xess/host_unlock.h`：对 `libxess_fg.dll` / `libxell.dll` 的定点字节补丁（`Unlock(...)`，站点
  如 fg `0x1A45C2` / `0x1A517D` / `0x20973B` / `0x1A5DE4` / `0x21B86B`、ll `0xD1C9`；全部验证
  通过才写入并回读）；`OutputRing`（输出环形缓冲 1→2）、`SceneDetour`、`Hdr10Flag`。
- `xess/host_xell_binding.cpp`：重绑定 `libxess_fg.dll` 对 `libxell.dll` 的查找导入，避免游戏
  自带旧 `libxell.dll` 被 XeFG 绑到（对应 `xellbind.1`）。

## 3. 与当前 vxessfg 的对照

| 维度 | 当前 vxessfg（`docs/engines.md`） | XeMFG |
| --- | --- | --- |
| 实现 | `dlssg_for_sm86` 0.4.2 代理，XeSS-FG model 15(2X)/18(4X) CUDA kernel | 移植的 Intel MFG 模型（portable DXIL，可选 TensorCores） |
| 倍率 | 2–4× | 2–6×（`MaxGeneratedFrames=5`） |
| Intel 运行库 | 不需要（`docs/engines.md:50`） | 必须 `libxess_fg.dll` + `libxell.dll`（3.0.2 / bejxemip） |
| 硬件 | 依赖 sm86 代理的 Ampere gate | D3D12 按 SM ≥ 6.4 放行，NVIDIA/AMD/Intel 原生/portable |
| 格式 | R10G10B10A2_UNORM（`ngx_session_init.cpp:49-57`） | `ColorFormat` 支持 RGBA8/BGRA8/R10G10B10A2/RGBA16F/R11G11B10F |
| 通道 | D3D12 | D3D12（推荐）/ Vulkan（xvk，重量级） |
| 代码/包 | 现有代理包 | 需外部 `MFGUnlocker.dll` 或自编（源码无独立 xemfg DLL 目标） |

## 4. 接入设计评估（若要做）

### 4.1 已对齐的点

- `NgxProvider`（`vs-fg/src/engines/ngx/ngx_provider.h`）已有 `createFeature` /
  `evaluate` / `releaseFeature` / `capabilities` 抽象，`NgxChannel` 已含 `D3D12`；
  新增一个 `NgxProviderKind::XeMfg` 在结构上是自然扩展。
- 参数面：`ngx_provider_mfg_params.cpp` 的 `fillEvalOptions` / `fillEvalResources` 写全了
  DLSS-G 的 `DLSSG.*` 键（含 `Backbuffer/Depth/MVecs/Hudless/UI/OutputInterpolated/OutputReal/
  OutputDisableInterpolation`、`MultiFrameCount/Index`、相机矩阵、jitter、mvecScale、全部 subrect
  与 HDR 标志），XeMFG 读的就是这些键（`d3d12_provider.cpp:588` 及 evaluate 分支）。
- 颜色格式：XeMFG `ColorFormat` 覆盖 `R10G10B10A2_UNORM` 与 `R16G16B16A16_FLOAT`，与现有
  `colorFormatFor`（XeSS → R10G10B10A2_UNORM）及 CPU 路径 RGBA16F 不冲突。
- 宿主侧无 NGX 依赖：XeMFG 不需要 `_nvngx.dll`、不需要 sm86 代理、不写 preset INI，和现有
  `mfgProvider` 的"自带 runtime"形态类似，但更独立（连 NVIDIA 驱动 runtime 都不用）。

### 4.2 缺口与改造清单

1. **provider 选择逻辑**：`ngx_session_init.cpp:115-121` 目前只在 `engine == Engine::Dlss`
   时才解析 `config.provider`；要放开给 `Engine::Xess`，并新增 XeMfg 分支（类似 `mfgProvider`：
   不加载 sm86 代理、不写 preset INI、不取共享 NGX lease，见 300-333 行）。
2. **provider 本体来源**：两条路（见第 6 节）。若用外部 `MFGUnlocker.dll`：`LoadLibraryW` +
   `GetProcAddress("MfgXeMFGProviderGetApi")`，取 API 表后只调 D3D12 函数；不调
   `D3D12Shutdown` 之外的东西，注意 provider 是进程级单例，与我们的 VS 生命周期对齐。
3. **资源状态**：`D3D12Evaluate` 前后按 2.2 的约定切换（backbuffer 进出 `NON_PIXEL_SHADER_RESOURCE`、
   depth/mv/hudless 进出 `COPY_DEST`、输出进出 `UNORDERED_ACCESS`）。需要核对我们现有
   `ngx_generate.cpp` / D3D12 通道的资源状态转换是否一致，不一致要加 barrier。
4. **输出语义**：XeMFG 每次 evaluation 产 1 帧（`MultiFrameIndex` 1..`MultiFrameCount`），
   需核对我们 `ngx_generate.cpp` 的多帧产出方式是逐帧 evaluate（匹配）还是批量；如不一致可用
   `RTXMFG_PROVIDER_WHOLE_BATCH=1` 或调整调用循环。
5. **输入默认行为**：XeFG 的 MV 填充 / Hudless 匹配 / UI composition / scene-change 关闭 /
   HDR10 关闭默认与 DLSS-G 不同，需在 VS 侧固定或暴露合理默认（对应环境变量见 2.4）。
6. **运行库布局**：在 `vxessfg.dll`（或 provider DLL）同级放 `RTXMFG-XeSS\libxess_fg.dll` +
   `libxell.dll`；`bin\xessfg\` 需同步发布脚本与 `sources.lock.json`。
7. **能力上报**：`multiFrameCountMax()` 从 4 → 6（或按 `MaxGeneratedFrames()+1`），`docs/engines.md`
   与 vpy 倍率选项需同步。
8. **许可/分发**：XeMFG 源码含 46 个派生自 Intel XeSS SDK 的程序
   （`xess/XEFG-PROGRAMS-NOTICE.txt`），MFG-Unlocker 不捆绑 Intel 运行库；分发时注意
   `NOTICE.md` / 第三方声明。

## 5. 构建与依赖现实（本地已核实）

- `参考插件/MFG-Unlocker/source/native/CMakeLists.txt`：唯一产出目标 `RTXMFGUnified` →
  `MFGUnlocker.dll`；`MFG_UNLOCK_XESS` 默认 ON，xess 源码编进 `MfgSingleObjects`。
- 构建必须项（`BUILD.md` + CMake）：Streamline SDK 2.14.1、Dear ImGui（ReShade 6.8.0 修订）、
  Vulkan SDK 1.2.176.1 + 1.4.363.0 头与 dxc、glslangValidator、XeSS SDK 3.0.2 头、
  CUDA 13.2（nvcc V13.2.51）、Windows SDK 10.0.22621.0 dxc、`XESS_PROGRAMS_ROOT`
  （`programs/programs.tsv` + 54 个 DXIL 程序，SHA-256 固定）、`XVK_PROGRAMS_ROOT`、
  native-cache fatbin 等；这些 build inputs **不在仓库里**，本机也未找到
  （搜索 `programs.tsv` / `MFGUnlocker*.dll` 均无结果）。
- 本机已有：`参考插件/rtx-encore/runtimes/intel-xess/3.0.2/{libxess_fg.dll, libxell.dll,
  libxess.dll}`；其中 `libxess_fg.dll` 的 PE 身份与 `fg78 / 1.3.1.78` 画像一致。
- `MfgXeMFGProviderGetApi` 为导出符号（`xess/ngx_provider.cpp:131`），因此从 release 拿
  `MFGUnlocker.dll` 即可按 ABI 调用，无需自己编译。

## 6. 路线建议

- **方案 A（推荐，先做）**：从 MFG-Unlocker 的 release 获取预编译 `MFGUnlocker.dll`
  （或其对应版本），在 `vxessfg` 里加 `NgxProviderKind::XeMfg`，通过 `MfgXeMFGProviderGetApi`
  走 D3D12 API 表；运行库放 `RTXMFG-XeSS\`（本机 3.0.2 已验证命中 fg78 画像）。代价最小、
  不把 20+ MB payload 编进 vs-fg，且可独立升级。需要网络下载/确认 release 中导出该符号与
  ABI v1 一致。
- **方案 B**：把 XeMFG provider 源码（`xess/d3d12_provider.cpp`、`xess/ngx_provider.cpp`、
  `xess_mod`、`host_unlock`、`xefg_internal` 及 portable payload）并入 vs-fg 的 xess 引擎，
  只实现 D3D12 通道。可控性最高，但需要补齐上述未分发的 build inputs（XeSS 程序集等），
  工作量和维护成本高。
- **方案 C**：只做验证原型——用预编译 `MFGUnlocker.dll` 写一个小型 harness（或先在
  mpv/OptiScaler 路线验证）确认 RTX 3080 上 XeMFG 的 6× 出帧质量、性能与输入要求，再决定是否
  正式接入。

## 7. 待验证清单

- [ ] 获取 MFG-Unlocker v1.7.1（或更新）的 `MFGUnlocker.dll` release，确认导出
      `MfgXeMFGProviderGetApi` 且 ABI 版本为 1。
- [ ] 在 RTX 3080 上用 `D3D12Init` + 创建 feature 跑通最小调用，确认 `Refusal` 为空、
      `ProviderModelName` 为 port、`MaxGeneratedFrames=5`。
- [ ] 核对我们 D3D12 evaluate 路径的资源状态转换与 XeMFG 约定（2.2）是否一致。
- [ ] 核对 `ngx_generate.cpp` 多帧调用方式与 XeMFG 逐帧/WholeBatch 语义。
- [ ] 确认 `vxessfg` 现有 R10G10B10A2 颜色路径与 `OutputReal` / `OutputInterpolated` 拷贝
      格式要求。
- [ ] 确认 `RTXMFG-XeSS` 目录在 VapourSynth 宿主中的解析（模块目录 = `vxessfg.dll` 所在目录）。

## 8. 接入结果与 2x（multi=2）生成帧等于前一帧的根因（2026-12-24）

- 已按方案 A 接入：s-fg/src/engines/ngx/ngx_provider_xemfg.cpp 实现 `NgxProviderKind::XeMfg`，
  运行时加载 `RTXMFG-XeSS\MFGUnlocker.dll`，通过 `MfgXeMFGProviderGetApi` 取 ABI v1 API 表。
  `vxessfg` 多倍率 2..4 实测均可生成插值帧。
- 现象：`multi=2`（每对 1 张生成帧，`mfCount=1`）时生成帧与前一实帧逐位相同；`multi=3/4` 正常。
- 根因：host 的 `OutputDisableInterpolation` 标志纹理初始值按"fail closed"写 1
  （`d3d12_ctx.cpp` `disableUpload_[0]=1`），只有 NVIDIA 运行时每 pass 回写 0/1。
  MFGUnlocker 的 XeMfg provider 不读取也不写这个参数，标志永远为 1。
  `ngx_session_host.cpp` `hostUnpack` 与 `ngx_resident.cpp` 只在 `mfCount<=1` 时遵从该标志，
  于是 2x 路径每帧 `result.suppressed=true`，`fg_filter.cpp` 走 hold 分支直接返回前一实帧。
- 修复：`NgxSession::Impl::providerReportsSuppression()`（`ngx_session_impl.h`）对
  `NgxProviderKind::XeMfg` 返回 false，三处 suppressed 判定加该条件；不改变 Sm86 / MfgUnlocker 行为。
- 验证（`probe_xemfg.py`，sintel 4 帧）：multi=2 out[1] 位于 src0/src1 中点（d_src0=0.0039, d_src1=0.0044）；
  multi=3/4 各中间相位距离呈 1/3、2/3、1/4 等比例，均非前一帧复制。
- 6x 上限：`fg_create.cpp` 原先用 `engineMaxMulti(Xess)=4`（原版 XeSS-FG 包 MaxGeneratedFrames=3）在
  `validateMulti` 就拒绝 multi=5/6，而 xemfg provider 自报 maxGenerated=5。现在 provider 先于 multi 解析，
  `provider == "xemfg"` 时 XeSS 上限放宽到 6（未选 xemfg 仍为 4）。
  验证：multi=4/5/6 在 sintel 4 帧上分别产出 16/20/24 帧，每对 3/4/5 张生成帧均单调过渡且非复制；
  multi=7 报 `multi must be between 2 and 6 for the xess engine`。

## 9. 自编译 fork 与 xemfg_* 选项（2026-12-25）

- 原因：v1.8.1 的 `[XeFG]` 选项只在 `optiscaler_host.cpp` 的 `ReadXefgModel` / `ReadXefgIni`
  里从「被识别为 OptiScaler 的模块同目录」的 `OptiScaler.ini` 读取，VapourSynth 进程没有
  OptiScaler 模块，全部选项都读不到；原版 DLL 也没有任何选项 setter 导出。
- fork：`repos/MFG-Unlocker`（基于 v1.8.1 本地提交之上；`repos/` 不进主仓库）。构建目录
  `repos/MFG-Unlocker-build/build`（Ninja，`MFG_UNLOCK_BUILD_SINGLE_MODULE=ON`），生成器脚本
  与 `build.ps1` 的 pin 已放宽到本机工具链（MSVC 14.44 / WinSDK 10.0.26100 / Vulkan SDK 1.4.350），
  XeSS 程序集等 payload 从官方 DLL 的 RCDATA 资源重建；ampere 嵌入内核关闭。
- 选项通道（ABI `xemfg.opt.1`，version 1 末尾追加字段）：
  - `mfg_xemfg_provider.h` 结构体末尾追加 `int32_t (*SetOption)(const char* key, const char* value)`。
  - `ngx_provider.cpp` 的 `SetOptionEntry` 转发到 `optiscaler_host::SetXefgOverride`。
  - `optiscaler_host.cpp` 维护进程级覆盖表，`ReadXefgModel` 与 `ReadXefgIni` 先查覆盖再读 ini；
    覆盖的 `XeFGModel` 在 `xess_mod.cpp` 记为 `model_source:"abi_override"`，`ProviderPortRequested`
    按 ini 同等对待。必须在 `D3D12Init` 之前设置（选项在 `PrepareProvider` / `InstallProviderTensorCores`
    里只读一次）。
- 插件侧：`Config::xemfgOptions`（`fg_types.h`）由 `fg_create.cpp` 的 `readXemfgOptions` 从 vpy 参数解析，
  经 `NgxProviderConfig::xemfgOptions` 在 `ngx_provider_xemfg.cpp` 的 `activate()` 里于 `D3D12Init`
  前逐个调用 `SetOption`；旧 DLL 没有该字段时按 `size` 截断拷贝并报错拒绝选项。

| vpy 参数 | ini 键 | 取值 |
|---|---|---|
| `xemfg_model` | `XeFGModel` | `"default"`（XeFG 2x 模型） / `"port"`（MFG 多帧模型，默认） |
| `xemfg_tensor_cores` | `XeFGTensorCores` | `0` off / `1` on（默认） |
| `xemfg_tensor_cores_mask` | `XeFGTensorCoresMask` | 16 进制 0..0x1ffff（默认 1ffff） |
| `xemfg_scene_change_threshold` | `XeFGSceneChangeThreshold` | `"off"`（默认） / `"intel"` / 0..1 |
| `xemfg_hdr10_flag` | `XeFGHdr10Flag` | `"off"`（默认） / `"stock"` |
| `xemfg_output_ring` | `XeFGOutputRing` | `1`（XeFG 自身单条目） / `2`（默认环） |

- 验证（sintel 4 帧，`multi=3`，日志 `C:\software\Python312\MFG-Unlocker\RTXMFG-python-*.log`）：
  - 默认值：`host_unlock model:"ported_mfg_model"`、`d3d12_provider_ready model:"port"`、
    `scene_change_detector mode:"off"`、`output_ring_patch depth:2`、`hdr10_flag_patch mode:"off"`。
  - 传入上述选项后：`host_unlock model:"xefg_2x_model","model_source":"abi_override"`、
    `d3d12_provider_ready model:"2x"`、`scene_change_detector setting:"0.5"`、
    `output_ring_patch depth:1 setting:"1"`、`hdr10_flag_patch mode:"stock" setting:"stock"`；
    生成帧仍为真实插值（中间相位非复制）。
  - 非法值（model/cores/mask/threshold/hdr10/ring）与无 `provider="xemfg"` 时命名 `xemfg_*` 均在创建期报错。
