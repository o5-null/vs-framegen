# mpv-playkit-pre 2026.11.28 (6c0570f) 发版记录

- Release：https://github.com/o5-null/mpv-playkit-pre/releases/tag/pre-2026.11.28-6c0570f
- 构建：`python -m build release`（本地覆盖 k7sfunc tarball + 替换过 mpv 的 nightly zip），详见 `playkit-vpypar-clear-vsfg-fix-2026-11-28.md`
- 版本标签：mpv-playkit `6c0570f`、k7sfunc `1.9.0+pre.14`、mpv `v0.42.0-dev-g6d51be4ac-dirty`

## 资产

| 文件 | 大小 | sha256 |
| --- | --- | --- |
| `mpv-playkit-pre-2026.11.28-6c0570f-windows-x64-vs-aji.7z` | 453,173,386 | `eeb4079fbf8c96d5195cb23f587e098264df437a7c08416fb294268f47444c8b` |
| `mpv-playkit-pre-2026.11.28-6c0570f-windows-x64-vsdlssg.7z` | 347,367,536 | `3f62c08d3aa795609ff883f95537652a9f00690bd29d756fbc38d490de750baa` |

## 发布说明要点

- 跳转（seek）不再因引擎/滤镜链重建而冻结
- 实验性 HDR 支持（VS 侧色彩处理）
- 新增 aji 引擎（libaji）：native CUDA 的 RIFE / 超分 / 时序，另有 TRT / TRT-RTX / DML 后端
- 多 VS 滤镜叠加：补帧 + 超分 + 时序合成一条 `MIX_AJI`
- 播放器内置设置界面（实验性）、性能叠加层（vpy 阶段耗时 + 逐帧延迟）
- 修复：清空对 aji 系无效、单层 VS 预设被叠加层覆盖、VS 补帧静默失效
- **已知问题：原生滤镜（playkit 原生路径）本版不可用**，正在 ABI 4 重写；引导用户使用「VS 滤镜」菜单

## RIFE 性能（写进 release 的数字）

RTX 3080 10GB、1080p、AnimeJaNai 同一套 RIFE 权重 26 个模型、两轮交错取中位数、只统计插值帧：

| 项 | aji native CUDA | 旧 vs-mlrt（TensorRT） | 提升 |
| --- | --- | --- | --- |
| 插值帧 | 10.30 ms | 38.53 ms | 3.70×（3.14×–4.50×） |
| 直通帧 | 0.05–0.10 ms | 4.2–7.0 ms | — |

画质：luma `psnr_y ≈ 51.5 dB`（已扣除两侧色彩范围定义差异）。原始数据见 `k7-aji-rife-1080p.md`。

## 遗留

1. 本地提交（mpv-playkit `6c0570f` 及其前两个提交、k7sfunc `29d9bd0`）**未推送**，release 的 tag 指向远端最后已推送的 `1062f1d`。说明里已注明。
2. 包内 mpv 是本地构建（`g6d51be4ac-dirty`，ABI 3），`sources.lock.json` 仍指向 `playkit-nightly`；BUILD_INFO 记了 `overridden: true`。要可复现需推 k7sfunc 后 `build.pin`，并把新 mpv 上传到 nightly release。
3. 本次只发 `vs-aji` / `vsdlssg` 两个档位，没有基础包与 vs-mlrt 包。
