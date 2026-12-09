# vk-interop

Vulkan / CUDA 与 VapourSynth、mpv 之间**零拷贝 GPU 帧路径**的实验与验证工作区。

本仓库只收录**可复现的脚本、文档、补丁与测试源码**；第三方源码树、编译树、便携测试包、
采样结果等体积大的内容不入库（见 `.gitignore`）。

## 目录

| 路径 | 内容 |
| --- | --- |
| `01-prep.sh` … `99-*.sh` | 按序号排列的实验脚本（环境准备 → 构建 → 探测 → 端到端验证 → 截图比对） |
| `build.ps1` | 一键构建：mpv（interop）→ 同步 `mpv.exe`/`libmpv-2.dll`，可选 `engines` / `vsxexport` / `ffmpeg` / `vs` |
| `env.sh` | 脚本公共环境，`ROOT` 按脚本自身位置推导，工作区可整体搬动 |
| `test/` | 最小复现与验证程序：`.c/.cpp` 探针、`.vpy` 链路、`.py` 比对与基准 |
| `patches/` | 用于上游（FFmpeg / VapourSynth / Vulkan）的最小复现补丁 |
| `vs-plugin/` | `vsxexport` 插件源码（`vsxexport.c`、`vsx_ring.h`） |
| `docs/` | 架构与规范文档（`GPU-SLOT-PIPELINE.md`、`docs/style/`） |
| `dev/mpv-playkit-resident/portable_config/vs/` | 全驻留测试包使用的两个 `.vpy`（`MEMC_DLSSG_NV.vpy`、`MEMC_VFG_NV.vpy`） |
| `AGENTS.md` | 代理/开发规则：脚本编号约定、硬性技术约束、验证纪律 |

## 不在仓库里（按需在本地重建）

| 路径 | 原因 |
| --- | --- |
| `ffmpeg-src/` `mpv-src/` `vs-src/` `vulkan-headers/` `nvcodec-src/` | 上游源码克隆，体积大 |
| `prefix/` `vs-build82/` `playkit-vs82/` | 已安装前缀 / 编译树 / 便携包 |
| `dev/mpv-playkit-resident/`（除白名单文本） | 约 1.5 GB 二进制测试包 |
| `results/` `matrix/` `shots/` `logs/` | 采样、矩阵运行与截图结果 |
| `docs/vkspec.*` `docs/cuda-*.{pdf,txt,html}` `docs/vulkan-{guide,tutorial}/` | 离线文档副本，可按版本重新抓取 |
| 根目录 `*.log` `*.out` `*.json` `*.png` 等 | 一次性运行产物与 GitHub API 转储 |

## 构建

```powershell
cd vk-interop
.\build.ps1 -Target list      # 检查工具链
.\build.ps1                   # 重建 mpv 并同步到 dev 测试包
.\build.ps1 -Target all       # mpv + vsxexport + 引擎（引擎源码在 ../vs-dlssg）
```

跑之前先关闭正在播放的 mpv，否则复制 `mpv.exe` / `libmpv-2.dll` 会失败。

## 上游对应仓库

本地 `ffmpeg-src/`、`mpv-src/`、`vs-src/` 各自带着只有本机存在的修改，已在 GitHub 建立对应分支：

| 组件 | 上游 | 本项目仓库 / 分支 |
| --- | --- | --- |
| mpv | `mpv-player/mpv` | `o5-null/mpv-interop` @ `main`（38 个提交：vf_vapoursynth_gpu、vsgpu CUDA 零拷贝、GPU 输出重排等） |
| FFmpeg | `FFmpeg/FFmpeg`（GitHub 镜像） | `o5-null/ffmpeg-interop` @ `main`（5 个提交：D3D11↔Vulkan↔CUDA 传输、Vulkan 解码能力检查放宽） |
| VapourSynth R82 | `vapoursynth/vapoursynth` | `o5-null/vapoursynth-interop` @ `main`（1 个提交：`newGPUImportedFrame` 外部显存导入 API） |
| k7sfunc | — | `o5-null/K7sfunc` @ `main` |
| 本工作区 | — | `o5-null/vs-framegen` @ `main` |

各 interop 仓库只有 `main` 一个分支：它就是带改动的版本，不再另开维护分支；上游同步用 `git fetch upstream && git merge upstream/master` 手动做。

`patches/0001-vs-import-gpu-frame.patch` 由 `vapoursynth-interop` 的 `main` 提交导出，与 `vs-src/` 现树一致。

## 相关文档

- `AGENTS.md` — 开发规则与硬性约束（先读）
- `docs/GPU-SLOT-PIPELINE.md` — 槽与流水线设计：三条时间线语义、I1–I9 不变量、已知缺陷映射
- `docs/README.md` — Vulkan / CUDA 规范与写法索引
- `../docs/vk-cuda-docs-2026-12-08.md`、`../docs/vk-interop-mpv-playkit-resident-2026-12-09.md` — 上层仓库文档
