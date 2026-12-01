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
