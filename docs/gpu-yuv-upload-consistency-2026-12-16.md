# 2026-12-16 GPU YUV 上传一致性排查

## 结论（根因）
GPU 路径 `color_` 与 CPU 路径逐像素差 1 个 half-ULP，**方向一律朝零**（8094400 元素中 3,094,137 差 = 37%；
`gpu closer to 0` 3,094,137、`farther` 0）。
根因：**D3D12 对 `RWTexture2D<float4>` → `R16G16B16A16_FLOAT` 的 UAV store 采用向零截断（RZ）**，
而 CPU 侧 `floatToHalfFast`（`d3d12_ctx.h:99`）用 `_MM_FROUND_TO_NEAREST_INT`（RNE）。
这个 1/half ULP 的颜色差经 NLSS-G 引擎（光流/匹配）放大为输出帧 7% 像素 ±1 档、尾部到 ±10–27。

## 诊断手段（新增，可复用）
- `Gpu::recordColorProbe()` / `readColorProbe()`（`d3d12_ctx.h`、`d3d12_ctx_shared.cpp`）：
  环境变量 `VDLSSG_COLOR_PROBE=<dir>` 时，每个 pass 在 `recordUploadColor()` 后把 `color_` 拷到
  `colorProbe_`（readback），`waitSlot`（同步路径 `--pipeline 0`）后读回写 `<dir>/color_NNN.raw`
  （RGBA16F，行 pitch = colorRowPitch()）。
- `ngx_session.cpp` runPass：`recordUploadColor()` 后加 `gpu->recordColorProbe()`；`waitSlot` 后加
  `gpu->readColorProbe()`。
- 对比脚本：`work/cmp_color.py`（文件名同/异）、`work/cmp_color3.py`（逐元素 diff + 方向/ULP 统计）。
- 复现命令（同步路径）：
  - CPU：`$env:VDLSSG_COLOR_PROBE='.../cprobe-cpu'; perf_fmt.py --clip ... --pipeline 0 --hash 0`
  - GPU：加 `$env:VDLSSG_GPU_UPLOAD='1'`，`VDLSSG_COLOR_PROBE` 指向另一目录

## 修复
`d3d12_shaders.cpp` 的 `kYuvBufferToRgbShader`：
- 新增 `float toHalfRne(float x)`：float→half RNE（`mag += 0x0FFF + lsb; mag &= ~0x1FFF`），
  |x| < 2^-14（half subnormal）走 `round(x*2^24)/2^24`；
- `Dst[id.xy] = float4(toHalfRne(rgb.r), toHalfRne(rgb.g), toHalfRne(rgb.b), 1.0);`
- 注：`(half3)` cast 在 cs_5_0 是 no-op（min-precision 类型编译为 32 位），`f32tof16/f16tof32`
  对此仍是 RZ，都没能修掉；必须用位运算 RNE。

## 修复后数据
- 1080p 8bit SDR：color_ 差异 37% → 1,059 / 8,294,400 = **0.013%**（±1 half ULP 都有，624 朝零/435 反向
  = float32 运算顺序/FMA 导致的偶发 half 边界翻转）。
- 1080p 10bit PQ（transfer 16, matrix 9）：90,081 / 8,294,400 = **1.09%**，±1 half ULP，
  仍有偏斜（75,211 朝零 vs 14,870 反向）——因 CPU `pqToLinear` 用 **double std::pow**（transfer.h:47），
  GPU shader 用 float `pow`（精度低）。
- 最终帧 hash（1080p 8bit SDR，pipeline 1）：GPU 路径与 CPU 路径相同帧 11/36 → **16/36**（仍有残差）；
  残差来自 0.013% color_ ±1 ULP 经引擎放大。

## 未做 / 可继续
- PQ 残差收敛：shader 用 double pow 不可行（fp64 吞吐 1/64，4K 太慢）；可改用高精度 float pow 或
  两 float 分裂。或接受 1% half ULP 残差。
- 非显存/其他：`VDLSSG_GPU_UPLOAD` 仍默认关；速度数据见上（4K PQ 86ms → 1.3ms host）。
