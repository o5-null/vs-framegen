# vsaji 原生 CUDA RIFE 内核优化（aji_cuda.dll）

日期：2026-12-30

## 背景与结论

RIFE 1080p 补帧在 RTX 3080 上原生 CUDA 路径（`aji_cuda.dll`，`rife_v4.14.onnx`）此前实测
约 8 ms/帧。用 ncu 对 `aji_native_rife_run` 做全量 kernel 采集（`--kernel-name regex:k_`），
拿到真实一次 `rife::run` 的 84 个 kernel 分解：

| 部分 | 合计 | 备注 |
| --- | --- | --- |
| 卷积（gconv） | ≈ 3.8 ms | 8 个 scale 块，占大头 |
| gather（重采样） | ≈ 1.20 ms | s1 353µs / s2 573µs / s4 247µs / s8 31µs，dram 91–94% 带宽受限 |
| 编码器 ×2 | ≈ 1.11 ms | 两帧编码器原先串行 |
| k_final | ≈ 0.20 ms | |
| 其它（pre/post 转换等） | ≈ 0.2 ms | |

基线 kernel 时间之和约 6.70 ms（ncu 首次调用，含冷启动），harness 实测最小 8.2–9.4 ms。
优化后 kernel 之和约 6.48 ms，加上编码器双流并发约 6.2 ms；插件级 A/B（同一后台负载下
`AJI_PROFILE=1`，round 1）：旧 DLL `sync=13.53 / total=15.30`，新 DLL `sync=12.63 / total=14.36`，
约快 0.9 ms（≈6%）。**没有达到 5 ms**：瓶颈在 gconv 的张量利用率（54–57%，权重 LDG 延迟与
长记分板 45–55%）以及 gather 的显存带宽（随机噪声输入下是最坏情形），需要重写卷积调度才能
继续逼近。

注意：ncu 的输入是均匀随机噪声（`rife1088_in.f16`），光流为随机值 → gather 是理论最坏情况；
真实视频的光流平滑、gather 缓存命中更高，整帧会更快。测试时后台 GPU 占用 35–54%（Wallpaper
Engine 等），绝对耗时波动大，只能用相对对比。

## 改动（`work/animejanai-inference` 克隆，补丁见 `vsaji/patches/animejanai-rife-opt.patch`）

### `src/native/gconv_tile.inl` / `gconv.cuh` / `gconv.cu`

- 9-tap 循环展开（`#pragma unroll`），让 ptxas 把权重 `LDG.128` 提前与 HMMA 交错。
- `KCH <= 32 && nchunks > 1 && ksplit == 1` 时启用 shared memory 双缓冲（`cp.async`），
  把权重与输入的加载和计算重叠。
- 权重地址简化：`weight_tap(c,t)` 预计算 tap 基址，内层用立即数偏移
  `wb + kc*(NJ*32) + j*32`，减少内层 IMAD/LEA/SHF（ncu 中 64→64 kernel 有大量地址算术）。
- 权重加载用 `ld.global.L1::evict_last.v4.u32`（`g_ldg_w`），减少 L1 被其它流挤出；
  实测 64→64 @120x68 43.3→42.6 µs，收益很小但无副作用。
- 修正 ksplit 路径的 prologue 加载（每个 tap 只加载需要的行）。

失败的尝试（已回滚，不保留）：`prefetch.global.L1` 预取下一 tap 权重反而让 64→64
从 44.7 退化到 64.1 µs（L1 被预取挤爆）。

### `src/native/rife.cpp`

- 时间步 `dt` 拷贝改用 64 槽页锁定环（`cudaHostAlloc`）：可分页源会让 `cudaMemcpyAsync`
  等流，序列化连续调用。
- 编码器双流并发：帧 0 编码器在调用流 `s`，帧 1 编码器在独立 `s2` 流，通过 `ev_in` /
  `ev_done` 事件与调用流串接（无 host 同步）。编码器 ping-pong 缓冲扩为 4 个（`hb[4]`），
  两帧互不重叠；`launch` 拆出 `ensure`（仅图捕获）避免在并发分支里重复捕获。
- 关闭 `AJI_NO_GRAPH` / `AJI_DEBUG_LAUNCH` 调试开关（已清理）。

### 构建与部署

```bat
:: 先应用补丁到克隆（若未应用）
git -C E:\code\dlssg-vfi\work\animejanai-inference apply E:\code\dlssg-vfi\vsaji\patches\animejanai-rife-opt.patch
:: 构建 aji_cuda（Ninja + MSVC + CUDA 13.2，约 2–3 分钟增量）
cmd /c "%TEMP%\opencode\build-aji.bat" aji_cuda
:: 部署到 dist\aji（旧 DLL 先备份）
copy /Y E:\code\dlssg-vfi\work\animejanai-inference\build-win\aji_cuda.dll ^
        E:\code\dlssg-vfi\vsaji\dist\aji\aji_cuda.dll
```

当前 `aji_cuda.dll` 只编译了 `sm_86`（14.6 MB）；上游 61 MB 版本含多架构。上 Ada/Blackwell
需要另编（`-DAJI_NATIVE_CUDA_ARCHITECTURES="80-real;86-real;89-real;90-real"`）。

## 验证

- 正确性：harness 输出与基线 f16 SHA256 完全一致
  `F043FFD9585A29B59D9525610CFD0DF77DDE8C7756432AB7ABDFF43729F2554D`。
- 插件级：`scripts/test-vs.py --width 1920 --height 1080 --frames 8` 通过，`Version()` 报
  `backend=CUDA`；`AJI_PROFILE=1` 分段正常（CPU 路径 up_a+up_b+pack+h2d+download+d2h+split
  ≈ 2.6 ms，sync 为 GPU 引擎等待）。
- 性能：见上表与 A/B 结果；ncu 全量 kernel CSV 与解析脚本在 `%TEMP%\opencode\`。

## 第二轮：k_gconv_rows 与 row-phase 扩展到 F=8

- `src/native/gconv.cuh`：`k_gconv_rows`（WR=2 变体）同样改为 `weight_tap` 预计算基址 +
  9-tap 全展开 + `g_ldg_w`（evict_last）。1080p 下 Ampere 的 variant 10 从 8.41–8.52 降到
  8.16–8.43 ms/pair，variant 4 从 9.80 降到 8.63（variant 5 输出与 variant 1 一致）。
- `src/native/gconv_workspace.h` / `gconv.cu`：`RowPhasePlan` 增加 `kch` / `warps`；
  `gplan_row_phases` 放宽到 `variant % kGShapes ∈ {1,2}`（4/2 warp）、`coutp` 32 与 64
  （`coutp==32` 时允许 `kch` 32 或 64），`launch_phases` / `glaunch_row_phases` 按
  `<N, KCH, COUTP, WARPS>` 分派。1080p RIFE 4.14 现在有 4 组 row-phase 融合（此前 0 组），
  输出哈希与基线逐位一致 `F043FFD9585A29B59D9525610CFD0DF77DDE8C7756432AB7ABDFF43729F2554D`；
  1080p 随机输入队列耗时 8.41–8.52 → 8.13–8.17 ms/pair。
- 补丁 `vsaji/patches/animejanai-rife-opt.patch` 已重新生成（含 `gconv_workspace.h`，25.7 KB），
  新版 `aji_cuda.dll`（14,638,592 B）已部署到 `vsaji/dist/aji/`，旧版备份
  `aji_cuda.dll.bak-20261230`。

### 多分辨率耗时（RTX 3080，锁 1695 MHz，壁纸挂起）

随机输入（ms/pair，sync / queue）：

| 分辨率 | sync | queue |
| --- | --- | --- |
| 640x384 | 1.42 | 1.59 |
| 1280x704 | 3.23 | 4.00 |
| 1920x1088 | 8.14 | 8.21 |
| 2560x1408 | 13.76 | 14.13 |
| 3840x2176 | 30.71 | 30.81 |

真实视频帧（`测试数据\阿哈角色PV {720p,2k,4k}.mkv` 30s 处两帧，padding 到 64 倍数；queue，
3 次）：720p 1280x576 3.15–3.33（基线 3.21–3.63）；2k 2560x1088 9.78–10.28（偶发 12.7 尖峰）；
4k 3840x1664 22.65–25.23（基线 22.47–25.97）。同尺寸随机输入 3.39–3.41 / 10.0–10.1 / 21.7–22.1，
**真实数据与随机输入耗时基本一致**，没有明显更快。

### 真实 1080p 数据验证（`测试数据\1080p\0001..0040.png`）

- 引擎 harness（4 组连续帧，queue 20×10）：基线 7.92–8.96，优化版 8.09–8.93 ms/pair（噪声内，
  与之前干净环境 8.41→8.13 的趋势一致）；`AJI_NATIVE_PROFILE=1` 合计 7.3–7.5 ms，gather 合计
  1.1–2.1 ms（s1 0.36–0.72 / s2 0.50–1.17 / s4 0.24–0.50 / s8 0.04），row phases 0.56–1.06。
- ncu 真实帧：`k_gather<8,1,1,2,0,0>` 485 µs，DRAM 91.5%（随机输入 573 µs / 93.9%）；
  `k_gconv<64,64>` 139.6 µs，tensor 58.8%，L2 70.2%，long scoreboard 51.7%。
  真实光流只让 gather 快约 15%，仍为显存带宽受限。
- 端到端 vsaji（`bench_vsaji_real.py`，30 张真实帧 YUV420P8，k7sfunc.RIFE_AJI 4.14）：
  7.11 ms/输出帧（14.22 ms/pair）；合成慢变亮度输入此前为 6.53 ms/输出帧。

## 后续方向（未做）

- 编码器：3→32 NCHW s2 专用 kernel（每帧 0.13–0.34 ms）与 32→16 phase2 融合
  （每帧 0.19 ms），合计约 0.3–0.5 ms/pair。
- gconv：把权重按 tap 用 `cp.async` 搬进 shared memory 再由各 warp 读（4 个 warp 现在各自
  从全局读同一份 B），或 warp specialization / K-major 权重布局（预期 tensor 利用率
  59%→65–70%，但 smem 占用上升会降 occupancy，需实测）。
- gather：s1/s2 仍 91.5% DRAM，可做行块 shared memory 缓存输入特征、减少重复读；
  RGB 的标量 `__ldg` 合并为 half2/half4；s1 提高每线程像素数。
- 低层 block（s=8/4）网格欠填充（640p 时 waves 0.3–2）、ksplit 更激进；Ampere 上 WR=2 变体
  实测无明确收益。
- pre/post 与首/末卷积融合、`k_final` half2、残差卷积合并（小头）。
- 4K 生产耗时（~30.7 ms）比 ncu kernel 合计（~24 ms）多 5–6 ms，疑似 copy engine D2D /
  主机开销，尚未定位。
- 若要真正到 5 ms，需要重构卷积分块/权重布局（例如 NCHW 权重转 K-major 以支持 LDG.128
  连续读取），单靠现有调参空间不够。
