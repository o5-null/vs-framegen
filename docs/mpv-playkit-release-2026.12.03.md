# mpv-playkit pre 2026.12.03 (f1d6b29)

Windows x64 预构建包，解压即用。两个包内容互斥，**任选其一**，不要覆盖叠加：

| 包 | 体积（本地 zip） | 内容 |
| --- | --- | --- |
| `...-windows-x64-vs-aji.zip` | 796.4 MB | 默认档全集 + aji（AnimeJaNai libaji）补帧 / 超分 / 时序引擎与模型 |
| `...-windows-x64-vsdlssg.zip` | 612.5 MB | DLSS-G / XeSS-FG / VFG / FSR4 / ANR 五种 GPU 帧生成引擎 |

```
87e96929ccc5e16941b819365108bd499307ea04937ceb8f5d55146c58cb650a  mpv-playkit-pre-2026.12.03-localmpv2-windows-x64-vs-aji.zip
312015f64e4d813fe97e225eab282fadc5f3d2f199b8c06fa22df4337cd8850f  mpv-playkit-pre-2026.12.03-localmpv2-windows-x64-vsdlssg.zip
```

自上一版 `pre-2026.11.28-6c0570f` 之后：`mpv-playkit` 11 个提交、`k7sfunc` 11 个提交、
`vs-framegen` 90 个提交（0.2.2 → 0.3.0）+ 14 个提交（0.3.0 之后）、`mpv` fork 9 个提交。

## 本次更新

- **新增 ANR 插帧引擎**：`core.vanr`（D3D12）与 `core.vanrvk`（Vulkan）双后端，`multi` 2–6；
  引擎包随包放进 `vs-plugins\anr\`，`nr_fg.ini` 必须在该目录。
- **VFG 提到 8×**：一对帧只绑一次 CUDA context，`multi` 上限从 6 提到 **8**，输出与旧路径逐位相同。
- **DLSS 超分（SR）**：新增 `sr="<宽>x<高>"` 与 `sr_order`（0 先超分再补帧 / 1 先补帧再超分），
  `multi=1` 为只超分；sm86 走 INT8 内核，前端可直接填 `2x` / `1.5x` / `1080p` / `4k` / `1920x1080`。
- **HDR10 线性光补帧**：DLSS-G / XeSS-FG 在 YUV↔RGB 边界做 PQ/HLG EOTF/OETF，插值在线性光完成；
  合成 100→1000 nit 生成帧从旧 605.7 提到 611.6（码值中点 616，线性光中点 666），真实静态 HDR10
  生成帧 283.9（源 283.4）。
- **杜比视界旁路**：DV 输入不再送引擎，保留源帧，避免错色和无谓推理；原生 `vf_playkit` 同步进入 bypass。
- **原生滤镜 ABI 5**：切镜/去重阈值与模型档进 `desc`，HDR（PQ/HLG）直通，引擎直接输出 P010/NV12；
  新增可选 `vdlssg_bridge_set_wakeup`，滤镜可异步取回，超时丢对但不断桥。
- **播放中不再长时间冻结**：本地 mpv 的异步 ring 与切镜丢生成帧逻辑，减少 seek / 切预设时的等待。
- **切镜与重复帧判定重构**：重写场景切换 / 重复帧检测，明显减少闪光、快速运动和字幕造成的误判；
  一拍二、一拍三的节奏识别更准，静止段不乱插、运动段不误丢，整体更流畅。
- **k7sfunc 1.9.0+pre.14**：新增 ANR 预设、右键 DLSS 超分开关与预设注入、原生滤镜参数子菜单与
  日志开关、vpy 加载/切换多行日志、首帧色彩探针、DEDUP 重复帧预处理。
- **mpv-playkit 菜单与打包**：新增 ANR 预设与 DLSS 超分段，原生倍数菜单扩到 8×；统一引擎显示名与
  预设标签，`(DLC-vsFG)` / `(AJI)` 渠道写法统一。
- **修复（低优先级）**：`vf_playkit` 跳过不存在的 `version.dll`，VFG/ANR 不再打印 `error 126`；
  原生滤镜改倍率后正确重建；清空 VS 滤镜时同步复位叠加状态；HDR 中间帧由码值域混合改为线性光混合。

## 已知问题

- **VFG 仍是码值域**：引擎不接受本桥的线性输入（线性输入会掉到约 65/205），真实静态 HDR10 输出
  正确，但合成亮度渐变不保证线性光中点。
- **HDR10+ 动态元数据**：生成帧复制相邻源帧的元数据，不做插值。
- **杜比视界**：只旁路，不重建 IPTPQc2，也不生成 DV 帧；P8.1 需只取 HDR10 基础层。
- **4:2:0 色度**：线性化在色度上采样后，回写按编码码值做 2×2 平均，不是严格线性域平均。
- **ANR 最小分辨率**：1280×720 正常；640×360 / 320×240 报
  `vanr: CreateFeature failed (NGX 0xbad00000)`，低分辨率素材请先放大。
- **ANR 许可**：上游包未附 LICENSE/NOTICE，随包分发与再分发需自行确认授权。
- `BUILD_INFO.json` 的 `mpv.version` 仍记 lock 的 `2026.11.28-gc084b26`（`overridden: true`），
  实际二进制以 `mpv.exe --version` 为准。

---

本包由本地 `mpv-playkit f1d6b29` / `k7sfunc 01db7f1 (1.9.0+pre.14)` /
`vs-framegen 0.3.0 + 本地 HDR 构建` / `mpv d916710` 构建；`k7sfunc` 已推送，
`mpv-playkit` 与 `mpv-src` 的提交尚未推送，release tag 需指向推送后的提交。

关联 issue：`#8 修复 HDR 工作异常` 已关闭。
