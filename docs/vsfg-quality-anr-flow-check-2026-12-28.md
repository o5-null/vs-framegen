# 当前插帧质量检查与 ANR 质量问题定位（2026-12-28）

## 基准方法

- 素材：`测试数据\1080p\` 的 19 组 triplet（源帧 A=0001/0003/…/0037，GT 中点=0002/0004/…/0038，B=0003/0005/…/0039；src 为 20 个 A 帧，输出取第 2k+1 帧与 GT 比较）。
- 指标：RGB float 0–1 的 MAE 与 PSNR（dB）；`blend` 为 `0.5*(A+B)` 基线（19 帧 PSNR 27.40，ANR 有效的 16 帧子集 PSNR 27.17）。
- 统一参数：`multi=2, scene_threshold=1.0, duplicate_threshold=0.0`（关闭切镜/重复帧判定）。
- 运动矢量：`测试数据\results\dlssg_mv\mv\0001..0020.png`（`test\vd_make_mv.py` 用 OpenCV DIS 对相邻源帧求得的像素单位场，`code = px*128 + 32768`，源码解码同 `test\vd_gen_dlssg_mv.py`）。
- 测试脚本：`.scratch\anr-quality\quality.py`（未入库），结果 JSON 在 `.scratch\anr-quality\metrics_*.json`。
- 环境：`.venv` Python 3.12.10，VapourSynth R74 + imwri + numpy；GPU 驱动为 RTX 3080 10GB。

## 结果（19 组基准，除非注明）

| 引擎 | mv | 生成帧数 | MAE | PSNR (dB) | 相对 blend | 胜 blend |
|---|---|---|---|---|---|---|
| vfg | 无 / DIS | 19 | 0.008733 | 30.74 | 1.610× | 19/19 |
| xess | DIS | 19 | 0.008867 | 30.47 | 1.586× | 19/19 |
| xess | 无 | 19 | 0.009372 | 29.85 | 1.501× | 19/19 |
| dlssg | 无 / DIS | 19 | 0.00889 | 30.40 | 1.582× | 19/19 |
| lsfg | 内置 | 19 | 0.00949 | 30.03 | 1.482× | 18/19 |
| flyhigh | 内置 | 19 | 0.00942 | 29.91 | 1.493× | 19/19 |
| anr | DIS | 16 | 0.00931 | 29.91 | 1.558× | 16/16 |
| **anr（默认路径，无 mv）** | 无 | 16 | 0.01456 | **27.05** | 0.996× | 7/16 |
| fsr4 | 无 / DIS | 19 | 0.030 / 0.0326 | 19.21 / 19.02 | 0.47× / 0.43× | 0/19 |
| blend 基线 | — | 19 | 0.014063 | 27.40 | — | — |

- `vfg` 与 `dlssg` 在有/无 DIS mv 时结果一致（内部自带光流）；`xess` 接 mv 提升 +0.62 dB。
- ANR 的 `k=0,1` 为 `_DLSSGFallback=2`（抑制输出左帧）、`k=18` 为 tail hold（`_DLSSGFallback=3`），因此基准的有效生成帧是 k=2..17 共 16 帧。
- ANR feed-ahead 的 mv 对齐检验：对 DIS mv 做帧移位后，shift=0 的 29.91 dB 最优，shift=+1 为 27.93 dB、shift=-1 为 28.31 dB → 当前「mv 喂给超前一对」的取法是正确对齐的。

## ANR 质量差根因

1. **模板/面板默认路径不传 mv**：`vs-fg\mpv\VSFG_ANR.vpy`、`vs-fg\test\VSFG_ANR.vpy`、`k7sfunc\mpv\portable_config\vs\MEMC_ANR.vpy`（`k7f.FRAMEGEN_VPY engine="vanr"`）都不传 `mv=`；k7sfunc `mod_framegen.py` 的 `ANR()` 和 `mod_vpy.py` 的 vanr 选项表里也没有 mv。所以用户实际播放走的是无 mv 分支。
2. **无 mv 时本应由内置 NVOF 自算光流，但 NVOF 播种死锁，永远输出零场**：
   - `vs-fg\src\engines\anr\anr_session.cpp:651`：`bool nvofPrevValid = false;`
   - `:945`：只有 `nvofLumaPending` 为真才把 `luma(1)` 拷到 reference 槽 `luma(0)`；
   - `:957`：只有 `nvofPrevValid && !manual` 才调用 `nvof->execute()`；
   - `:976-980`：首帧 `measured=false` 的提前返回把 `nvofPrevValid`、`nvofLumaPending` 都清为 false；
   - `:986`：`nvofPrevValid = true` 在外面，只有 `measured=true` 才走得到。
   - 首帧既不会置 `nvofPrevValid`，也没有把首帧亮度过到 `luma(0)`；`nvof->execute` 永远不会被调用，零场一直沿用到每帧。
3. 结果：ANR 的 `generate` 拿到零运动场，只做前后帧叠混。实测无 mv 的 gen 与 `0.5*(A+B)` 几乎重合（gen~blend MAE 0.00087–0.00450），PSNR 27.05 与 blend 27.17 基本一致。
4. 对照：把真实 DIS mv 传给 `vanr` 后，PSNR 从 27.05 → 29.91 dB（+2.86 dB），16/16 胜 blend，已与 FlyHigh/LSFG 同一档，说明 **ANR 引擎本体和 D3D12 路径正常，缺的是运动矢量来源**。`vanrvk` 另有同类问题（`anr_vk_session.cpp:740` 无 mv 回退还要求 motionWidth，无内置 NVOF），但它不是当前默认路径。

## 修复建议（未改代码）

- **首选（小改，模板零改动即受益）**：修 `anr_session.cpp` 的 `estimateMotion` 播种：
  - 首帧在写完 `luma(1)` 后同时 `recordCopyCommon(nvof->luma(0), nvof->luma(1))`，并让 `nvofPrevValid`/`nvofLumaPending` 进入可执行状态（下一次调用 `nvofPrevValid=true` 即执行 `nvof->execute`）；
  - `manual`、跳组、execute 失败分支仍清空为零场历史；
  - 当前 `:976-980` 的「失败清状态」与「首帧播种」要分开判断，避免再死锁。
  - 改完重编 `vanr.dll`，用本基准验证无 mv 路径能否接近 29.9 dB（预期 NVOF 自算场与 DIS 场同量级，可能略低）。
- **可选**：给 `MEMC_ANR.vpy`/`VSFG_ANR.vpy` 暴露 `mv=` 接口并让 k7 生成光流，作为外接精确 mv 的路径；但优先修内置 NVOF 即可解决默认播放质量。
- **附带发现（与 ANR 无关，待单独排查）**：`vfsr4` 在本基准上仅 19.0–19.2 dB，比 blend（27.40）低约 8 dB、0/19 胜出；输出在平坦区域叠加明显高频噪点，Laplacian 平均能量约为 GT 的 3 倍。此前文档只测过 FSR4 的速度，没有质量基线；怀疑桥默认参数/输出格式链路问题，未深入。

## 修复落地（本地提交 `8a8bf15`）

> 后续：`4aebc0b` 新增原生 CUDA 光流（默认 `fast` 预设 29.90 dB），`b7a26ef` 增加 `anr_flow` 参数并把默认光流改回 NVOF（默认 29.58 dB，CUDA 可选）。

- `anr_session.cpp:932-977`：`estimateMotion` 首帧/跳组播种不再清零状态，统一置 `nvofPrevValid=true; nvofLumaPending=true`，下一帧 roll 后首次并持续执行 `nvof->execute`；仅 `nvofDisabled` 或 `manual` 才清状态；清理了残留 `diag_*` 调试日志。
- `nvof_motion.cpp`：`enableGlobalFlow` 改为 `NV_OF_FALSE`（未注册 global flow buffer 时 `nvOFExecuteD3D12` 会返回 `INVALID_PTR`）；补 `nvOFExecuteD3D12`/fence 失败日志。
- `flow/vector_field.cpp`：`Upsampler` 行插值 `int32_t` → `int64_t`，修复乘法溢出导致的近零乱场（`FG_FLOW` 共用，`vdlssg/vxessfg/sront` 尚未重编）。
- 验收（重编 `vanr.dll` 308224 B @ 18:04:27，独立复跑）：无 mv 27.05 → **29.58 dB**（MAE 0.010183，16/16 胜 blend），带 DIS mv 保持 29.91 dB 无回归；`vspipe -p test\VSFG_ANR.vpy NUL` 退出码 0。
- 遗留：`vanrvk` 仍无内置 NVOF/无 mv 回退；跳组/seek 仅代码核对与 smoke，未单独跑基准；`preparePairFrame` 的 `nvofFails`/`nvofArmed` 旧条件为死逻辑，按最小改动未动。

## 复现

```powershell
.venv\Scripts\python.exe .scratch\anr-quality\quality.py anr --tag anr_nomv --mv none
.venv\Scripts\python.exe .scratch\anr-quality\quality.py anr --tag anr_mv --mv dis
.venv\Scripts\python.exe .scratch\anr-quality\quality.py dlssg --tag dlssg_mv --mv dis
.venv\Scripts\python.exe .scratch\anr-quality\quality.py flyhigh --tag flyhigh
.venv\Scripts\python.exe .scratch\anr-quality\quality.py lsfg --tag lsfg
.venv\Scripts\python.exe .scratch\anr-quality\quality.py vfg --tag vfg_dis --mv dis
.venv\Scripts\python.exe .scratch\anr-quality\quality.py xess --tag xess_dis --mv dis
.venv\Scripts\python.exe .scratch\anr-quality\quality.py fsr4 --tag fsr4_none --mv none
```
