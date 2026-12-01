# vs-dlssg 超分（SR）能力探查结论

> 记录 2026-11-30 的实测与二进制分析：`vs-dlssg` 的引擎包能否提供 DLSS 超分（SR），
> 以及「补帧后接超分」在本架构下究竟落在哪里。结论先行，过程与证据在后。

## 结论

1. **`bin\dlss45`（以及 `bin\xessfg`）的 sm86 代理包自带 DLSS 超分**，但必须把它自己的
   SR snippet 和 SR 内核集补齐，缺一个都不可用：
   - `dlssg_sm86\runtime\nvngx_dlss.dll` —— 310.9.16 那一代的 SR snippet（probe 会自己到
     `<pack>\runtime` 找它）；
   - `dlssg_sm86\sr\sr_kernels.dll` —— 本项目的 SR 内核集（backend 的 `[SuperResolution]` 读它）；
   - `dlssg_sm86.ini` 的 `[SuperResolution] Mode` 默认是 `Off`。
   三样都具备后，NGX 的 `SuperSampling.Available` 从 0 变 1，`NGX_D3D12_CREATE_DLSS_EXT` 返回成功。
2. **但纯合成的输入不能跑起来**：`NGX_D3D12_EVALUATE_DLSS_EXT` 返回
   `0xbad00005`（UnableToInitializeFeature），backend 日志两条 give-away：
   - `sr_device`：`"allowed": true`、`"known": true`，`"name": "NVIDIA GeForce RTX 3080"`，
     `"set": "int8_mvlo_hdr_res_hdr_sm_86"` —— 机器与内核集都对得上；
   - `sr_create`：`"family": "mvlo_hdr"`、`"forced": "M"`、`"forced_id": 13`、`"output_width": 1280`；
     紧接着 `sr_family` → `"family": "mvhi_ldr"`、`"by_design": true`、`"chosen": false`、
     `"route_disabled_reason": "family_unsupported"`，再 `sr_route_idle` 的
     `"reason": "family_unsupported"`。
   即**本项目的 SR 内核路由只覆盖 HDR 输入（mvlo_hdr / mvhi_ldr 之外的族），LDR 输入按设计不接**，
   于是退回 NVIDIA 自己的内核，而我们的输入又不是一个真实游戏帧，最终 Feature 初始化失败。
   → 要把 SR 变成插件功能，首先要解决的是**输入族（HDR vs LDR）**这一关，其次才是帧尺寸、jit 等。
3. **不改包不影响补帧**：`[SuperResolution] Mode=Off` 时 backend 不做任何 SR 拦截；上面拷进去的
   `nvngx_dlss.dll` 与 `sr_kernels.dll` 在 Mode=Off 下不被 snip 使用，`MaxGeneratedFrames=5` 和
   FG 路径完全不变。验证方式见 `test\probe\srcheck.py`（会把 ini 恢复原状）与 `test\smoke.py`。

## 证据链

### 1. 代理包的 SR 导出与配置面

`dlssg_sm86\backend\sm86_backend.dll`（2,328,200 B，sha256 `93a1b4ac…`）导出：
`DlssgMod_ConfigureSr`、`DlssgMod_InstallSr`、`DlssgMod_ConfigureCaptureSr`、`DlssgMod_InstallCaptureSr`，
以及 `DlssgMod_*` 的其它配置入口。`dlssg_sm86.ini` 里有完整一节：

```ini
[SuperResolution]
; DLSS Super Resolution, RTX 30 / RTX 20 only. Off = not touched (default). M-INT8 / L-INT8 = preset M / L
; on every quality mode (the game's menu picks the mode), run on this project's INT8 kernels; M-FP16 / L-FP16 =
; the same preset on NVIDIA's own kernels.
Mode=Off
```

### 2. 缺件时和补齐后的对照（`test\probe\srcheck.py`）

| 包内状态 | `SuperSampling.Available` | `CREATE_DLSS` | `EVALUATE_DLSS` |
|---|---|---|---|
| 原始 `bin\dlss45`（无 SR snippet、无 sr_kernels、Mode=Off） | 0 | `0xbad0000b` | 未到达 |
| Mode=M-FP16 但无 snippet（`<pack>\runtime\nvngx_dlss.dll` 缺失） | 0 | `0xbad0000b` | 未到达 |
| 补齐 `<pack>\runtime\nvngx_dlss.dll` + `sr\sr_kernels.dll`，Mode=M-FP16 | **1** | **OK** | `0xbad00005` |

`0xbad0000b` 是 NGX 架构闸门（backend 自己的注释：`0xbad0000b = the NGX core refused the architecture`），
`0xbad00005` 是 Feature 初始化失败��日志里 `sr_requested` → `sr_backend_install(status 0)` →
`sr_device(allowed:true)` → `sr_create` → `sr_family(by_design)` → `sr_route_idle(family_unsupported)`。

### 3. 内核集覆盖的输入族

`sr_create` 的 `family: "mvlo_hdr"` 与随后被拒的 `family: "mvhi_ldr"` 说明：SR 内核按
**运动矢量精度（mvlo / mvhi）× 色彩（hdr / ldr）× 分辨率（res/hdr）** 分族，包里那套
`int8_mvlo_hdr_res_hdr_sm_86` 只覆盖 HDR + mvlo；LDR（tonemapped / display-referred）明确
`by_design` 不接。对 VS 管线来说，源画面基本都是 SDR，这正是「引擎自带 SR」目前的硬门槛。

## 对插件的影响与建议

- 现有 `NGX_D3D12_CREATE_DLSSG` 走的是 DLSS-G feature（11），和 SR feature（1）是两条独立链路；
  backend 的 `fg_gate` 只做转发，不改变 feature 11 的任何行为，所以**补帧不受影响**。
- 「补帧后接超分」目前可行的落点是**两条路**：
  1. 把 SR 作为独立会话（`NGX_D3D12_CREATE_DLSS_EXT`）接到 FG 输出之后，需要先解决 LDR 族不被
     本项目内核接受的问题（见上）；
  2. VapourSynth 侧用现成的 SR 插件（非本仓库范围）。

## 复现

```bat
cd /d E:\code\dlssg-vfi\vs-dlssg\test\probe
build_srprobe.bat
python srcheck.py M-FP16        :: 会临时改 ini 的 [SuperResolution] Mode，跑完恢复
```

`srcheck.py` 每跑一个 mode 都看日志的 `sr_*` 记录；`srprobe.exe` 自己会找 `<pack>\runtime\nvngx_dlss.dll`，
没有就直接 `CREATE_DLSS` 失败（`0xbad0000b`），这一点本身就是「包缺件」的判定。

## 2026-12-02 更新：sm86 INT8 SR 内核已接入插件

上面「LDR 被设计拒绝」的结论只在 **NGX create flags = 0**（默认，运行库按 LDR 处理）时成立。
实测发现 family 路由由 create flags 决定，不靠 backend 开关就能切到 INT8 内核：

| `InFeatureCreateFlags` | `sr_family` 结果 | 去向 |
|---|---|---|
| `0`（LDR） | `family: "mvhi_ldr"`、`by_design: true`、`chosen: false` | NVIDIA 自己的内核（LDR 族被设计拒绝） |
| `IsHDR \| MVLowRes` | `family: "mvlo_hdr"`、`chosen: true`、`entry: "rrlite_enc0_4x4_mvlo_hdr_folded"` | 本项目 `int8_mvlo_hdr_res_hdr_sm_86` cubin 集 |

`IsHDR`(1<<0) + `MVLowRes`(1<<1) 组成的 `mvlo_hdr` 族正好是这套 INT8 cubin 覆盖的族
（见 `ngxsdk\include\nvsdk_ngx_defs.h`）。`IsHDR` 让运行库按 **linear** 处理颜色，调用方须按此呈现；
`MVLowRes` 须与实际运动纹理的分辨率喂法一致。

### 插件接入（commit 09453f2）
1. `sr_session.cpp:40` `kSrIniMode` 改 `Mode=M-INT8`（原 `M-FP16`），让 backend 在 proxy 加载时按 INT8 配置。
2. `sr_session.cpp` `srCreateFeature` 的 `InFeatureCreateFlags` 设 `IsHDR | MVLowRes`（原 `None`）。
3. `sr_session.cpp:211-238` `srLoadProxy`：原 `if (GetModuleHandleW(L"version.dll")) return;` 会命中
   VapourSynth/Python **预加载的系统 `version.dll`**（按 basename 匹配），从而跳过 pack 的 backend proxy，
   INT8 内核根本无从介入。改为用 pack 全路径 `proxyDir + "\\version.dll"` 检查——Windows 允许同 basename
   不同路径并存，全路径才只认本包的代理。`srprobe.exe` 一直能跑 INT8 只因它是干净独立进程，没预装 version.dll。

### 验证（`test\sr_only.py`，multi=1，640x360→1280x720，pid=python.exe）
- stderr：`[vdlssg sr] proxy ...\bin\dlss45\version.dll loaded (ini mode was Mode=Off)`；
- backend 日志：`sr_gate allowed`、`sr_runtime_redirect snippet=...\sr\nvngx_dlss.dll`、
  `sr_install installed family=mvlo_hdr`、`sr_family chosen=true set=int8_mvlo_hdr_res_hdr_sm_86 sm=86`、
  `sr_evaluate cubin=14 images=12 image_bytes=2401728`（本项目 cubin 真跑）；
- `degenerate []`，颜色 per-plane mean/min/max 与输入基本一致（连续 SDR 值在 HDR 路径偏移很小，
  不同于 probe 的二值 chess 0.243 vs 0.5）。

### 前提与注意
- `bin\dlss45\dlssg_sm86\sr\` 需要 0.4.2 发布包的 `nvngx_dlss.dll`(74.2MB) + `sr_kernels.dll`(106.6MB)，
  成对存在；`.gitignore` 忽略 `vs-dlssg\bin\`，这两个二进制不进仓库，需手动放。
- INT8 SR 仅 RTX 30 / 20；需驱动 R580+ / CUDA13。
- `IsHDR` 强制按 linear 解释颜色。合成连续值实测无明显偏移，但**真实 SDR 视频**的颜色/gamma 仍需单独验证。
- 旧结论第 2 条（LDR 族被设计拒绝）依旧成立——本更新只是用 `IsHDR` 把输入"当作" HDR 路由进那个族，
  不是内核支持了 LDR。
