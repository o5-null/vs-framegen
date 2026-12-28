# vs-framegen 0.6.0 (c623c89)

2026-12-28

本版是 `v0.5.0` 之后的功能发行，源码提交范围 `v0.5.0..c623c89`，本仓库 26 个提交（含文档与构建脚本）。
安装与用法见 <https://github.com/o5-null/vs-framegen/blob/main/docs/install.md>。

> 本版起 FlyHigh / LSFG 随附件分发（`vflyhigh.dll` / `vlsfg.dll` 与 `flyhigh\` / `lsfg\` 引擎包）；
> 0.5.0 附件不含这两个引擎。

## 本次更新

### LSFG（新增引擎）

- 新增 LSFG 4.0 官方 lsfg-vk SPIR-V 管线，保留 MAKO 回退（`311f40e`）；4.0 接入 GPU 驻留路径
  （`baf2021`）。
- LSFG 3.1 CPU 路径新增 GPU YUV420P8 转换与 look-ahead prefetch，输出与 CPU 路径逐字节一致
  （`8a79173`）。
- mpv/test 模板改为直连 VS 插件并暴露全部 `vlsfg` 选项（`129f165`）；新增 3.1（perf+fp16）与
  4.0（fp16）快速预设（`01d8d10`）。
- 修复 GPU 驻留路径 seek 后重建滤镜时的 `cuImportExternalMemory(lsfg buffer):
  CUDA_ERROR_OPERATING_SYSTEM`（304）：CUDA 导入与主上下文改为 session 级（`BufferImport`），
  各 Stage 借用、`shutdown()` 中先于 Vulkan 显存释放（`8e8a47d`）。3.1 / 4.0 连续 3 次 seek 重建
  均 0 failed。
- 性能实测（1080p/4K YUV、1080p RGBS、multi 2–8、GPU 驻留 vs CPU）见
  `docs/lsfg-3.1-4.0-perf-2026-12-27.md`（`128ec56` `baf2021` `11625df`）。

### FlyHigh（新增引擎）

- 修复会话重建或 `VSFG_KEEP=0` 释放时 `FreeLibrary` 与 wgpu-hal WGL 后台线程
  `DestroyWindow → wnd_proc → DefWindowProcA` 竞争导致的崩溃（`0xc0000005` / `0xc000041d`，
  `c0e17fa`）：DLL 改为进程生命周期内保持加载。
- 测试矩阵（multi 2–8、RGBS/YUV 输入、参数组合、尾部 hold）见
  `docs/vsfg-flyhigh-lsfg-test-anr-flow-2026-12-28.md`。
- 说明：`--hr-seek=default` 下大跨度精确 seek 的首帧等待来自 mpv 把关键帧到目标时间之间的帧全部
  送进滤镜链，非 FlyHigh 初始化问题，可用 `--hr-seek=no` 规避（记录在
  `docs/vsfg-flyhigh-crash-hrseek-2026-12-28.md`）。

### ANR 光流

- 修复无宿主 mv 时内置 NVOF 永不执行（播种死锁）、未注册 global flow buffer 时
  `nvOFExecuteD3D12` 返回 `INVALID_PTR`、以及 `Upsampler` 行插值 `int32_t` 溢出（`8a8bf15`）。
  默认路径从零场（27.05 dB）提升到 **29.58 dB**（16/16 胜 blend），带 DIS mv 保持 29.91 dB。
- 新增原生 CUDA 金字塔 CLG 稠密光流（`4aebc0b`）：动态加载 `nvcuda.dll` 驱动 API、运行期加载
  同目录 `cuda_flow_kernels.cubin`，不依赖 NVOF / OpenCV / 外部运行时。默认 `fast` 预设
  **29.90 dB**、1080p RGBS 约 22.6 ms/对（`balanced`/`high` 及 `VDLSSG_ANR_FLOW_PARAMS` 可调）。
- 新增 `anr_flow` 滤镜参数（仅 `vanr`，`b7a26ef`）：`nvof`（默认）/ `cuda` / `off`，非法值报错。
  解析优先级：脚本参数 > `VDLSSG_ANR_FLOW` > 旧 `VDLSSG_ANR_NVOF=0` > 默认 `nvof`；会话复用
  会比较解析后的光流来源，避免同形状不同参数误共用。默认仍走 NVOF，CUDA 为显式可选项。
- 质量基准与根因记录见 `docs/vsfg-quality-anr-flow-check-2026-12-28.md`、
  `docs/native-cuda-flow-2026-12-28.md`。

### XeSS-FG `xemfg` provider

- 新增 `provider="xemfg"`（MFGUnlocker XeSS-FG provider，`b8319eb`），支持 2–6×（`fb9be94`），
  修复 2× 抑制。
- 新增 `xemfg_*` 选项（`9eab668`）：`xemfg_model`、`xemfg_tensor_cores`、
  `xemfg_tensor_cores_mask`、`xemfg_scene_change_threshold`、`xemfg_hdr10_flag`、
  `xemfg_output_ring`（默认值与取值见 `docs/install.md` 参数表与
  `vs-fg/docs/xemfg-provider-evaluation.md`）。
- 附件 `xessfg\RTXMFG-XeSS\` 提供 `MFGUnlocker.dll` / `libxell.dll` / `libxess_fg.dll` 运行库。

### 模板、构建与文档

- `vs-fg/mpv/VSFG_*.vpy` 改为直连 VapourSynth 插件，覆盖 DLSSG / XESSFG / VFG / FSR4，并新增
  ANR / FLYHIGH / LSFG 模板；`test/` 同步改名（`176ee7a` `129f165`）。
- `mpv_playkit_build.py` 简化到 `d|x|h` 入口，去掉 archive/pack/release 动作（`5b40c31`）；
  新增 `--interop` / `--mpv-source` / `--vsfg-source` / `--stage-dir` 与交互式来源/输出去向选择
  （`ff72437`）。
- `vk-interop/02-ffmpeg.sh` 更新 fetch + rebase `origin/master`（`39deb4f`）。
- 文档：同步七引擎术语与安装参数表（`c0ea497`）、模板改名引用与默认 provider `sm86`/`xemfg`
  措辞（`ab36f1f`）；新增 12-28 测试、质量与修复记录。

## 附件

| 资产 | 体积 | sha256 |
|---|---|---|
| `vs-framegen-0.6.0.zip` | 412,854,216 B（393.7 MB） | `8824d4e1afa4666958b45628c62394a60dd8b43e0c13b928b8d6227bf6bd8711` |

附件布局：`vs-plugins\` 下八个 DLL（`vdlssg` / `vxessfg` / `vvfg` / `vfsr4` / `vanr` / `vanrvk` /
`vflyhigh` / `vlsfg`）、三个 CUDA cubin（`dlssg_kernels.cubin` / `vsgpu_kernels.cubin` /
`cuda_flow_kernels.cubin`）与七个引擎包（`dlss45\`、`xessfg\`、`vfg\`、`fsr4\`、`anr\`、
`flyhigh\`、`lsfg\`）同级；`xessfg\` 内新增 `RTXMFG-XeSS\`。三个 cubin 必须与 DLL 同目录：
`dlssg_kernels.cubin` 供 `vdlssg` / `vxessfg` GPU 驻留路径，`vsgpu_kernels.cubin` 供 `vvfg` /
`vlsfg` GPU 驻留路径，`cuda_flow_kernels.cubin` 供 `vanr` 的 `anr_flow="cuda"`（0.5.0 附件未带
cubin，本版补齐）。

`flyhigh\` 含 `flyhigh.dll` / `dxcompiler.dll` / `dxil.dll` / `models\`（不含机器相关的
`tune_cache\`）；`lsfg\` 含 `lsfg-vk.dll` / `Lossless.dll`（来自 Steam Lossless Scaling）。
打包时排除了 `vs-fg\bin\<引擎>\<引擎>\` 的重复嵌套副本、`*.log`、`fsr4\shader_cache`、
`dlss45\dlssg_sm86\rr`。

## 构建来源

`vs-fg\src\build.bat`（MSVC x64，`/DFG_RESIDENT_BUILD`），CUDA v13.2，sm_86 cubin；
`vdlssg` / `vxessfg` 共用 `dlssg_kernels.cubin`，`vvfg` / `vlsfg` 共用 `vsgpu_kernels.cubin`，
`vanr` 使用 `cuda_flow_kernels.cubin`；`dlss45\dlssg_sm86.ini` 仍为 `MaxGeneratedFrames=5`
（6× 上限）。

## 验证

- `vs-fg\test\all_engines.py`（R74，1080p）：dlss / xess / vfg / flyhigh 各 16 帧、fsr4 8 帧，
  `5 of 5 engines ok`。
- `vspipe -p vs-fg\test\VSFG_ANR.vpy NUL` 退出码 0；`vspipe -p vs-fg\test\VSFG_LSFG.vpy NUL`
  退出码 0（8 帧）。
- FlyHigh / LSFG 测试矩阵、ANR 质量基准（默认 NVOF 29.58 dB / CUDA 29.90 dB / DIS mv 29.91 dB）、
  LSFG GPU 驻留 seek 重建 3 次均 0 failed，见 `docs/` 下 12-28 记录。
- 增量构建 `vs-fg\src\build.bat`：`ninja: no work to do`。

## 已知问题

- FlyHigh / LSFG 引擎包已随附件提供；FlyHigh 模型权重为 CC BY-NC 4.0（仅非商用），
  `lsfg\` 的 `lsfg-vk.dll` / `Lossless.dll` 来自 Steam Lossless Scaling，再分发/商用请自行确认授权。
- `lsfg\` 不含 `libvkd3d-shader-1.dll`：4.0 官方 lsfg-vk 管线不需要；仅在旧 `lsfg-vk.dll`
  走 MAKO 回退时需要，按需自备或用 `lsfg_vkd3d` 指定。
- `vanrvk` 仍无内置 NVOF / 无 mv 回退；`anr_flow` 仅 `vanr` 支持。
- `vfsr4` 在本机 19 组质量基准为 19.0–19.2 dB（0/19 胜 blend），尚未深入排查（见
  `docs/vsfg-quality-anr-flow-check-2026-12-28.md` 附带发现）。
- `vs-fg\src\engines\ngx\dlssg_gpu.cpp` 仍是每个 Stage 导入/销毁 session 驻留 buffer；若
  dlssg GPU 驻留路径在 seek 重建出现同样的 304，可参照 LSFG 修复提升到 session 作用域（本次未改）。
- 大跨度 `--hr-seek=default` 精确 seek 的首帧等待随引擎单帧耗时增长（mpv 行为），可用
  `--hr-seek=no` 规避。
- `xemfg` 依赖 `xessfg\RTXMFG-XeSS\`（本版已随附件提供）；MFGUnlocker / XeSS 运行库再分发请
  遵守各自许可。
