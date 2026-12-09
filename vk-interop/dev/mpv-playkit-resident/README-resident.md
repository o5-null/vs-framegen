# mpv-playkit 全驻留测试包（2026.12.09）

本包是 `vk-interop` 工作区的本地测试用 mpv-playkit：mpv 直接使用本地 Vulkan/D3D11
互操作分支编译的二进制，VapourSynth 使用打过 GPU 驻留补丁的 R82，右键菜单里的 vpy
预设只保留**已实现全驻留**的 DLSS-G 与 VFG。

## 组成

| 组件 | 来源 |
| --- | --- |
| mpv | `mpv-src` 的 `interop` 分支，`v0.41.0-943-g3b1feb36b`（2026-12-09 22:11 构建） |
| FFmpeg | `ffmpeg-src` 的 `pr24316` 分支，`N-126537-g022320ebd3` |
| VapourSynth | `vs-build82`：R82 + GPU 驻留补丁（`getFrameResidency` / 平面导出） |
| vsxexport | `vs-plugin/vsxexport.dll`（2026-12-09 21:35 构建，D16 修复） |
| 引擎 | `vs-plugins/vdlssg.dll`、`vvfg.dll`（GPU 构建，`resident=2`），`vsaji` 运行时保留在 `vs-plugins/aji` |
| 配置 | 以仓库外 `dev\mpv`（mpv-playkit 2026.12.03）的配置为基准，只保留两个全驻留 vpy |

## 默认行为（开箱即用）

- `vo=gpu-next`，`gpu-api=vulkan`：interop 路径要求 VO 是 Vulkan 设备。
- `hwdec=auto-copy`：VS 链头用 `std.GPUUpLoad` 自己上传，源帧保持软件帧。
- `portable_config/vs/MEMC_DLSSG_NV.vpy`、`MEMC_VFG_NV.vpy` 的 `Resident = 2`：
  链头 `core.std.GPU` + `Upload` 一次上传、链尾不回读，GPU 帧直接交给 mpv 的 Vulkan VO。
  **上传/回读节点由 vpy 自己插**，`k7f.FRAMEGEN_VPY(..., stack=True)` 只把 `resident=2`
  交给插件；vpy 不写 `resident=` 或旧版 core 没有该函数时退回 CPU 路径。
  注意函数名是 `GPU` + `Upload`（小写 l），写成 `GPUUpLoad` 会 `hasattr` 失败。
- `Lib/site-packages/vapoursynth/plugins/vsxexport.dll` 随核心自动加载，mpv 才能在
  输出节点上挂 `vsxexport.Export`；**不要**再把它放进
  `VAPOURSYNTH_EXTRA_PLUGIN_PATH`，也不要给 vdlssg/vxessfg 设这个变量
  （autoload 会让 NGX 在初始化时崩溃，插件自己也会拒绝注册）。

## 右键菜单

右键 → 「VS 滤镜 (&F)」：

- 清空 (&C)
- 预设 补帧 DLSS-G 2-6×（DLC-vsFG）  快捷键 `*`
- 预设 补帧 VFG 2-8×（DLC-vsFG）     快捷键 `)`

「DLSS 超分 (&U)」「倍数 (&M)」「设置 (&V)」照常可用：倍数写进当前 vf 的
`user-data`，参数面板（`V` 键）改切镜/去重/模型档位等。

## 为什么只有两个 vpy

当前只有 `vdlssg`（DLSS-G）与 `vvfg`（NVIDIA VFG）完成了 GPU 驻留链路并通过
mpv interop 端到端验证；XeSS-FG / FSR4 / ANR / AJI / MVTools 预设都仍需要
CPU 回读，本包不启用它们（vpy 文件也已裁掉，避免菜单里出现点不动的项）。

`vsaji` 运行时（`vs-plugins/aji`、`Lib/site-packages/vapoursynth/plugins/vsaji.dll`）
保留在包里，但**没有**对应的预设：需要时自行写 vpy 调
`k7f.FRAMEGEN_VPY(..., engine="vaji", resident=...)`，或另行验证 vsaji 的驻留路径。

## 已知问题

- DLSS-G（NGX）在进程退出阶段偶发 AV（rc=139），12-03 旧 DLL 与 CPU 路径同样存在，
  不影响链路与出帧；看日志里的 `GPU path enabled` 与 `resident frame` 判断是否生效。
- 引擎运行时缺件时预设会在控制台报错并退回 CPU；DLSS-G 的 `dlss45`、VFG 的 `vfg`
  必须在 `vs-plugins` 下（本包已带）。
- 4K 高倍率显存吃紧：DLSS-G 6× / VFG 8× 在 10 GB 卡上不一定跑得动。
