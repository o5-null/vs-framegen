# vs-framegen 0.5.0 (a5d11e2) — 预发布

2026-12-21

本版是 `v0.4.2` 之后的**预发布（prerelease）**，源码提交范围 `v0.4.2..a5d11e2`，`vs-fg` 内 31 个提交
（合计 42 个提交，其余为文档与探针）。安装与用法见 <https://github.com/o5-null/vs-framegen/blob/main/docs/install.md>。

> 预发布说明：附件范围与 0.4.2 相同（原 6 个插件 DLL + 5 个引擎包），新增的 FlyHigh/LSFG 引擎
> 本次**不随附件分发**。本版内核重构幅度较大（`vs-fg/src` 目录重组、共享调度层、NGX MFG provider），
> 建议先在测试环境验证。

## 本次更新

### 新增：NGX `mfg` provider（MFG-Unlocker 风格，6× 多帧）（`fa77ee2` `57c25ec` `e79acc4` `154ab12` `86fca93` `5848d28` `8101511` `c6a574a` `12d1e81` `8bfc53b` `da3d6c7` `b75c189` `7f28704` `3bc02dd`）

- 新增 `provider=mfg` 的 D3D12 路径，解锁设备侧 6× 多帧生成（`e79acc4`），provider 骨架 / 会话拆分
  （`fa77ee2`、`154ab12`）。
- 新增 mfg 的 **Vulkan NGX 通道**（`86fca93`，`VDLSSG_CHANNEL=vulkan|d3d12`），并设为
  `provider=mfg` 的默认通道（`5848d28`）。
- Vulkan 通道 CPU 路径：HOST_CACHED staging 回读（`8101511`）、F16C AVX2 + 常驻行线程池的
  pack/unpack（`c6a574a`）、接受 planar YUV 帧（`12d1e81`）、下一对预取（`8bfc53b`）。
- 该通道接入共享 HostScheduler（`da3d6c7`），D3D12 通道加了 look-ahead prefetch（`b75c189`），
  RGBS/planar YUV 共享 AVX2/LUT host unpack（`7f28704`），HDR transfer curve 向量化（`3bc02dd`）。

### 重构：CPU/GPU 滤镜调度统一（`d218cb3` `70e4e04` `c358729` `44eef72` `11368ec` `5af234b` `6e46614` `fe9c906` `a4ae761` `f10a937` `149b6e8`）

- `src` 按 `common/`、`gpu/`、`engines/`、`experiments/` 分层重组（`70e4e04`）。
- 抽出共享 GPU 驻留 stage/filter 层（`c358729`），CPU/GPU 滤镜调度统一到 `fg_schedule` /
  `gpu_filter`（`d218cb3`），新增共享 CPU host scheduler 与 async slot ring（`44eef72`）。
- `vfg`、`flyhigh`、`ngx`、`anr`、`fsr4` 的 CPU 路径全部改走共享 HostScheduler
  （`5af234b` `6e46614` `fe9c906` `a4ae761` `f10a937`）；`vfg` 与 `lsfg` 共享 AVX2 RGB 行
  pack/unpack（`11368ec`）。

### 性能：AVX2 YUV420 8-bit 上传/回读（`0dca41b`）

- `perf(vs-fg): AVX2 YUV420 8-bit upload/readback paths and ffmpeg-style register packing`。

### 新引擎：FlyHigh / LSFG（`b0eed35` `4a3a34d` `845ae2e`）

- 新增 FlyHigh 与 LSFG 引擎，GPU 驻留调优（`b0eed35`）；LSFG 接入共享 `gpu_stage`/`gpu_filter`
  的 GPU 驻留路径（`4a3a34d`）；LSFG 3.1 参数接口 + LSFG 4.0 引擎与 SPIR-V 持久缓存（`845ae2e`）。
- 注：这两个新引擎**不在本次附件内**（见上「预发布说明」）。

### 构建与文档

- `build.bat` 改为 CMake + Ninja 并行增量构建（`be6a6fa`，文档 `364c7cc`）。
- `vs-fg/src/CMakeLists.txt`：`FG_NGX` 补 `engines/ngx/bridge.cpp` 与 `bridge_pipeline.cpp`；
  `sront` 目标补 `common/dispatch.cpp`（`a5d11e2`）。
- 新增统一逐引擎吞吐基准 `bench_all_engines.py` 与 1080p multi 2–6 结果（`74c847f` `37c342f`），
  4K mfg Vulkan vs sm86 基准与 nsys 瓶颈诊断（`856c2e5` `898c664`）；`fix: code quality pass`
  （`dd05bd1`）。

## 附件

| 资产 | 体积 | sha256 |
|---|---|---|
| `vs-framegen-0.5.0.zip` | 373,922,458 B（356.6 MB） | `7a772785b4f3b61d719c4ccff41ca7f35e6cf030d8c6fd3ad5a9f0f9c2dc04cb` |

附件布局与 0.4.2 相同（143 条目，条目名集合与 0.4.2 完全一致）：`vs-plugins\` 下六个 DLL
（`vdlssg` / `xessfg` / `vvfg` / `vfsr4` / `vanr` / `vanrvk`）与五个引擎包（`dlss45\`、`xessfg\`、
`vfg\`、`fsr4\`、`anr\`）同级；`dlss45\dlssg_sm86.ini` 仍为 `MaxGeneratedFrames=5`（6× 上限）。
打包时排除了 `vs-fg\bin\<引擎>\<引擎>\` 的重复嵌套副本、`*.log`、`fsr4\shader_cache`、
`dlss45\dlssg_sm86\rr`。

## 已知问题

- 本版为预发布：内核重构幅度大（`src` 重组、共享调度层、NGX MFG provider），新增的 FlyHigh/LSFG
  引擎未随附件分发。
- 其余已知问题同 0.4.2。
