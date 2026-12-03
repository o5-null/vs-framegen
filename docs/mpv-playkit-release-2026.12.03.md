# mpv-playkit pre 2026.12.03 发布说明（草稿）

本版基于本地 `mpv`、`vs-framegen`、`k7sfunc` 构建，覆盖自上一版
`mpv-playkit pre-2026.11.28-6c0570f` 之后的上游变化。

## 本次重点

### 新增功能

- **vs-framegen 0.3.0：ANR 双后端**（`core.vanr` / `core.vanrvk`，D3D12 / Vulkan），`multi` 2–6；
  引擎包随附件放入 `vs-plugins\anr\`，`nr_fg.ini` 必须在该目录。
- **VFG 提到 8×**：一对帧只绑一次 CUDA context，`multi` 上限 6 → 8。
- **DLSS 超分（SR）**：`sr="<宽>x<高>"` 与 `sr_order`（0 先超分再补帧 / 1 先补帧再超分），
  `multi=1` 为只超分；sm86 走 INT8 内核。
- **原生滤镜 ABI 5**：切镜/去重阈值与模型档进 `desc`，HDR（PQ/HLG）直通，引擎直接输出 P010/NV12；
  新增可选 `vdlssg_bridge_set_wakeup` 异步取回。
- **HDR10 线性光补帧**（0.3.0 之后的本地构建）：DLSS-G / XeSS-FG 在 YUV↔RGB 边界做 PQ/HLG
  EOTF/OETF，插值在线性光完成；杜比视界输入改为保留源帧旁路。
- **k7sfunc 1.9.0+pre.14**：新增 ANR 预设、右键 DLSS 超分开关与预设注入、SR 目标尺寸解析
  （`2x`/`1.5x`/`1080p`/`4k`/`1920x1080`）、原生滤镜参数子菜单与日志开关、vpy 加载/切换多行日志、
  首帧色彩探针、重复帧预处理（DEDUP）。
- **mpv-playkit 菜单**：新增 ANR 预设与 DLSS 超分段；原生倍数菜单扩到 8×；统一引擎显示名与
  预设标签；VS 预设渠道统一标 `(DLC-vsFG)`，AJI 叠层标 `(AJI)`。

### 性能优化

- **VFG 单 context 8×**：不再为每个 in-between 建独立 CUDA context，输出与旧路径逐位相同。
- **DLSS-G / XeSS-FG 异步 ring**：本地 mpv 支持 ABI 5 异步取回，超时丢对但不断桥；
  切镜直接丢生成帧，减少 VO 等待。
- **RGB10 紧凑回读**：`VDLSSG_HDR_RGB10=1` 时 4K 样片回读约 6–10 ms，不再逐像素走 CPU；
  默认仍走 FP16。
- **ANR 运行时随包**：不再缺件降级，省掉用户手动放 `anr\` 的步骤。

### 修复（低优先级）

- `vf_playkit` 跳过不存在的 `version.dll`，VFG/ANR 不再打印 `error 126` 噪音。
- 原生滤镜改倍率后正确重建；清空 VS 滤镜时同步复位叠加状态。
- HDR 中间帧由码值域混合改为线性光混合，修复亮度偏低/明暗跳变。
- 杜比视界源不再送引擎，避免错色和无谓推理。
- 统一 `DLSS-G` / `XeSS-FG` / `VFG` / `FSR4` / `ANR` / `RIFE-AJI` / `AJI` 文案。

## 已知限制

- **VFG 仍是码值域**：引擎不接受本桥的线性输入（线性输入会掉到约 65/205），
  真实静态 HDR10 输出正确，但合成亮度渐变不保证线性光中点。
- **HDR10+ 动态元数据**：生成帧复制相邻源帧的元数据，不做插值。
- **杜比视界**：只旁路，不重建 IPTPQc2，也不生成 DV 帧；P8.1 需只取 HDR10 基础层。
- **4:2:0 色度**：线性化在色度上采样后，回写按编码码值做 2×2 平均，不是严格线性域平均。
- **ANR 最小分辨率**：1280×720 正常；640×360 / 320×240 报
  `vanr: CreateFeature failed (NGX 0xbad00000)`，低分辨率素材请先放大。
- **ANR 许可**：上游包未附 LICENSE/NOTICE，随包分发与再分发需自行确认授权。
- `BUILD_INFO.json` 的 `mpv.version` 仍记 lock 的 `2026.11.28-gc084b26`（`overridden: true`），
  实际二进制以 `mpv.exe --version` 为准。

## 验证

- VFG：`bridge ABI 5 engine=3`，10 帧输出 `source=8 generated=5`。
- DLSS-G：`bridge ABI 5 engine=1`，同样 `generated=5`。
- HDR：`test/suite/cases/test_31_hdr.py` 两条断言通过（DLSS 线性光、VFG 不变暗）。
- 打包：`vsdlssg` / `vs-aji` 全量包 `smoke`、`verify` 通过。

## 产物

| 包 | 大小 | SHA-256 |
| --- | --- | --- |
| `mpv-playkit-pre-2026.12.03-localmpv2-windows-x64-vsdlssg.zip` | 612.5 MB | `312015f64e4d813fe97e225eab282fadc5f3d2f199b8c06fa22df4337cd8850f` |
| `mpv-playkit-pre-2026.12.03-localmpv2-windows-x64-vs-aji.zip` | 796.4 MB | `87e96929ccc5e16941b819365108bd499307ea04937ceb8f5d55146c58cb650a` |

`mpv.exe --version`：`v0.42.0-dev-gd916710bb-dirty`。

## 构建来源

| 仓库 | 本版提交 | 相对上一版 |
| --- | --- | --- |
| `mpv-playkit` | `f1d6b29` | 11 个提交（自 `6c0570f`） |
| `k7sfunc` | `01db7f1`（1.9.0+pre.14） | 11 个提交（自上一版 pin `ee8d107`） |
| `vs-framegen` | `0.3.0` + 本地 HDR 构建 | 90 个提交（0.2.2 → 0.3.0）+ 14 个提交（0.3.0 之后） |
| `mpv`（fork） | `d916710` | 9 个提交（自 `c084b26`） |

关联 issue：`#8 修复 HDR 工作异常` 已关闭。
