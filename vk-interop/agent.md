# agent.md

本目录的代理规则写在 **`AGENTS.md`**（OpenCode 自动加载的文件名），本文件只是指针：

- 路径：工作区根 = `E:\code\dlssg-vfi\vk-interop`（2026-12-09 从 `E:\code\dlssg-vfi\work\vk-interop` 迁来，
  目录内不再套 `work/`；`vk-interop/` 已在仓库根的 `.gitignore` 里，不入库）
- 本地测试包：`dev/mpv-playkit-resident/`（全驻留，仅 DLSS-G / VFG 两个 vpy，约 1.5 GB）；
  按用户要求**不打 zip 归档**，直接拷目录；`dist/` 保持空
- 编程前必须查阅的规范与索引：`AGENTS.md` §0
- 写法规范原文：`docs/style/`（mpv / ffmpeg / Khronos Vulkan-Docs / NVIDIA cuda-samples / C++ Core Guidelines）
- 规范全文：`docs/vkspec.txt`、`docs/cuda-*.txt`（Vulkan 1.4.370 / CUDA 13.5）

## 本地编译（一键脚本）

`build.ps1` 从本目录源码构建，并自动把产物同步进 `dev/mpv-playkit-resident`。
根目录由脚本自身位置推导，工作区搬动后仍然可用；日志写到 `logs\`。

```powershell
cd E:\code\dlssg-vfi\vk-interop
.\build.ps1 -Target list        # 只检查工具链（bash / clang / vcvars64 / NGX SDK / 测试包）
.\build.ps1                     # 默认：重建 mpv（build-interop）→ 同步 mpv.exe/mpv.com/libmpv-2.dll
.\build.ps1 -Target all         # mpv + vsxexport + 引擎（vdlssg/vvfg/vxessfg/vfsr4）
.\build.ps1 -Target engines     # 只重建引擎（MSVC + NGX SDK，vs-dlssg 在仓库根）
.\build.ps1 -Target vsxexport   # 只重建 vsxexport.dll（同时同步到 VS 自动加载目录）
.\build.ps1 -Target ffmpeg      # 重建 prefix 下的 FFmpeg（PR #24316，很慢）
.\build.ps1 -Target vs          # 重建 vs-build82（R82 + 驻留补丁，很慢）
.\build.ps1 -Target mpv -Clean  # 删 build-interop 后全量配置重建
.\build.ps1 -Target mpv -DryRun # 只打印要执行的真实命令
```

- `-NoSync` 只编译不发包；`-Jobs N` 改 ninja 并行度（默认 8）。
- **跑之前先关掉正在播放的 mpv**，否则复制 `mpv.exe`/`libmpv-2.dll` 会失败（脚本会给红字提示）。
- 同步规则：mpv → 包根；vsxexport → `vs-plugins/` 与 `Lib/site-packages/vapoursynth/plugins/`（自动加载）；
  引擎 → `vs-plugins/`，`dlss45|vfg|xessfg|fsr4` 目录用 robocopy `/MIR` 镜像。
- 引擎源码不在本目录：`E:\code\dlssg-vfi\vs-dlssg`（`src\build.bat`，MSVC x64 + `ngxsdk` + CUDA 13.2）。
- 旧的编号脚本（`01`–`99`）仍可用；`env.sh` 的 `ROOT` 已改成按脚本位置推导，脚本里的硬编码旧路径也已批量更新。

请勿在本文件里维护规则副本，改规则请改 `AGENTS.md`。
