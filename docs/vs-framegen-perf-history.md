# vs-framegen 各版本性能数据（统一台账）

本文件是 `vs-framegen`（`vs-fg`）各发布版本性能数据的唯一汇总入口。每次发版或有
性能相关提交后，在此追加记录；细节实验过程留在对应 `docs\*-YYYY-MM-DD.md`，这里只保留
可比较的标准数字、测试条件、DLL 指纹和原始结果目录。

> 定位：版本间性能回归/提升的权威对照表。
> 测试工具：`bench\vfi.py`（用法见 `bench\VFI_BENCH.md`）。
> 主线口径：dev 包 / CPU 驻留 / plugin 端到端；实验性 GPU 驻留（resident）结果单独记录，不进本表。

## 记录规则

1. **只写实测数字**，来源必须是 `bench\vfi.py`（或明确标注的 `perf_ab.py` / 微基准）输出；
   未测项写 `—`，不得估算或沿用旧数据。
2. **每组版本必须带齐**：版本 tag + commit、发布日期、被测 DLL 的 SHA-256 与大小（字节）、
   分辨率/倍率/路径/格式、采样口径、原始结果目录。新旧版 DLL 来源必须可复核。
3. **稳态口径**：理论吞吐用 `throughput --mode theory`（默认 `--steady-seconds` 长跑，
   每 100ms 采样累计输出帧数，按连续两个 1s 窗口帧率差 ≤8% 判定稳态起点），记录
   `steady_out_fps`、`ms_per_pair`、`warmup_s/warmup_frames`、`samples_n`、`settled=true`；
   未收敛（`settled=false`）必须注明，不得进入版本结论。
4. **新版本回测优先用 batch 计划**（`bench\plans\vfg-release-ab.json`），一次跑完
   1080p/4K × m2/m5 × yuv8/yuv10，自动生成 `artifacts\compare.md`；mpv 实际吞吐另用
   `bench\plans\vfg-mpv-dev-cadence.json` 并注明 `--env`（见「mpv 实际口径注意事项」）。
5. **历史记录不删除**：新数据覆盖旧结论时新增一节说明，并在旧行标注「已被 vX 取代」。
6. **不建议跨硬件/驱动/系统版本直接比较**：本台账默认环境是 RTX 3080 10GB（sm_86）+ Windows +
   VapourSynth R82（`.venv`）。换 GPU/驱动后需重新建基线。

## 版本总览（vs-framegen tags）

| 版本 | 日期 | commit | 关键性能变化 | 标准台账数据 |
|---|---|---|---|---|
| v0.1.0–v0.3.0 | 2026-11-19–12-03 | — | 早期版本；0.3.0 在 0.4.0 文档中作为对照出现 | 无统一口径记录 |
| v0.4.0 | 2026-12-14 | `7cd3465` | VFG 驻留路径优化；但 DLSSG `MaxGeneratedFrames` 3→上限退回 4×，4K 2× mpv 端到端退化 15–30% | 分散记录（旧口径）：`docs\vsfg-0.4.0-4k-perf-2026-12-14.md` |
| v0.4.1 | 2026-12-14 | `91de66a` | 修复 VFG resident Section 句柄泄漏；发布时 GPU 有 91% 外部负载，未做 A/B | 无干净负载数据 |
| v0.4.2 | 2026-12-15 | `82577ba` | 修复源帧引用泄漏与 resident import borrow（4K YUV 每对约 9.4MB 泄漏） | 无统一吞吐记录 |
| v0.5.0 | 2026-12-21 | `a5d11e2` | AVX2 YUV420 8-bit 上传/回读；新增 FlyHigh/LSFG（附件不含）；统一逐引擎基准脚本 | 旧口径：`docs\vs-fg-engine-bench-2026-12-20.md`（12-20 工作区构建，非 tag 实测） |
| v0.6.0 | 2026-12-28 | `2f77a3b` | 0.6.1 的标准对照基线（本次用发布 DLL 回测） | **有**：下文「0.6.0 → 0.6.1」 |
| v0.6.1 | 2026-12-29 | `571aa66`（二进制 `4b9369d`） | VFG prefix 复用（medium 生效）+ AVX2 10-bit YUV420P 融合 pack/unpack；吞吐框架 100ms 采样与统一环境 R82 | **有**：见下 |

## v0.6.0 → v0.6.1（2026-12-29 回测）

### 测试条件与指纹

| 项 | 值 |
|---|---|
| 测试日期 | 2026-12-29 |
| GPU / 环境 | NVIDIA RTX 3080 10GB（sm_86），Windows，VapourSynth R82（`.venv`） |
| 旧版 | **vs-framegen 0.6.0**（tag `v0.6.0`，`2f77a3b`）：`vvfg.dll` 364,032 B，SHA-256 `FA5AE666E2DDC55162306CF069760850EADD3A9AA191157ECE35FE8FBBE71A51`（来自 0.6.0 发布附件） |
| 新版 | **vs-framegen 0.6.1**（tag `v0.6.1`，`571aa66`；DLL 构建自 `4b9369d`）：`vvfg.dll` 381,952 B，SHA-256 `01B77716B828A6E85F8BAF202E2D533E318A03D4FB3B421486E0828F334CCE57`（当前 `vs-fg\bin`） |
| 附件指纹 | 0.6.0 zip SHA-256 `8824d4e1afa4666958b45628c62394a60dd8b43e0c13b928b8d6227bf6bd8711`；0.6.1 zip SHA-256 `6ee8306233e925d7807c24fc7a3f74e1918eb8cdd9948688a7fcbc8512fe9e62` |
| 路径/模式 | VFG medium，CPU 路径（`--paths cpu`，`--lanes 1`） |
| 片源 | 1080p：1920×816；4K：3840×1632（注意不是 3840×2160） |
| 命令模板 | `python bench\vfi.py throughput --mode theory --paths cpu --engines vvfg --multi 5 --lanes 1 --pix <yuv8\|yuv10> --steady-seconds 8..12 --plugins-dir <vs-plugins 目录>` |
| 采样 | 100ms 采样，稳态段 `settled=true`；原始结果在 `bench\out\20261229-*` |

### 1) 理论吞吐：YUV420P8（medium，CPU，multi=5）

| 场景 | 0.6.0 ms/pair | 0.6.1 ms/pair | 每对变化 | 0.6.0 steady out fps | 0.6.1 steady out fps | 输出吞吐变化 |
|---|---:|---:|---:|---:|---:|---:|
| 1080p（1920×816）| 18.436 | 8.047 | **-56.4%（2.29×）** | 260.23 | 662.54 | **2.55×** |
| 4K（3840×1632）| 45.214 | 41.898 | **-7.3%** | 136.79 | 164.07 | **+19.9%**（越过 4K30×5=150 预算） |

来源目录：1080p `bench\out\20261229-225500_throughput_cpu-med-m5-1080-new`（新）/
`20261229-225511_throughput_cpu-med-m5-1080-old`（旧）；4K `20261229-225530_throughput_cpu-med-m5-4k-new` /
`20261229-225542_throughput_cpu-med-m5-4k-old`。

### 2) 理论吞吐：YUV420P10（medium，CPU）

| 场景 | 0.6.0 steady out fps | 0.6.1 steady out fps | 变化 | 备注 |
|---|---:|---:|---:|---|
| 1080p multi=2（不触发 prefix 复用）| 135.89 | 230.17 | **+69%** | 12s 跑，均 `settled=true` |
| 1080p multi=5 | 157.56 | 285.14 | **1.81×** | 单对 31.817 → 17.888 ms |
| 4K multi=5 | — | — | — | 本次未测（用 yuv8 观察 prefix 收益，yuv10 收益来自 10bit 转换） |

来源目录：`20261229-230913_throughput_y10-1080-m2-12s-new`（新）/
`20261229-230927_throughput_y10-1080-m2-12s-old`（旧）；
`20261229-230846_throughput_y10-1080-m5-new` / `20261229-230856_throughput_y10-1080-m5-old`。
注：8s 首轮 m2 新版曾因未收敛标 `settled=false`（结果 `20261229-230825`），不采用；12s 重跑收敛后取上表。

### 3) 10-bit 转换微基准（`VFG_TIMING`，相对 0.6.0；非 vfi-bench 口径）

| 格式/分辨率 | 指标 | 0.6.0 | 0.6.1 | 变化 |
|---|---|---:|---:|---:|
| YUV420P10 1080p | host prepare（每对，打包+上传）| 2.55 ms | 0.58 ms | -77% |
| YUV420P10 1080p | host unpack（每帧）| 1.75 ms | 0.56 ms | -68% |
| YUV420P10 1080p | stdout 墙钟 pass1 均值/中位 | 2.83 / 2.275 ms | 1.63 / 1.107 ms | -42% |
| YUV420P10 4K | host prepare | 9.3–9.6 ms | 2.47–2.68 ms | -72% |
| YUV420P10 4K | host unpack | 5.8–6.1 ms | 2.32–2.83 ms | -60% |
| YUV420P10 4K | stdout 墙钟 pass1 均值/中位 | 7.19 / 6.798 ms | 4.16 / 3.671 ms | -42% |

原理与逐位验证见 `docs\vfg-concurrency-xfer-research-2026-12-29.md` §4；prefix 复用验证见
`docs\vfg-dll-analysis-2026-12-29.md` 与 `vs-fg\docs\release-notes-0.6.1.md`。

### 4) 结论与已知限制（0.6.1）

- **prefix 复用实测收益只在 medium 档**：`1920×816` 下 medium 打印 `prefix reuse on` 且有明显收益；
  low 档因分配布局校验不符关闭复用；high 档出现 `unexpected run profile (mode=2 launches=149 expected=150)`
  自动回退全量。两者仅供 fallback 正确性，无加速。
- 4K（3840×1632）multi=5 的 164.07 out fps 已高于 4K30 fps 源 ×5 的 150 fps 预算（+9.4% 余量）。
- CPU 路径单路 `get_frame` 墙钟仍受 CPU 上传/读回限制；以上为插件/引擎侧理论吞吐。mpv 实际播放
  还含宿主/VO 开销与插件内建检测：dev 包用 `--env VVFG_CADENCE=0` 关闭内建切镜/重复检测后，
  1080p m5 单侧观察约 207 out fps，默认检测开启时明显更低（对照数据：`20261229-225904_throughput_cad0-test`；
  该观察非新旧版 A/B，记录 mpv 实际吞吐时必须注明 `--env`）。
- **mpv 实际口径注意事项**：测量 dev mpv 时必须由框架写入 `VVFG_MULTI`，且记录 `--env`；
  默认 dev 模板 `Resident=0/Mode=0`，resident 模板 `Resident=2/Mode=1`。GPU 驻留（resident）路径
  受 interop 桥限制，结果不纳入本台账主表（历史记录见 `docs\vvfg-interop-e2e-2026-12-09.md` 等）。
- **尚未解释的旧数据**：同日早前的 GPU 驻留 4K m5 测试因 `frame rate never settled in 10.4s`
  失败，未产出有效吞吐；不进本表。

## 历史资料索引（非统一口径，仅供溯源）

- `docs\vsfg-0.4.0-4k-perf-2026-12-14.md`：0.3.0 vs 0.4.0 单生成帧（±4%内）与 4K 2× mpv 端到端退化 15–30%
- `docs\vsfg-4k-6x-perf-2026-12-16.md` / `-r2.md`：2026-12-16 工作区构建 4K 6×（vvfg/vdlssg）
- `docs\vsfg-vs-cpu-4k-5x-2026-12-17.md` 与 `docs\vsfg-cpu-4k5x-nsys-bottleneck-2026-12-17.md`：
  VFG CPU 路径 4K 5× 与 nsys 瓶颈诊断（旧 R74 环境）
- `docs\vs-fg-engine-bench-2026-12-20.md`：0.5.0 时期的全引擎统一基准（旧口径）
- `docs\lsfg-3.1-4.0-perf-2026-12-27.md`：LSFG 3.1/4.0 性能实测
- `docs\vfg-concurrency-xfer-research-2026-12-29.md`、`docs\vfg-dll-analysis-2026-12-29.md`：
  0.6.1 两项 VFG 优化的原理与验证
- `bench\out\`：每次 `vfi.py` 运行的原始 `result.json` / `raw/*_samples.*` / `logs/`（按时间戳与 tag 查）

## 下次发版更新流程

1. 准备上一版 DLL 目录（从上一版 release zip 解压 `vs-plugins\`），确认本版构建已就位
   （`vs-fg\bin\vvfg.dll`），记录两边 DLL 大小与 SHA-256。
2. 跑标准对比矩阵（根据目标分辨率/格式可裁剪）：

   ```powershell
   python bench\vfi.py batch --plan bench\plans\vfg-release-ab.json --var old=<上一版 vs-plugins 目录> --var new=vs-fg\bin --tag vfg-<新版>-ab
   ```

3. 必要时补跑 mpv 实际吞吐：`--plan bench\plans\vfg-mpv-dev-cadence.json`，记录默认 / `VVFG_CADENCE=0`
   的 `steady_out_fps` 与 `samples_n`（`--var mpv_seconds=10`）。
4. 按本文格式在本文件「版本总览」新增一行，并追加一节「vX.Y.Z → vX.Y.(Z+1)」：条件表、理论吞吐表、
   微基准表（如有）、原始结果目录、结论与限制。同步更新 `vs-fg\docs\release-notes-<版本>.md` 的性能段。
5. 检查是否有旧行需要标「已被 vX 取代」；不要删除历史数据。
