# 开发用播放器（dev\mpv 与 vk-interop\dev\mpv-playkit-resident）

> 从根 `AGENT.md` 拆出的详细说明。根文件只留索引表；**两份播放器互不相同，不要混用**。
> 官方 R82 宿主（playkit-pre）用 `dev\mpv\`；实验性 VK 互操作 / GPU 驻留用 `vk-interop\dev\mpv-playkit-resident\`。

本地有两份**互不相同**的测试播放器，不要混用（概要见根 `AGENT.md`「两份本地播放器」）：

## 1. `dev\mpv\` —— playkit-pre 主线 / 官方 R82 宿主

`dev\mpv\` 是根下的一次性测试播放器：`mpv-playkit-pre` 的 `vsdlssg` 档位包完整副本
（`mpv.exe`、VapourSynth R82、`Lib\site-packages\k7sfunc\`、`vs-plugins\` 下的帧生成插件与引擎包；
`PACK_INFO.json` 里 `name=vsdlssg`、`version=2026.11.28-dev-…`）。双击 `mpv.exe` 就是 portable 模式，
`~~/` 展开到 `dev\mpv\portable_config\`。它**不进 git**（`.gitignore` 用 `/dev/*` 挡掉，只保留
`dev\sync.cmd`），随时可以删掉重建：

```
mpv-playkit-build.bat dev vsdlssg    :: 装配结果直接镜像覆盖 dev\mpv（不生成压缩包）
robocopy repos\dist\mpv-playkit-pre-<版本>-windows-x64-vsdlssg dev\mpv /MIR   :: 从历史归档重建
```

`dev` 构建按 stage 内容整体覆盖 `dev\mpv`（镜像语义，上一版残留的文件会删掉），
构建期间 `dev\mpv\mpv.exe` 被占用会直接报错，先关掉播放器再跑。
这份是**官方 R82 宿主（playkit-pre 主线）**用的包：模板开头 `VPY_GPU_CHAIN.head()` 在支持时用
`std.GPUUpload` 上传一次并让整链留在 GPU 帧上，官方 R82 边界负责自动回读；插件已无 `resident`
参数，收到 CPU 帧时走 CPU 路径并打 fallback warning。

为什么不用 `测试环境\mpv-lazy`：那是上游 K7 包（Python 3.8、没有 k7sfunc 的补帧桥与 `k7f_*.lua`），
`dev\mpv` 是本仓库自维护包的布局，能直接跑 `MEMC_*.vpy` + OSD 调参。

改完代码后的刷新方式（两个来源要分开同步）：

1. **k7sfunc 工作树**（前端 `k7f_*.lua`、`script-opts\*.conf`、`vs\MEMC_*.vpy`、
   `src\k7sfunc\` → `Lib\site-packages\k7sfunc\`）：跑 `dev\sync.cmd`。
   `src\k7sfunc` 走 `/MIR`，删掉的模块会一起消失；`__pycache__` 不复制。
2. **mpv-playkit 的配置清单**（`manifests/config.yml` / `build/config.py` 改了之后），
   在 `mpv-playkit\` 目录下重算标记区：

   ```
   python -m build config --stage E:\code\dlssg-vfi\dev\mpv --pack vsdlssg
   ```

   这条会用基准 `portable_config` 重铺一遍（含 `vs\` 的裁剪），所以**先跑它再跑 `dev\sync.cmd`**，
   否则 `k7f_*.lua` 会被基准版本盖回去。

- 换 mpv 二进制、VS 插件、帧生成引擎包只能重新装配（`mpv-playkit-build.bat d` 会直接覆盖
  `dev\mpv`；从历史归档重建才手工 `robocopy ... /MIR`——这些文件不来自 k7sfunc）。
- 运行期状态在 `dev\mpv\portable_config\_cache\`：`k7f_vpypar.json`（按引擎分桶）、`k7f_multi.json`、
  各脚本的 `<脚本名>.k7f.json` 报告（后者已在 `.gitignore` 里）。
- 命令行验证脚本时用 `dev\mpv\mpv.com`（同一份程序，控制台有输出），窗口版用 `mpv.exe`。

## 2. `vk-interop\dev\mpv-playkit-resident\` —— 实验性 VK 互操作 / GPU 驻留

`E:\code\dlssg-vfi\vk-interop\dev\mpv-playkit-resident\` 是全驻留测试包（约 1.5 GB，
`PACK_INFO.json` 里 `name=mpv-playkit-resident`）：interop mpv（Vulkan/D3D11 互操作分支）
+ 带 GPU 驻留补丁的 VapourSynth R82 + 自建 FFmpeg（PR #24316）。只保留 DLSS-G 与 VFG 两个
vpy 预设（`portable_config\vs\MEMC_DLSSG_NV.vpy`、`MEMC_VFG_NV.vpy`），模板用
`VPY_GPU_CHAIN.head()` 链头 `std.GPUUpload`、链尾不回读，GPU 帧直接交给 interop mpv 的 Vulkan VO。它由
`vk-interop\build.ps1` 构建/同步（`-Target mpv|engines|vsxexport|…`），**不打 zip**，`vk-interop\dist\` 保持空。
用法与硬约束见 `vk-interop\AGENTS.md` 与 `vk-interop\agent.md`。

## 3. 两份播放器的关系

| | `dev\mpv\` | `vk-interop\dev\mpv-playkit-resident\` |
| --- | --- | --- |
| 所属仓库 | `mpv-playkit`（playkit-pre 主线） | `vk-interop`（实验互操作） |
| 更新命令 | `mpv-playkit-build.bat d vsdlssg` + `dev\sync.cmd` | `vk-interop\build.ps1`（默认 mpv；`-Target all` 全量） |
| 帧路径 | 模板链头自动上传、官方 R82 边界自动回读 | 模板链头自动上传、interop 宿主直收 GPU 帧（不回读） |
| mpv 构建 | shinchiro 官方构建（无 playkit 原生滤镜） | interop 分支自构建 |
| VS | 官方 R82 | R82 + GPU 驻留补丁（`vs-build82`） |
| 预设/脚本 | `MEMC_ANR/DLSSG/FSR4/VFG/XESSFG/MVT_LQ` | 只 `MEMC_DLSSG_NV` / `MEMC_VFG_NV` |
