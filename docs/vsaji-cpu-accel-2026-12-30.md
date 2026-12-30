# vsaji CPU 上传/下载加速与默认 CUDA 后端

日期：2026-12-30

## 背景

`vsaji` 的 CPU 帧路径此前逐帧同步：把 NV12/P010 拆成 Y 与交织 CbCr 写入**可分页** `std::vector`，
再用同步 `cuMemcpy2D` 拷贝；下载同样先同步拷贝到可分页内存再拆分。每帧约 2–4 ms 花在打包、
拷贝与回读上，且与 GPU 推理完全串行。本次把 `vs-fg`（vs-framegen）已成熟的 CPU 上传/下载加速
路径同步到 `vsaji`，并把 k7 侧 aji 默认推理后端统一为 CUDA 原生内核。

## 改动

### vsaji（`vsaji/src/`）

- 新增 `row_pool.h`：复用 `vs-fg/src/common/row_pool.h` 的持久线程池（`RowPool::get()`，
  最多 16 线程，按行切带并行；小帧串行），避免每帧起线程。
- `aji_frames.cpp`：
  - 8/10bit 的 CbCr 交织/拆分与 10bit LSB↔MSB 位移改为 AVX2 内核（`/arch:AVX2`），
    大帧按行并行（≥256 KB 且 ≥16 行走线程池），小帧保持串行；保留标量尾处理。
  - 上传/下载改用 `cuMemAllocHost` 页锁定暂存（`HostStage up_[kSlots][kInputs]`、`dn_[kSlots]`），
    每槽独立，支持多槽预取。
  - H2D/D2H 改为 `cuMemcpy2DAsync`：上传在计算流 `stream_`，下载在独立 `copyStream_`，
    用 `runDone_[]`/`done_[]` 事件串接；`enqueue_frame` 末尾即排入 D2H，
    `dequeue_frame` 只等 `done_` 并拆分。
  - RIFE 单槽路径仍同步等待推理（`cuStreamSynchronize(stream_)`），但打包/拷贝/回读已走
    页锁定 + 异步拷贝。
- `aji_host.h/.cpp`：新增 `HostStage`、`alloc_stage/free_stage`、`start_download/finish_download`、
  双流与事件生命周期（`clear()` 先同步双流再销毁事件/暂存/上下文）。
- `src/build.bat`：CLX 增加 `/arch:AVX2`。
- `dist/aji/conf/*.conf` 与 `scripts/test-upscale.py`：默认后端改为 `backend=CUDA` + `native=on`。

### k7sfunc（`k7sfunc/`）

- `src/k7sfunc/mod_aji.py`：`RIFE_AJI` / `UPSCALE_AJI` / `TEMPORAL_FIX_AJI` 的 `backend`
  默认值由 `auto` 改为 `cuda`；生成的 conf 头部改为 `backend=CUDA` + `native=on`。
- `mpv/portable_config/vs/`：`MEMC_RIFE_AJI.vpy`、`MIX_AJI.vpy`、`MIX_UPSCALE_AJI.vpy`、
  `MIX_TFIX_AJI.vpy` 的 `Backend` 默认改为 `"cuda"`。
- `mpv/portable_config/scripts/k7f_vpypar.lua`：aji 推理后端默认改为 `cuda`，候选项中的
  `native` 改为 `cuda`（两者在插件里等价，`cuda` 是规范名）。
- `vsaji/AGENTS.md` 同步说明 k7 生成 conf 已写 `backend=CUDA`。

## 验证

环境：RTX 3080 10GB，R82/API 4.3 Python（`C:\msys64\clang64\bin\python.exe`），
`vsaji/dist/aji` 扁平包。

正确性（新旧 DLL 输出逐帧 SHA-256 对比，全部一致）：

| 用例 | 旧 DLL vs 新 DLL |
| --- | --- |
| RIFE 1280×720 8bit 7 帧 | 一致 |
| RIFE 1280×720 10bit 7 帧 | 一致 |
| Upscale 640×360→1280×720 8bit 4 帧 | 一致 |
| Upscale 640×360→1280×720 10bit 4 帧 | 一致 |
| `test-resident.py`（resident 1/2 对照） | PASS，max\|cpu-gpu\| = 0 |
| `check-load.py` | PASS，`gpu=1`，backend=CUDA |

性能（`AJI_PROFILE=1` 分段均值，单位 ms/帧；旧→新）：

| 场景 | 指标 | 旧 | 新 |
| --- | --- | --- | --- |
| RIFE 1080p 8bit（40 源帧） | up_a + up_b | 0.46 + 0.45 | 0.24 + 0.33 |
| | pack | 0.39 | 0.52 |
| | h2d | 0.51 | 0.06 |
| | download（含 d2h + split） | 0.87（0.36 + 0.51） | 0.40（0.11 + 0.25） |
| | 单次推理 total | 9.99 | 9.48 |
| | 整段 RESULT avg（79 输出帧） | 5.89 | 5.35（-9.2%） |
| Upscale 1080p→4K 8bit（20 帧） | download（d2h + split） | 4.12（1.64 + 2.48） | 1.85（0.52 + 1.33） |
| | 整段 RESULT avg | 8.63 | 7.96（-7.8%） |

说明：RIFE 路径 `total` 里约 8 ms 是 GPU 推理等待（`sync`），CPU 侧开销已从约 3.5 ms 降到约 1.9 ms；
剩余主要成本是引擎本身与 `pack`（大帧并行打包有线程唤醒开销，后续可再优化）。Upscale 的 3 槽
预取流水线下，下载阶段从 4.1 ms 降到 1.85 ms。
