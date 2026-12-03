# 原生滤镜 ABI 5：HDR 直通、切镜/去重阈值下放、vf 选项

2026-12-02 · 相关提交：本文件所在提交（ABI 5）

> 2026-12-03 更新：`quality` 已统一改名为 `mode`（滤镜选项 `mode=`、desc 字段 `mode`@156），下文保留当时的命名作为历史记录。

## 1. 为什么升 ABI

ABI 4 里切镜/去重阈值只能靠 `VDLSSG_CUT` / `VDLSSG_DUP` 环境变量，VFG 的 quality 只能靠
`VFG_MODE`，HDR 的 transfer 也被当成 G22。ABI 5 把这三类设置放进 `desc`，滤镜用普通选项传入，
不再依赖进程环境。

## 2. 契约变化（`vs-dlssg/src/pk_abi.h` ↔ `mpv-src/video/filter/pk_abi.h`，逐字节一致）

- `VDLSSG_BRIDGE_ABI` = **5**；`desc` 仍为 168 字节。
- `desc` 尾部原 `reserved[5]` 改为：
  - `float scene_threshold` @148：0..1，0 关闭切镜判定；滤镜默认 0.12。
  - `float duplicate_threshold` @152：0..1，0 关闭去重；滤镜默认 0.005。
  - `uint32_t quality` @156：0 low / 1 medium / 2 high；无档位引擎忽略。
  - `uint32_t reserved[2]` @160：必须 0。
- 新能力位 `VDLSSG_CAP_SETTINGS = 0x0100`：`query` 的 `flags` 现在是 `0x1ff`。
- ABI 4 的 DLL 会被 ABI 5 滤镜拒绝（query 不匹配→旁路）；mpv 与引擎 DLL 必须一起更新。

## 3. 滤镜选项（`vf_playkit`）

`cut=`（默认 0.12）、`dup=`（默认 0.005）、`quality=`（默认 1），全部 clamp 后写入 `desc`；
环境变量仍可覆盖，便于调试。示例：

```
--vf=playkit:multi=2:cut=0.12:dup=0.005:quality=1:dll=vs-plugins/vvfg.dll:proxy_dir=vs-plugins/vfg
```

## 4. DLSS-G 的阈值接入

- `bridge_pipeline.cpp` 的 `configure_cfg` 从 `desc` 填 `Config.sceneThreshold/duplicateThreshold`。
- `NgxSession::acquire` 复用同形状会话时也会刷新阈值（mpv 会在滤镜重配时复用会话，
  只更新 camera/motion 曾导致新 `desc` 不生效）。
- 判定：`cut = measured && cutThreshold>0 && cutMean>cutThreshold`；
  `duplicate = measured && !cut && dupThreshold>0 && cutMax<dupThreshold`。
  **去重用 256 个 tile 的最大值，不用帧均值**：运动画面（testsrc2）的帧均值恰在 0.0049–0.0058，
  按均值会在 `dup=0.005` 时误冻结（实测 pair 41/48/56）。
- 命中后跳过引擎：`duplicate` 时把 prev 拷进所有输出（D3D12 `copySharedInputToOutputs`），
  `cut` 只置 `scene_cut=1`；两者都清 `pairSeeded`，下一对重新 seed。
- `readCut` 增加可选 `maxTile` 输出；`measured` 为假时不做任何跳过，避免度量失败后误冻结。

## 5. VFG 的 HDR

`yuvSpace1` / `rgbSpace1` 按 `format.transfer` 选 DXGI ColorSpace1：

| 片源 | stream（YUV） | target（RGB） |
| --- | --- | --- |
| PQ（transfer 16） | `YCBCR_STUDIO_G2084_LEFT_P2020` (13) | `RGB_FULL_G2084_NONE_P2020` (12) |
| HLG（18） | `YCBCR_STUDIO/FULL_GHLG_TOPLEFT_P2020` (18/19) | `RGB_FULL_G22_NONE_P2020` (17) |
| 2020 SDR | `YCBCR_*_G22_LEFT_P2020` (10/11) | `RGB_FULL_G22_NONE_P2020` (17) |
| 601 / 709 | 对应 G22 枚举 | `RGB_FULL_G22_NONE_P709` (0) |

输出方向反向使用同一对枚举。`format.primaries/transfer` 本来就在 ABI format 里，滤镜的
`pk_color.c` 已从 mpv 的 `mp_image_params` 填好，不需要再扩字段。

已知限制：VFG 在 PQ/HLG 码值上直接插值（未线性化）；DXGI 没有 RGB 的 HLG 枚举，HLG 的 RGB 侧
用 G22 P2020 近似；中转是 RGB10A2，色域/精度受限。

## 6. 验证

- `vfgbridge` 探针：`caps: abi=5 engine=3 max_multi=6 outstanding=2 flags=0x1ff`；
  `OK: 19 pairs checked, 3.38 ms/pair`；切镜 `diff 1.000`，去重输出 luma 64.0。
- DLSS-G + `cut10.mp4`（静态）：每对 `skip ... dup=1`，`source=12 generated=11`。
- DLSS-G + `cut10c.mp4`（testsrc2→mandelbrot 硬切）：`thr pair=59 mean=0.1862 max=0.5223`，
  只有 pair 59 `skip cut=1`；`source=67 generated=65 total=132`。
- VFG + 同一片段：`scene cut pair=59 hog=0.377`，`source=67 generated=65`。
- HDR：PQ 片源日志 `stream=13 target=12`，输出 `12→13`；HLG `stream=18 target=17`，输出 `17→18`；
  两者均无旁路、帧数正常。

## 7. 文件清单

- 契约/滤镜（`mpv-src` 被仓库忽略，只在本地工作树）：`pk_abi.h`（两份）、`pk_bridge.{c,h}`、
  `vf_playkit.c`。
- 引擎：`vs-dlssg/src/{pk_abi.h,fg_types.h,bridge_pipeline.cpp,bridge_internal.h,ngx_session.cpp,
  d3d12_ctx.{h,cpp},vfg_bridge.{h,cpp},vfg_bridge_gpu.cpp}`。
- 探针：`vs-dlssg/test/probe/vfgbridge.cpp`（加 ABI 5 设置字段）。
- 文档：`docs/playkit-native-filter-integration.md`（ABI 5、HDR、阈值、验收）。

## 8. 复现构建

- 引擎单目标：`%TEMP%\opencode\build_vvfg.bat`、`build_vdlssg.bat`（`vs-dlssg/src` 下执行）。
- mpv 滤镜：`mpv-src/build-msys` 里 `ninja`（需 `PATH=C:\msys64\clang64\bin`）。
- 部署：两个 DLL 拷到 `dev\mpv\vs-plugins`，mpv.exe 用增量构建产物。
