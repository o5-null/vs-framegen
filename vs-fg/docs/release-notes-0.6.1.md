# vs-framegen 0.6.1 (4b9369d)

2026-12-29

本版是 `v0.6.0` 之后的性能优化发行，源码提交范围 `v0.6.0..4b9369d`，本仓库 7 个提交（含文档、测试框架与构建环境）。
安装与用法见 <https://github.com/o5-null/vs-framegen/blob/main/docs/install.md>。

## 本次更新

### VFG 性能优化

- **新增跨 in-between 的 prefix 复用**（`2693392`）：同一帧对的 `index>=2` 中间帧复用
  `index=1` 已算好的时间无关 prefix，跳过重复的 prefix kernel 与两次输入上传；low/medium 档
  在 prefix 结束处把被 tail 覆盖的 scratch 区间快照到 shadow，复用帧先 DtoD 还原再跑 tail。
  首次稳态全量运行会校验 kernel launch/上传/边界/尾部序列，任何不匹配自动关闭该 effect 的复用并
  回退全量运行（fail-safe）。输出与全量运行逐字节一致；`VFG_REUSE=0` 可关闭复用。
  实现见 `vs-fg\src\engines\vfg\vfg_reuse.cpp`、`vfg_session.cpp`、`vfg_plugin_pin.cpp`，
  原理与验证见 `docs\vfg-dll-analysis-2026-12-29.md`。
- **AVX2 10-bit YUV420P 融合打包/解包**（`fddd613`）：CPU 路径的 YUV420P10 → 打包 `R10G10B10A2`
  和打包 → YUV420P10 走 AVX2 融合转换，统一了 8/10-bit 的行转换模板，避免临时 RGB 缓冲与额外
  内存遍历；SDR 走无曲线入口，PQ/HLG 语义不变。
  实现见 `vs-fg\src\common\yuv_pack420.h`、`yuv_matrix.h`、`vfg_session.cpp`，
  数据与逐位验证见 `docs\vfg-concurrency-xfer-research-2026-12-29.md` §4。

性能实测（RTX 3080，VapourSynth R82，`bench\vfi-bench` 理论吞吐；`multi=5`，100 ms 采样，
10 s 窗口取稳态段；旧版为本仓库 0.6.0 发布 DLL，新版为 2026-12-29 构建）：

| 场景（VFG medium，CPU 路径） | 0.6.0 | 0.6.1 | 变化 |
| --- | --- | --- | --- |
| 1080p（1920×816）multi=5 单对耗时 | 18.436 ms | 8.047 ms | -56.4%（2.29×） |
| 1080p multi=5 稳态输出 | 260.23 out fps | 662.54 out fps | 2.55× |
| 4K（3840×1632）multi=5 单对耗时 | 45.214 ms | 41.898 ms | -7.3% |
| 4K multi=5 稳态输出 | 136.79 out fps | 164.07 out fps | +19.9%（超过 4K30×5 所需 150） |

10-bit 转换性能（合成源，medium，`VFG_TIMING` 热稳态；相对 0.6.0）：

| 格式/分辨率 | 指标 | 0.6.0 | 0.6.1 | 变化 |
| --- | --- | --- | --- | --- |
| YUV420P10 1080p | host prepare（每对，含打包+上传） | 2.55 ms | 0.58 ms | -77% |
| YUV420P10 1080p | host unpack（每帧） | 1.75 ms | 0.56 ms | -68% |
| YUV420P10 1080p | stdout 墙钟 pass1 均值/中位 | 2.83 / 2.275 ms | 1.63 / 1.107 ms | -42% |
| YUV420P10 4K | host prepare | 9.3–9.6 ms | 2.47–2.68 ms | -72% |
| YUV420P10 4K | host unpack | 5.8–6.1 ms | 2.32–2.83 ms | -60% |
| YUV420P10 4K | stdout 墙钟 pass1 均值/中位 | 7.19 / 6.798 ms | 4.16 / 3.671 ms | -42% |

`vfi-bench` YUV420P10 1080p CPU 稳态补充：`multi=2`（不触发 prefix 复用）旧版 135.89 →
新版 230.17 out fps（+69%）；`multi=5` 旧版 157.56 → 新版 285.14 out fps（1.81×），单对
31.817 → 17.888 ms。

### 测试框架

- 新增统一测试框架 `bench\vfi.py`（`1aeea25`）：吞吐（理论 / mpv 实际）、插帧质量、准确度、
  基准测试等组件统一入口，文档见 `bench\VFI_BENCH.md`。
- 吞吐统计加入 100 ms 输出帧采样（`4b9369d`）：每个用例保留完整时间采样，输出预热段与稳态段
  各自的时间、帧数、out fps（`warmup_s` / `steady_s` / `steady_out_fps`），不再只看整段平均；
  理论吞吐与 mpv 实际吞吐口径一致（`c267030` 明确去冷启动预热与各组件口径）。

### 构建与文档

- 测试/构建环境统一到 VapourSynth R82（`84f20b2`）：`.venv` 改为 `vapoursynth==82`（API 4.3），
  停用 R74；`vs-fg\src\build.bat` 默认 `VS_INCLUDE` 指向仓库内 `.venv` 头文件。
- 新增 VFG 并发与 CPU 传输研究记录 `docs\vfg-concurrency-xfer-research-2026-12-29.md`、
  VFG DLL 运行原理与 prefix 复用研究 `docs\vfg-dll-analysis-2026-12-29.md`。

## 验证

- prefix 复用逐帧 blake2b 哈希与全量运行比对全部 `diffs=0`：low 1080p multi6 N3（18 帧）、
  medium 1080p multi6 N4/N8（24/48 帧）、medium 720p multi4 N3（12 帧）、medium 4K multi4 N3
  （12 帧）、high 1080p multi6 N4（24 帧）、medium 1080p lanes=2 multi6 N4（24 帧）。
- YUV420P10 逐位一致：322×182 非常规对齐源（limited BT.709、full-range BT.601、HDR 属性）
  multi=2 各 12 输出帧哈希与基线完全一致；`reuse=0/1` 均一致。
- 本版附件 `vs-framegen-0.6.1.zip` 共 164 个条目，与 0.6.0 附件条目名完全一致，CRC 校验通过，
  97 个非 DLL 附件文件（引擎包/cubin 等）内容哈希与 0.6.0 完全相同。

## 附件

| 资产 | 体积 | sha256 |
|---|---|---|
| `vs-framegen-0.6.1.zip` | 412,869,808 B（393.7 MB） | `6ee8306233e925d7807c24fc7a3f74e1918eb8cdd9948688a7fcbc8512fe9e62` |

附件布局与 0.6.0 相同：`vs-plugins\` 下八个 DLL（`vdlssg` / `vxessfg` / `vvfg` / `vfsr4` /
`vanr` / `vanrvk` / `vflyhigh` / `vlsfg`）、三个 CUDA cubin（`dlssg_kernels.cubin` /
`vsgpu_kernels.cubin` / `cuda_flow_kernels.cubin`）与七个引擎包（`dlss45\`、`xessfg\`、`vfg\`、
`fsr4\`、`anr\`、`flyhigh\`、`lsfg\`）同级。本版八个 DLL 全部重新构建；引擎包内容未变。

## 构建来源

`vs-fg\src\build.bat`（MSVC x64，`/DFG_RESIDENT_BUILD`），CUDA v13.2，sm_86 cubin；
VapourSynth R82 头（仓库 `.venv`）；`vdlssg` / `vxessfg` 共用 `dlssg_kernels.cubin`，`vvfg` /
`vlsfg` 共用 `vsgpu_kernels.cubin`，`vanr` 使用 `cuda_flow_kernels.cubin`；
`dlss45\dlssg_sm86.ini` 仍为 `MaxGeneratedFrames=5`（6× 上限）。

## 已知问题

- **prefix 复用目前仅在 medium 档获得实测收益**：`1920×816` 测试片下 medium 正常启用并打印
  `prefix reuse on`；low 档在该分辨率因分配布局校验不符关闭复用（`1920×1080` 标准布局已通过
  端到端验证）；high 档在该片源下出现 `unexpected run profile (mode=2 launches=149 expected=150)`
  自动回退全量运行，high 档暂无复用收益。以上情况均只打印 warning 并回退全量，不影响输出正确性。
- CPU 路径单路 `get_frame` 墙钟仍主要受 CPU 上传/回读与宿主输出链路限制，上述稳态数据为引擎
  侧理论吞吐；mpv 实际播放数字另见 `bench\` 测试记录。
- 其余已知问题与 0.6.0 相同（FlyHigh 模型权重 CC BY-NC 4.0 仅非商用、LSFG 来自 Steam
  Lossless Scaling、`vfsr4` 画质、`vanrvk` 无内置光流、大跨度 `hr-seek` 首帧等待等，详见
  `vs-fg/docs/release-notes-0.6.0.md`）。
