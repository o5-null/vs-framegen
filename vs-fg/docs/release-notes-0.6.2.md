# vs-framegen 0.6.2 (5e760cf)

2027-01-02

本版是 `v0.6.1` 之后的功能与性能发行，源码提交范围 `v0.6.1..5e760cf`，本仓库 26 个提交
（含文档、测试与性能记录）。
安装与用法见 <https://github.com/o5-null/vs-framegen/blob/main/docs/install.md>。

## 本次更新

### XeSS-FG 默认切换到 `xemfg`

- **XeSS-FG 默认 provider 改为 `xemfg`**（`ddb51a4`）：`vxessfg` 未指定 `provider` 时默认走
  MFGUnlocker 的 XeSS-FG 路由，支持 2–6×；显式 `provider="sm86"` 仍保留原厂 sm86 代理
  2–4×。`xemfg_*` 选项仅在 `xemfg` provider 下有效，模板与 k7sfunc 侧已同步默认值与
  上限（4× / 6×）。
- **更新 `MFGUnlocker.dll`**：`xessfg\RTXMFG-XeSS\MFGUnlocker.dll` 更新为本地构建的
  1.8.1 分叉（含 XeMfg SetOption ABI），发布前已移除临时计时探针并重建。
- **XeMfg GPU 驻留路径修复与优化**：
  - `040042c` 按批连续状态调度（`continuation` / `chainedPair` / `seed` 三态），消除每帧
    reset seed：修复前每对执行 5 次完整 batch，且 slot>=2 续用会产生重复帧；修复后 1080p
    multi=5 由约 27 fps 提升到约 380 fps，4K 平均耗时由约 95 ms 降到约 6.87 ms，输出与
    基线及 40 帧乱序请求逐帧哈希一致。
  - `5e760cf` 热路径优化：共享 fence 改为 `D3D12_FENCE_FLAG_SHARED` 并统一严格递增的
    fence 值（`outSignal` / `nextFenceValue`）；异步 pass2 在 slot 0/1 间交替；
    continuation 快速路径、按需惰性颜色导入、对级场景度量缓存、`providerReportsSuppression`
    门控。1080p 默认阈值（走 measure 路径）单帧端到端 mean 约
    `1.76/1.90/1.71 → 1.34/1.38/1.39 ms`、median 约 `1.58/1.67/1.54 → 1.11/1.16/1.15 ms`，
    p95 约 `5.00/5.30/4.89 → 4.29/4.12/4.40 ms`；`--scene 0 --duplicate 0` 无度量路径 mean 约 -14%、median 约 -22%。
    1080p 默认阈值、`--scene 0 --duplicate 0` 与 4K 的 sha256 对拍均 `same=True diff=0 n=40`；
    4K 因单帧 GPU/搬运成本占比高，无显著收益。
    实现与验证见 `docs\vxessfg-xemfg-resident-perf-2026-12-31.md` 与
    `docs\vxessfg-xemfg-resident-perf-2027-01-01.md`。
- **`mfg` provider 修复**（`ee84994`）：`mfg` 不读取 sm86 preset INI，其 pinned preset
  恒为 0（unknown）；第二次 `acquire()`（如 mpv seek 后）不再误拒绝脚本传入的
  `preset=a`。

### LSFG

- **删除 MAKO 回退**（`ddb51a4`）：LSFG 4.0 只使用 `lsfg-vk.dll` 中的官方 4.0 shaders；
  缺失时直接报错 `lsfg_model=4.0 needs the official 4.0 shaders in lsfg-vk.dll`，不再回退
  `Lossless.dll` 的 MAKO provider。删除 `lsfg_lossless_dll`、`lsfg_vkd3d`、`lsfg_cache_dir`
  三个参数及内部 MAKO 管线源码；附件也不再包含 `lsfg\Lossless.dll`。
- **新增 `lsfg_crop`**（`7049c8e`）：`lsfg_crop = "left,top,right,bottom"`（也支持环境变量
  `VFG_LSFG_CROP`）指定黑边像素，插帧前按边缘像素填充输入，输出时把黑边区域重新遮回，
  避免黑边参与光流/生成导致画面扭曲。

### GPU 帧链与切镜

- **GPU 帧链统一到 vpy 层**（`7774dab`、`b7393ed`）：插帧引擎不再接收 resident /
  interop 控制参数，GPU 帧链和互操作宿主探测统一由 vpy 层的 `VPY_GPU_CHAIN` 环境完成；
  仓库内 resident 模板进一步显式检查 GPU 帧环境。
- **切镜检测缓存与回退判据**（`82839fe`）：CPU 路径新增 pair 级 `SceneMeasureCache`
  （同一对源帧在多 slot、cadence 复测和 cutEnd 复测中只测量一次）；`corr/mae` 回退切镜
  增加孤立峰确认（相邻两对的 mae 均 `< 0.5 ×` 当前 mae），降低误报；hold 帧改为共享
  源帧平面零拷贝。配套 GPU 检测节点合并与 k7sfunc 模板更新见对应仓库提交。

### 测试与文档

- 统一测试框架 `bench` 的吞吐测试新增批量计划、`--env` 覆盖与 `--repeat` 重复采样
  （`7143135`）；新增版本性能账本 `docs`（`eb0532b`）。
- 新增 LSFG 黑边裁切、切镜卡顿修复、XeMfg 驻留性能与 seek 卡顿分析等记录。

## 验证

- **全量构建**：`vs-fg\src\build.bat`（全目标）成功，98 个目标完成；随后
  `build.bat vdlssg vxessfg vlsfg` 返回 `ninja: no work to do`，八个发布 DLL 均为当前
  源码构建产物。
- **VapourSynth 无头用例**：`pytest test\suite\cases\test_10_vs_headless.py -q`
  5 passed。
- **运行时冒烟**（合成 RGBS 源，`vs-fg\bin`）：
  - `vlsfg` 4.0 输出 8 帧正常，生成帧非拷贝（`repeats=[7]`，
    `odd_diffs=[0.0091, 0.0091, 0.009]`）；
  - `vxessfg` 不传 provider：日志
    `[vdlssg] NGX: feature created (provider=xemfg)`、`xemfg: activated MFGUnlocker.dll
    (maxGenerated=5)`，输出 8 帧正常，`repeats=[7]`，`odd_diffs=[0.0079, 0.0081, 0.0081]`。
- **正确性/性能**：XeMfg 驻留路径 1080p 默认阈值、`--scene 0 --duplicate 0`、4K 均
  `same=True diff=0 n=40`；批连续性修复后 40 帧乱序/跳跃请求与顺序请求逐帧哈希一致；
  性能数字与平台配置见 `docs\vxessfg-xemfg-resident-perf-2027-01-01.md`。
- **附件校验**：`vs-framegen-0.6.2.zip` 共 163 个条目（0.6.1 为 164，减少
  `lsfg/Lossless.dll`），`testzip()` 通过；8 个 DLL、2 个重新生成的 cubin
  （`dlssg_kernels.cubin` / `vsgpu_kernels.cubin`）与更新的 `MFGUnlocker.dll` 内容哈希
  与当前 `vs-fg\bin` 一致；其余 96 个文件（含引擎包、`.keep`、`cuda_flow_kernels.cubin`）
  与 0.6.1 逐字节相同。

## 附件

| 资产 | 体积 | sha256 |
|---|---|---|
| `vs-framegen-0.6.2.zip` | 410,918,864 B（391.9 MB） | `5aae2d2f6b7b06528df2f8a18eedc16121e032daf6852793fec1aded68e732e3` |

附件布局与 0.6.1 相同：`vs-plugins\` 下八个 DLL（`vdlssg` / `vxessfg` / `vvfg` /
`vfsr4` / `vanr` / `vanrvk` / `vflyhigh` / `vlsfg`）、三个 CUDA cubin
（`dlssg_kernels.cubin` / `vsgpu_kernels.cubin` / `cuda_flow_kernels.cubin`）与七个
引擎包（`dlss45\`、`xessfg\`、`vfg\`、`fsr4\`、`anr\`、`flyhigh\`、`lsfg\`）同级。
本版八个 DLL 全部重新构建，`dlssg_kernels.cubin` 与 `vsgpu_kernels.cubin` 重新生成，
`xessfg\RTXMFG-XeSS\MFGUnlocker.dll` 更新，`lsfg\Lossless.dll` 已移除，其余引擎文件不变。

## 构建来源

`vs-fg\src\build.bat`（MSVC x64，`/DFG_RESIDENT_BUILD`），CUDA v13.2，sm_86 cubin；
VapourSynth R82 头（仓库 `.venv`）；`vdlssg` / `vxessfg` 共用 `dlssg_kernels.cubin`，
`vvfg` / `vlsfg` 共用 `vsgpu_kernels.cubin`，`vanr` 使用 `cuda_flow_kernels.cubin`。
`MFGUnlocker.dll` 由本地 `repos\MFG-Unlocker-build\build_local.cmd` 从本地分叉源码构建
（版本 1.8.1，`MFG_UNLOCK_BUILD_SINGLE_MODULE=ON`、`MFG_UNLOCK_XESS=ON`，发布前已清理
临时探针）。

## 已知问题

- **LSFG 4.0 需要官方 4.0 shaders**：不再提供 Lossless.dll / MAKO 回退；若
  `lsfg-vk.dll` 不包含官方 4.0 SPIR-V shaders，`lsfg_model=4.0` 会直接报错。
- **`vdlssg` + `VDLSSG_PROVIDER=mfg` 在 `--no-download` 测试路径下可能访问冲突**：该现象
  在 0.6.1 基线构建中已存在，并非本版引入；`vdlssg` 默认 `sm86` 的 GPU 驻留路径正常。
- **XeMfg 驻留路径收益集中在 1080p**：4K 下单帧 GPU 与搬运成本占比高，本版优化未带来
  可测的 4K 改善。
- 其余已知问题与 0.6.0 相同（FlyHigh 模型权重 CC BY-NC 4.0 仅非商用、LSFG 来自 Steam
  Lossless Scaling、`vfsr4` 画质、`vanrvk` 无内置光流、大跨度 `hr-seek` 首帧等待等，详见
  `vs-fg/docs/release-notes-0.6.0.md`）。
