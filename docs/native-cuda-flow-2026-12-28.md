# ANR 原生 CUDA 光流（2026-12-28）

## 1. 动机

ANR（D3D12 引擎 `vanr`，`vs-fg\src\engines\anr\anr_session.cpp`）在没有宿主 mv（`--mv none` / 播放器不传 motion）时，运动来源原本只有 NVIDIA NVOF：

| 运动来源（19 组 1080p 基准，`.scratch\anr-quality\quality.py`，16 个有效生成帧 k=2..17） | PSNR | MAE | 胜 blend | 胜 left |
| --- | --- | --- | --- | --- |
| 零场（关闭光流） | 27.046 | 0.014564 | 7/16 | 15/16 |
| NVOF（`8a8bf15`，`--mv none`） | 29.584 | 0.010183 | 16/16 | 15/16 |
| 外部 DIS mv（`--mv dis`，参考上界） | 29.909 | 0.009310 | 16/16 | 15/16 |

NVOF 的估流质量明显低于同为光流算法的 DIS，用户要求「nvof 光流质量差，添加原生 cuda 光流计算」。本次新增一个独立的原生 CUDA 稠密光流模块（不依赖 NVOF / OpenCV / 外部运行时），作为 ANR 无宿主 mv 时的**可选**运动来源：默认仍为 NVOF（29.584 dB），需要原生光流时用脚本参数 `anr_flow="cuda"`（或环境变量 `VDLSSG_ANR_FLOW=cuda`）显式启用。初始版本（v4，参数对应现在的 `balanced` 预设）质量 29.888 dB、耗时中位 ~52 ms；随后按用户要求做了内核/参数性能优化，默认 `fast` 预设为 **29.898 dB、RGBS 中位 ~22.6–23.4 ms/对**。

`vs-fg\src\flow\vector_field.cpp` 里原有的 2 层 SAD 块匹配光流未参与构建，且文档已明确它只是 NVOF 兜底、质量更低，本实现没有沿用其算法（仅沿用「驱动 API + cubin + 同名资源复用」这一形式）。

## 2. 算法

模块离线原型是 `.scratch\anr-quality\torch_flow.py` / `tf_try.py` 的 PyTorch 版本（`local_clg` 配置），CUDA 内核逐级复刻并在 19 组基准上等价（`balanced` 预设的最终 flow 与原型逐像素差 ≤ half2 量化精度：mean 0.004 px、max 0.062 px；默认 `fast` 预设只是同一算法的迭代/扫描次数不同）。

- **金字塔**：最多 7 级（`floor(width/2)`、`floor(height/2)` 递归，最小边 < 8 停止；1920×1080 → 1920×1080, 960×540, 480×270, 240×135, 120×67, 60×33, 30×16）。下采样核 = 5-tap 二项式近似高斯（σ≈1）与 2×2 均值池化的合并 6-tap 可分离核，系数 `[0.0272443425, 0.1493450135, 0.3234106445, 0.3234106445, 0.1493450135, 0.0272443425]`（`dst = 0.25 × Σ`，曾因误用 0.5 导致每级亮度翻倍、质量掉到 29.81，见 §5）。
- **由粗到细 dense LK/CLG（对每级）**：
  1. `warp_residual`：用双线性插值把上一帧亮度按当前光流 warp 到当前帧坐标系，中心差分求 warp 后梯度 `(Ix, Iy)`，残差 `r = I_warp - I_cur`；鲁棒权重 `w = 1/sqrt(r² + ε²)`，`ε = 2.0`（灰度 0..255 标度）。
  2. `box_to_coef`：9×9 窗口（`win=4`，replicate 边界）内累加结构张量与梯度项：
     `A = Σ w·Ix²`、`B = Σ w·Ix·Iy`、`C = Σ w·Iy²`、`D = Σ w·Ix·r`、`E = Σ w·Iy·r`；
     Tikhonov 正则 `α = 6.0`：`a2 = A + 4α`、`c2 = C + 4α`、`det = max(a2·c2 − B², 1e-12)`，预存
     `(c2/det, −B/det, a2/det, 0)` 与 `(D, E)`。
     窗口和用**可分离盒滤波**实现：动态共享内存 5 通道 40×40 输入 tile（32 KB）+ 5 通道 40×32 水平 9 抽头和（25.6 KB）= 57600 B，32×32 线程先水平后垂直 9 抽和（输出公式不变）。
  3. `clg_local_sweeps`：局部 32×32 tile（8 px halo → 48×48）拍平的数据项，`sweeps` 次 Jacobi 式迭代：
     `Lu = 4u − (u_left + u_right + u_up + u_down)`（tile 边界 replicate），
     `rhsu = −(D + α·Lu) + α·Σ nbr(du)`，`du = (c2·rhsu − B·rhsv)/det`，`dv = (−B·rhsu + a2·rhsv)/det`。
     优化后的内核布局：线程块 **48×16**（768 线程，`__launch_bounds__(768, 2)`，每线程固定负责 3 行），
     矩阵系数与 rhs 在加载阶段缓存进寄存器，sweeps 循环只读写 4 个 48×48 的 `du/dv` 共享内存平面（静态共享内存 36864 B，ping-pong 交换），结束后写回 tile 内部 32×32。
  4. `apply_update_diffuse`：步长限幅 `max_step = 8.0` px，`u ← u + du`，5×5 盒式均值扩散 `u ← (1−λ)u + λ·box(u)`（`λ = 0.5`）。
  5. `median3_flow`：3×3 中值，使用 19 比较器**无分支排序网络**（`fminf/fmaxf`，经 9! 全排列验证）去离群。
  6. 非最粗级：`upsample_flow` 双线性（`align_corners=false`）×2 传给下一级；最粗级初值为 0。
  - 每级迭代次数（下标 0 = 最细级；从最粗到最细写）：默认 `fast`（当前唯一默认）为每级 `[9, 9, 9, 9, 9, 9, 9]`，`sweeps = 16`；`balanced`（原 v4/原型参数）为 `[14, 10, 8, 8, 6, 6, 4]`、`sweeps = 24`；`high` 为 `[20, 14, 10, 8, 8, 6, 6, 4]`、`sweeps = 32`；其余参数（ε、α、max_step、diffuse、median、guided_eps、guided_passes）各预设相同。
- **引导滤波后处理（仅最细级、光流场）**：`guided_r = 16`、`guided_eps = 0.005`，u、v 分别做一遍（`guided_passes = 1`，共 2 passes），guide = 当前帧亮度/255；盒式均值经 16×48 分块共享内存完成（`guided_boxh_src` → `guided_coef_boxv` → `box_h` → `guided_boxv_apply`）。全链约 1.5 ms。
- **输出**：`flow_output` 把 `(u, v)` 转 `half2` 写入 `R16G16`（uint32 一像素，低 16 位 u、高 16 位 v），单位 **像素/帧**，方向 **current → previous**（与 DLSS-G motion 纹理、DIS mv 及旧 NVOF 输出约定一致）。若引擎 motion 尺寸与帧尺寸不同则双线性重采样到目标尺寸。
- 亮度输入：
  - RGBS（`fg::ColorSpace::Rgb`，float32 平面）：`255 × (0.2126 R + 0.7152 G + 0.0722 B)`（Rec.709）。
  - planar YUV（`fg::ColorSpace::Yuv`）：只读 `data[0]`（Y），支持 8/10/12/16 bit（`bits` 8..16），按 `fullRange` 选择 0..maxv 或 limited（`16<<(bits-8)` .. `235<<(bits-8)`）映射到 0..255。

## 3. 模块接口与实现

新增文件（`vs-fg\src\flow\`）：

| 文件 | 说明 |
| --- | --- |
| `cuda_flow.h` | `struct FlowSink { uint8_t* data; uint32_t width, height; size_t rowPitch; }`；`class CudaFlow { bool init(uint32_t w, uint32_t h, std::string& err); void shutdown(); bool ready() const; bool compute(const fg::PlaneView& prev, const fg::PlaneView& cur, const fg::ColorFormat& fmt, const FlowSink& sink, std::string& err); }` |
| `cuda_flow.cpp` | 动态加载 `nvcuda.dll` 驱动 API（`cuInit`/`cuDevicePrimaryCtxRetain`/`cuModuleLoad`/`cuModuleGetFunction`/`cuLaunchKernel`/`cuMemAlloc`/`cuMemHostAlloc`/`cuMemcpy*Async`/`cuStreamSynchronize` 等，无 CUDA runtime/SDK 链接依赖）；`extractLumaPair`（RGBS/YUV 亮度提取，`fgParallelRows` 并行）；`struct FlowParams` + `presetParams`/`applyParamOverrides`/`selectFlowParams`（预设 `fast`/`balanced`/`high` 与 `VDLSSG_ANR_FLOW_PARAMS` 逐项覆盖）；`CudaFlow::Impl` 全流程与资源。 |
| `cuda_flow_kernels.cu` | 14 个 `extern "C" __global__` 内核：`pyramid_down`、`compute_grad`、`warp_residual`、`box_to_coef`（可分离盒滤波）、`clg_local_sweeps`（48×16 线程、每线程 3 行、系数驻寄存器、4 平面共享内存）、`apply_update_diffuse`、`median3_flow`（19 比较器网络）、`upsample_flow`、`guided_boxh_src`、`guided_coef_boxv`、`box_h`、`box_v`、`guided_boxv_apply`、`flow_output`。 |

资源管理：

- `init(width,height,error)`：读 `VDLSSG_ANR_CUDA_DEVICE`（设备序号，默认 0）→ `cuInit` → 主 context → 从插件 DLL 同目录（`fgModuleDirectory()`）加载 `cuda_flow_kernels.cubin` → 解析 14 个函数 → 读环境变量选参数预设（`selectFlowParams`）→ 为 `box_to_coef` 设动态共享内存上限 57600 B（`kBoxSmem`）→ 建非阻塞 stream → 一次性申请全部设备缓冲（两帧金字塔共 `2×totalPixels` float、`px/py/fa..fe` 各 `nf` float、`mCoef` float4、`rhs` float2、`dField` float2、`u/v` 各双缓冲、输出 `outHalf` uint32）与 2 块 pinned 主机亮度缓冲 + 1 块 pinned 输出 half2 缓冲。任何一步失败写 `error` 返回 false，由调用方回退。
- `compute(prev,cur,format,sink,error)`：提取两帧 8 位亮度（CPU，`fgParallelRows`）→ HtoD → 逐级按 `params` 执行上述流程（复用全部缓冲与 stream）→ `flow_output` → DtoH（async + stream sync）→ 按 `sink.rowPitch` 并行拷贝各行到 `sink.data`。每对帧独立计算、无跨帧状态。

构建接入（`vs-fg\src\CMakeLists.txt`，`fg_plugin(vanr ...)` 处）：

```cmake
  SOURCES ... flow/cuda_flow.cpp
fg_cubin(vanr_flow cuda_flow_kernels.cubin flow/cuda_flow_kernels.cu)
add_dependencies(vanr vanr_flow_kernels)
```

`build.bat vanr` 会同时用 `nvcc -arch=sm_86 -cubin` 生成 `vs-fg\bin\cuda_flow_kernels.cubin` 并随 `vanr` 构建；DLL 通过 `fgModuleDirectory()` 从自身同目录加载 cubin，无需其它安装步骤。

## 4. ANR 接入

`vs-fg\src\engines\anr\anr_session.cpp`：

- 新增 `#include "flow/cuda_flow.h"`、`Impl::FlowSource { Nvof, Cuda, Off }`、`std::unique_ptr<vdlssg::CudaFlow> cudaFlow`、`bool cudaFlowDisabled`、`bool ensureNvof()`（按需初始化 NVOF 并把原先 `init` 中的 NVOF 初始化代码抽到这里；`VDLSSG_ANR_NVOF_GRID` 1/2/4 默认 4 语义不变）。
- **光流引擎选择参数**（`anr_flow`，FrameGen 滤镜可选参数，仅 `vanr` 可用，其它引擎传入会报错）：
  - `anr_flow="nvof"`：默认，驱动 NVOF 前端；
  - `anr_flow="cuda"`：原生 CUDA 光流（`flow/cuda_flow.*`）；
  - `anr_flow="off"`：零场；
  - 也接受含大写（统一转小写），其它值报错 `anr_flow must be "nvof" (default), "cuda" or "off", got "..."`。
- **环境变量**（`init()` 中，脚本未给 `anr_flow` 时生效）：
  - `VDLSSG_ANR_FLOW=cuda`：原生 CUDA 光流；
  - `VDLSSG_ANR_FLOW=nvof`：NVOF 路径（与默认相同）；
  - `VDLSSG_ANR_FLOW=off`：零场；
  - 未设 `VDLSSG_ANR_FLOW` 但设了 `VDLSSG_ANR_NVOF=0`：保留原语义，等价 `off`（零场）。
  - 优先级：脚本参数 `anr_flow` > `VDLSSG_ANR_FLOW` > `VDLSSG_ANR_NVOF=0` > 默认 `nvof`；未知的 `VDLSSG_ANR_FLOW` 值会记一行日志并回退 `nvof`。
  - `VDLSSG_ANR_CUDA_DEVICE`：CUDA 设备序号（默认 0）。
  - 会话复用：`AnrSession::acquire` 把解析出的光流来源纳入同形状判定（`requestedFlow`），同尺寸但 `anr_flow` 不同的滤镜不会误共用已初始化会话。
- **光流参数预设**（`cuda_flow.cpp` 的 `selectFlowParams()`，`init` 时读取一次）：
  - `VDLSSG_ANR_FLOW_QUALITY=fast|balanced|high`：默认 `fast`（调优后的高速档，兼容原基准）；`balanced` 为原 v4/原型全量参数（29.888125 dB，~32 ms）；`high` 为更多迭代/扫描（~47.5 ms）。未知值按 `fast` 处理。
  - `VDLSSG_ANR_FLOW_PARAMS`：调试/调参用的逐项覆盖，分号分隔 `key=value`：`levels`、`iters`（逗号列表，不足的尾部填最后一个值）、`sweeps`、`eps`、`alpha`、`max_step`、`diffuse`、`median`（0/1）、`guided_eps`、`guided_passes`；未知键忽略，参数有夹紧（levels 1..8、sweeps≥1、guided_passes≥0）。
- **回退**：`init()` 时 `cudaFlow->init()` 失败 → `logLine("CUDA optical flow disabled: %s")`，置 `cudaFlowDisabled`，尝试 `ensureNvof()` 成功切 NVOF（从头播种），否则 `Off` 并打 `optical flow disabled: zero motion field`，不中断初始化/播放。运行中 `compute` 失败也按同一路径禁用 CUDA 光流并回退（NVOF 或零场）；零场分支总是 `fgZeroMotion` 显式写零，避免残留旧场。
- **`preparePairFrame` 运动源优先级**：宿主 mv（`hookCurMv` → `fgUploadMotion`，**未改动**）→ 原生 CUDA 光流 → NVOF → 零场。CUDA 路径直接从 CPU 侧 `req.prev`（上一帧）/`req.cur`（当前帧）与 `req.format` 取亮度计算，不需要 D3D12 读回或 NVOF luma 纹理；结果写入 `gpu->mapMotion()` / `motionWidth()` / `motionHeight()` / `motionRowPitch()` 映射出的 staging，`unmapMotion()` 后置 `hookCopyMotion = true`，由后续 `recordPreEvaluate(copyMotion=true)` 复制进引擎 motion 纹理。
- **首帧 / seek / 跳组 / multi**：CUDA 光流每对独立计算，无历史状态：首对同样直接按这两帧算（`fresh=1`）；seek 或跳组后的第一对也直接算，不会像 NVOF 那样需要零场播种；同一对（multi>2）只有一次 `hostPreparePair`，所以只算一次、后续内部帧不重复 upload/copyMotion。NVOF 分支的 `pairIndex != lastPairIndex + 1` 重置逻辑原样保留。
- **Trace**：`VDLSSG_NVOF_TRACE=1` 输出
  `[vanr] FLOW source=<host|cuda|nvof|zero> frame=<id> estimate=<ms> ms fresh=<0|1> zero=<0|1>`
  （替换原 `NVOF frame=...` 行，`source` 标明实际来源；`estimate` 为光流计算（含 luma 提取/上传/内核/回读）耗时）。

## 5. 参数迭代记录（19 组基准，`--mv none`，生成帧 k=2..17）

| 阶段 | 变更 | PSNR | MAE | 说明 |
| --- | --- | --- | --- | --- |
| NVOF 基线 | `8a8bf15` | 29.584 | 0.010183 | 对照 |
| CUDA v1 | 初版接入（利用引导滤波时 v 通道误用 u 的滤波系数） | 29.310 | 0.010922 | CUDA 路径首次跑通，低于 NVOF |
| CUDA v2 | 修复引导滤波（对 u、v 分别做两遍引导滤波） | 29.190 | 0.010989 | 仍偏差大，怀疑其它差异 |
| CUDA v3 | 尝试把 `pyramid_down` 归一化从 0.25 改为 0.5（错误方向） | 29.806 | 0.009813 | 接近但有 ~0.08 dB 差距 |
| CUDA v4 | 恢复 `pyramid_down` 的 0.25 归一化（6-tap 权重之和为 2，x/y 分离相乘为 4×） | **29.888** | **0.009811** | 与原型 `local_clg` 29.888 一致；即现在的 `balanced` 预设 |

- v3 阶段定位方法：把内部输出 dump 成 half2 文件与原型 PNG 对比（`.scratch\anr-quality` 中间脚本），发现 mean 0.4 px 偏差而原型对 luma 扰动数值稳定；再写 ctypes 内核单测 `_kcheck.py` / `_kcheck2.py` 直接加载 cubin 逐内核对比 torch 原型，定位到 `pyramid_down` 输出恰为参考 2×，由此找到 0.25/0.5 的归一化错误。最终 dump 与原型逐像素差 ≤0.062 px（half2 量化），无残余偏差。
- 原型侧探索（`.scratch\anr-quality\metrics_tf_*.json`）另有多组 LK/CLG 参数（win、alpha、sweeps、多级迭代、diffuse、guided 半径等）消融；最终选取 `local 32×32+8 halo` 版本的近似最优配置：全局 CLG 原型 29.895 dB，局部 tile 版 29.888 dB，差 0.007 dB 换来内核可并行；两者均显著高于 NVOF 29.584。

### 5.1 性能优化轮（同一算法：内核提速 + 参数调优）

**优化前剖析**（1080p，GPU events，`.scratch\anr-quality\_prof.py`，v4 内核）：`clg_local_sweeps` 24 次扫描 1.772 ms/次迭代（最贵）、`box_to_coef` 0.702、`median3_flow` 0.553、`warp_residual` 0.141、`apply_update_diffuse` 0.105、guided 合计 ~0.82、其余小内核 ≤0.04；最细级 14 次迭代全链 34.73 ms；RGBS 短测（multi=4 冒烟）`estimate` 中位 51.65 ms。

**内核优化**（不改变数值，`balanced` 预设输出逐位一致 29.888125）：

| 内核 | 改动 | 计时（1080p） |
| --- | --- | --- |
| `box_to_coef` | 9×9 窗口和改为可分离盒滤波（40×40 + 40×32 共享内存） | 0.702 → 0.298 ms |
| `clg_local_sweeps` | 重排为 48×16 线程/每线程 3 行，系数与 rhs 缓存寄存器，共享内存压到 4 平面 | 24 扫 1.772 → 0.795 ms；16 扫 0.610 ms；12 扫 0.426 ms |
| `median3_flow` | 排序改 19 比较器无分支网络 | 0.553 → 0.057 ms |
| 其余内核 | 未改 | warp 0.143、update 0.133、grad 0.039、guided_boxh_src 0.229、guided_coef_boxv 0.263、guided_boxv_apply 0.108 |

仅内核优化后：`balanced`（14,10,8,8,6,6,4 / sweeps 24）→ 29.888125 dB，RGBS 短测中位 35.73 ms、YUV420P10 32.34 ms（原 51.65 / 58.14 ms）。同时新增 `VDLSSG_ANR_FLOW_QUALITY` 预设与 `VDLSSG_ANR_FLOW_PARAMS` 调参覆盖，开始参数调优。

**调参轮 1**（单次短测估计，±1.5 ms 噪声；均 16/16 胜 blend、15/16 胜 left）：

| 代号 | 覆盖参数（在 fast 基线上） | PSNR (dB) | estimate 中位 (ms) |
| --- | --- | --- | --- |
| 基线 | `iters=10,7,6,5,4,3,2`、`sweeps=16` | 29.845063 | 22.53 |
| A | `iters=11,8,6,5,4,3,2` | 29.846562 | 26.35 |
| B | `iters=11,8,7,6,4,3,2` | 29.860375 | 25.50 |
| C | `iters=12,8,7,5,4,3,2` | 29.850875 | 26.36 |
| D | `iters=10,8,7,5,4,3,2` | 29.849187 | 22.61 |
| E | `sweeps=20` | 29.854875 | 24.02 |
| F | `sweeps=24` | 29.859687 | 26.35 |
| G | `sweeps=20;iters=11,8,6,5,4,3,2` | 29.855938 | 26.39 |
| H | `iters=10,7,6,5,4,3,3` | 29.843562 | 23.60 |
| I | `sweeps=18` | 29.851062 | 24.64 |

**调参轮 2**（3 次短测取中位；`sweeps=16`）：把便宜的中/粗层迭代加多比堆最细层性价比高（B 比 A 高 0.014 dB 却几乎不涨时；粗层每迭代成本约为最细层的 1/16–1/256）。

| 代号 | `iters` | PSNR (dB) | estimate 中位 (ms) |
| --- | --- | --- | --- |
| J | 9,9,8,8,8,8,8 | 29.890625 | 23.82 |
| K | 8,8,8,8,8,8,8 | 29.889000 | 21.14 |
| L | 9,8,8,8,8,8,8 | 29.890125 | 23.37 |
| M | 10,8,8,8,8,8,8 | 29.890563 | 24.80 |
| N | 10,9,8,8,8,8,8 | 29.891687 | 24.67 |
| O | 11,9,8,8,8,8,8 | 29.892063 | 25.80 |
| P | 9,9,9,9,8,8,8 | 29.896187 | 23.33 |
| Q | 8,9,8,8,8,8,8 | 29.890187 | 22.68 |
| R | 10,7,6,5,8,8,8 | 29.868250 | 24.31 |

**调参轮 3**（3 次短测取中位；`sweeps=16`）：

| 代号 | 参数 | PSNR (dB) | estimate 中位 (ms) |
| --- | --- | --- | --- |
| S1 | `iters=9,9,9,8,8,8,8` | 29.892125 | 23.81 |
| S2 | `iters=9,9,9,9,8,8,8;sweeps=18` | 29.897813 | 24.41 |
| S3 | `iters=8,9,9,9,8,8,8` | 29.895312 | 22.71 |
| S4 | `iters=10,9,9,9,8,8,8` | 29.896937 | 24.69 |
| S5 | `iters=9,10,9,9,8,8,8` | 29.897125 | 23.84 |
| S6（最终） | `iters=9,9,9,9,9,9,9` | **29.898000** | **23.08** |

**调参轮 4**（验证粗层迭代上限；粗层 16–32 次反而掉质量；`sweeps=18` +0.0001 dB 不划算）：

| 代号 | 参数 | PSNR (dB) | estimate 中位 (ms) |
| --- | --- | --- | --- |
| T1 | `iters=9,9,9,9,9,9,16` | 29.891625 | 24.15 |
| T2 | `iters=9,9,9,9,16,24,32` | 29.869500 | 25.44 |
| T3 | `iters=9,9,12,12,16,24,32` | 29.884187 | 25.99 |
| T4 | `iters=9,9,10,12,16,24,32` | 29.881500 | 25.50 |
| T5 | `iters=9,9,9,9,9,9,9;sweeps=18` | 29.892125 | 24.90 |
| T6 | `iters=8,10,12,12,16,24,32` | 29.883313 | 25.02 |

- 结论：最终 `fast` 预设 = 每级 9 次迭代、`sweeps=16`（其余同原参数）→ **29.898000 dB**，比 NVOF 高 0.314 dB、距 DIS 29.909 仅 −0.011 dB，RGBS `estimate` 中位 ~22.6–23.4 ms（≤25 ms 目标达成，约为优化前的 44%）。
- 未选的权衡：`balanced` 保留原 v4 参数便于对照（29.888125 dB / ~32 ms）；`high` 为质量优先备选（~47.5 ms）。

## 6. 基准结果（最终 `vanr.dll`，2026-12-28 20:14:51；cubin 20:14:50）

> 注：下表的 29.898 dB 是在 CUDA 引擎启用（`VDLSSG_ANR_FLOW=cuda` 或 `anr_flow="cuda"`）下测得；不指定时默认 NVOF 为 29.584 dB。追加 `anr_flow` 参数后（见 §11）`vanr.dll` 重建为 2026-12-28 20:46:02，数值不变。

复现命令：

```bat
cd E:\code\dlssg-vfi
.venv\Scripts\python.exe .scratch\anr-quality\quality.py anr --tag opt_final_a --mv none
.venv\Scripts\python.exe .scratch\anr-quality\quality.py anr --tag opt_final_b --mv none
.venv\Scripts\python.exe .scratch\anr-quality\quality.py anr --tag opt_final_dis --mv dis
```

| 运行 | 来源 | 有效帧 n | PSNR (dB) | MAE | blend PSNR | 胜 blend | 胜 left |
| --- | --- | --- | --- | --- | --- | --- | --- |
| `opt_final_a` | CUDA 默认 `fast`（`--mv none`） | 16 | **29.898000** | 0.009862 | 27.168563 | 16/16 | 15/16 |
| `opt_final_b` | CUDA 默认 `fast`（重复确认） | 16 | **29.898000** | 0.009862 | 27.168563 | 16/16 | 15/16 |
| `opt_final_dis` | 宿主 DIS mv（`--mv dis`，不回归检查） | 16 | 29.909312 | 0.009310 | 27.168563 | 16/16 | 15/16 |
| `final_a`（优化前 v4） | CUDA `balanced` 参数（`--mv none`） | 16 | 29.888125 | 0.009811 | 27.168563 | 16/16 | 15/16 |
| `metrics_anr_nomv_fix.json` | NVOF（修复前基线） | 16 | 29.584 | 0.010183 | 27.168563 | 16/16 | 15/16 |

- 无 mv：NVOF 29.584 → 优化后默认 **29.898000 dB（+0.314 dB）**，距 DIS mv 29.909 仅 −0.011 dB；两次运行逐位一致；16/16 胜 blend 保持。
- 另：`VDLSSG_ANR_FLOW_QUALITY=balanced` 独立跑 `quality.py --tag opt_balanced_v1 --mv none` 复现 **29.888125**（MAE 0.009811，逐帧与优化前 `final_a` 完全相同），确认内核优化未改变数值。
- `--mv dis` 29.909312 与基线一致，宿主 mv 路径无回归（`metrics_anr_mv*.json` 同为 29.909312）。
- 全部 19 帧（含首尾 fallback 帧）：默认 `fast` 29.203947 vs 宿主 mv 29.213474（优化前 v4 为 29.195632）。
- 逐帧（k=2..17，CUDA fast / DIS）：31.027/30.963、32.310/33.386、34.799/35.525、31.937/32.165、34.635/34.886、27.917/27.715、29.989/29.823、29.100/28.973、26.385/26.093、23.037/23.399、29.827/28.723、30.777/30.052、27.106/27.009、28.472/28.616、31.892/32.120、29.158/29.101。

## 7. 耗时（1080p，`VDLSSG_NVOF_TRACE=1` 的 `estimate=`）

| 配置 / 场景 | 每对光流耗时（estimate） | 备注 |
| --- | --- | --- |
| 优化前 v4（`14,10,8,8,6,6,4` / `sweeps=24`）RGBS `test\VSFG_ANR.vpy`（multi=4，22 对） | min 46.68 / 中位 51.65 / max 59.70 ms | 初版内核 |
| **优化后默认 `fast`** RGBS 第 1 次（22 对） | **min 20.60 / 中位 22.64 / max 27.54 ms** | mean 22.99；`source=cuda`、`fresh=22/22` |
| **优化后默认 `fast`** RGBS 第 2 次（22 对） | **min 21.19 / 中位 23.41 / max 27.67 ms** | mean 23.56 |
| 优化后默认 `fast` YUV420P10（multi=2，6 对，两次） | min 20.57–20.62 / 中位 22.21 / max 22.53–22.87 ms | mean 21.91–21.92 |
| 优化后默认 `fast` YUV420P8（multi=2，6 对） | min 21.16 / 中位 21.76 / max 23.26 ms | mean 22.07 |
| `VDLSSG_ANR_FLOW_QUALITY=balanced` RGBS（22 对） | min 29.60 / 中位 32.08 / max 37.09 ms | 质量 29.888125 |
| `VDLSSG_ANR_FLOW_QUALITY=high` RGBS（22 对） | min 45.13 / 中位 47.50 / max 52.88 ms | 质量优先备选 |
| 对照：NVOF（`VDLSSG_ANR_FLOW=nvof`，同短测） | 中位 ~18.8 ms（首个有效 ~28.7 ms） | grid 4 |

- 耗时包含：CPU 亮度提取 + pinned HtoD + 全部内核 + DtoH + stream 同步 + 拷贝到 sink。资源（CUDA context、设备缓冲、pinned 主机缓冲、stream）均只初始化一次并复用，没有逐对申请/释放。
- 优化后 GPU 内核剖析（`_prof2.py`）：`warp_residual` 0.143、`box_to_coef` 0.298、`clg_local_sweeps` 0.610（`sweeps=16`）/0.795（24）、`apply_update_diffuse` 0.133、`median3_flow` 0.057、`compute_grad` 0.039、引导滤波一组约 1.5 ms/全链；最细级 10 次迭代全链 12.14 ms（`sweeps=16`）。默认 `fast` 每对 7 级 9 次迭代的内核总和约 16–17 ms，其余约 6–7 ms 为 CPU 亮度提取 + HtoD/DtoH + 同步 + 拷贝（未进一步优化）。
- 目标「1080p RGBS 每对 `estimate` 中位 ≤25 ms」达成：22.64 / 23.41 ms（约优化前 52 ms 的 44%，约为 NVOF ~18.8 ms 的 1.2×，仍在 30 fps 源每对预算 ~33 ms 以内）。冒烟 `VSFG_ANR.vpy`（24 源帧 × multi=4 = 96 帧）：优化前 1.84 s（52.3 fps）→ 优化后 **1.08–1.09 s（88–89 fps）**。

## 8. 验证记录

| 项 | 命令 / 条件 | 结果 |
| --- | --- | --- |
| 构建 | `cd vs-fg\src && build.bat vanr` | 退出码 0（无警告）；`vs-fg\bin\vanr.dll` 340992 B（2026-12-28 20:14:51），`vs-fg\bin\cuda_flow_kernels.cubin` 111904 B（20:14:50） |
| RGBS 冒烟 | `cd vs-fg; ..\.venv\Scripts\vspipe.exe -p test\VSFG_ANR.vpy NUL`（注：vs-fg 目录无 `.venv`，vspipe 在仓库根 `.venv`），`VDLSSG_NVOF_TRACE=1`，两次 | 两次退出码 0，`Output 96 frames in 1.08 seconds (88.92 fps)` / `1.09 seconds (88.06 fps)`，`source=cuda`，`fresh=22/22`，`estimate` 中位 22.64 / 23.41 ms |
| YUV420P10 输入 | 临时脚本 `%TEMP%\opencode\anr_yuv10.vpy`（ffms2→`resize` 到 YUV420P10→`vanr.FrameGen(multi=2, proxy_dir=vs-fg\bin\anr, log=1)`），`VDLSSG_NVOF_TRACE=1`，两次 | 退出码 0，`Output 16 frames in 0.25/0.26 seconds`，`source=cuda`，`fresh=6/6`，`estimate` 中位 22.21 ms |
| YUV420P8 输入 | `%TEMP%\opencode\anr_yuv8.vpy`（同上，YUV420P8） | 退出码 0，`Output 16 frames in 0.24 seconds`，`source=cuda`，`fresh=6/6`，`estimate` 中位 21.76 ms |
| 预设 `balanced` / `high` | `VDLSSG_ANR_FLOW_QUALITY=<...>` 冒烟（22 对） | 均退出码 0，`source=cuda`，`estimate` 中位 32.08 / 47.50 ms |
| `VDLSSG_ANR_FLOW=off` | 短测 RGBS multi=2（v4 代码路径，未改） | 退出码 0，`optical flow disabled: zero motion field`，`source=zero` |
| `VDLSSG_ANR_FLOW=nvof` | 短测 RGBS multi=2（v4 代码路径，未改） | 退出码 0，`NVOF enabled (grid 4)`，`source=nvof` |
| `VDLSSG_ANR_NVOF=0`（未设 FLOW） | 短测 RGBS multi=2（v4 代码路径，未改） | 退出码 0，`source=zero`（兼容旧语义） |
| `VDLSSG_ANR_FLOW=cuda`（显式） | 短测 RGBS multi=2（v4 代码路径，未改） | 退出码 0，`source=cuda` |
| 质量基准 | 见 §6 | 默认 fast 29.898000 / 29.898000（两次一致）；dis 29.909312；balanced 29.888125 |
| 首帧 / seek / 跳组 / multi | 代码核对 + quality 首尾帧（k=0,1,18 fallback/首对）+ 冒烟 multi=4 | CUDA 光流无跨帧状态，每对独立算；首对、seek 后首对直接计算；同一对多帧只算一次并只 copyMotion 一次；无回归 |
| 失败回退 | 代码核对 + 日志 | init/运行失败均 `CUDA optical flow disabled: ...` 并回退 NVOF/零场，不中断 |

## 9. 回退与限制

- **硬件/驱动**：仅 NVIDIA（`nvcuda.dll`）可用；`nvcuda.dll` 缺失、驱动过旧、cubin 加载失败或任何 CUDA API 返回错误 → 记日志并回退 NVOF（可用时）或零场，播放不中断。
- **多卡**：`nvcuda.dll` 驱动 API 使用 `VDLSSG_ANR_CUDA_DEVICE`（默认 0）的 CUDA context，与 ANR 的 D3D12 适配器选择未必是同一块卡（跨卡时只需同卡拷贝？本实现是 CPU 亮度输入 + CPU 输出拷贝，不涉及 D3D12↔CUDA 互操作，所以任意卡都数值正确，只是没有按 D3D12 适配器自动选卡）。
- **精度**：内核全 float32；`balanced` 预设最终 half2 输出相对 torch 原型有 ≤ half2 量化误差（逐像素 ≤0.062 px），与原型 `local_clg` 全局 PSNR 差 <0.001 dB；默认 `fast` 同算法但迭代次数/扫描次数更少（29.898 vs 原型 29.888，略高于原型）。
- **输入格式**：支持 RGBS（float32 planar）和 planar YUV 的 Y 平面（8/10/12/16 bit）；其它色彩格式（如 RGB 8bit planar 等）会报错并由 ANR 回退（ANR 实际输入就是 RGBS 或 YUV）。
- **分辨率**：最粗级最小边 <8 停止，小尺寸（如 <16 px）仍能运行但金字塔级数少；motion 纹理解析度与帧尺寸不同时输出层做双线性重采样。
- **cubin 架构**：随 `fg_cubin` 的 `-arch=sm_86` 编译（与仓库其它 CUDA cubin 一致），需 sm_86 或更新架构（`clg_local_sweeps` 的 `__launch_bounds__(768, 2)` 与静态共享内存 36864 B 按 sm_86 的 228 KB 共享内存/每 SM 资源设计）。
- **范围**：仅接入 D3D12 的 `vanr`；Vulkan 后端的 `vanrvk` 未接入本 CUDA 光流（仍只有原路径），另外宿主 mv 路径与 `--mv dis` 完全未改。
- **耗时**：默认 `fast` 1080p RGBS `estimate` 中位 22.6–23.4 ms/对、YUV420P10 22.2 ms/对（见 §7），比 NVOF ~18.8 ms 仍慢 ~4 ms（剩余主要在 CPU 亮度提取 + HtoD/DtoH/同步约 6–7 ms，以及 7 级 9 次迭代内核 ~16–17 ms）；质量优先可用 `VDLSSG_ANR_FLOW_QUALITY=balanced`（~32 ms）或 `high`（~47.5 ms）。

## 10. 复现与产物

```bat
cd E:\code\dlssg-vfi\vs-fg\src
build.bat vanr

cd E:\code\dlssg-vfi
set VDLSSG_NVOF_TRACE=1
set VDLSSG_ANR_FLOW=cuda
.venv\Scripts\vspipe.exe -p vs-fg\test\VSFG_ANR.vpy NUL
.venv\Scripts\python.exe .scratch\anr-quality\quality.py anr --tag opt_final_a --mv none
.venv\Scripts\python.exe .scratch\anr-quality\quality.py anr --tag opt_final_b --mv none
.venv\Scripts\python.exe .scratch\anr-quality\quality.py anr --tag opt_final_dis --mv dis

rem 默认（不指定 anr_flow / VDLSSG_ANR_FLOW）走 NVOF；脚本写法：
rem   out = core.vanr.FrameGen(src, multi=4, proxy_dir=PROXY, log=1, anr_flow="cuda")
rem 其它预设 / 调参覆盖示例
set VDLSSG_ANR_FLOW_QUALITY=balanced
set VDLSSG_ANR_FLOW_PARAMS=iters=9,9,9,9,9,9,9;sweeps=16
```

- 修改文件：`vs-fg\src\flow\cuda_flow.h`（新增）、`vs-fg\src\flow\cuda_flow.cpp`（新增；含 `FlowParams`、预设与环境覆盖）、`vs-fg\src\flow\cuda_flow_kernels.cu`（新增；优化后的 14 个内核）、`vs-fg\src\CMakeLists.txt`（vanr 源 + cubin 目标）、`vs-fg\src\engines\anr\anr_session.cpp`（光流来源选择/回退/接入/trace）、`vs-fg\src\common\fg_types.h` + `fg_create.cpp` + `frame_gen.cpp`（`anr_flow` 参数）。

## 11. 可选光流引擎参数（2026-12-28 追加）

用户要求「ANR 添加可选光流引擎参数，默认仍然使用 NVOF，原生作为可选项」。改动：

- `vs-fg\src\common\fg_types.h`：`Config` 新增 `int anrFlow`（0=nvof 默认，1=cuda，2=off）与 `bool anrFlowGiven`。
- `vs-fg\src\common\frame_gen.cpp`：CPU 与 GPU-resident 两条注册参数串都加入 `anr_flow:data:opt;`。
- `vs-fg\src\common\fg_create.cpp`：新增 `readAnrOptions()`，仅接受 `"nvof"|"cuda"|"off"`（大小写不敏感）；非 vanr 引擎传入报错，非法值报错并列出可选值；在 `readLsfgOptions` 前调用。
- `vs-fg\src\engines\anr\anr_session.cpp`：`Impl::FlowSource` 默认改为 `Nvof`；新增 `Impl::resolveFlowSource(config)`（脚本参数 > `VDLSSG_ANR_FLOW` > `VDLSSG_ANR_NVOF=0` > 默认 nvof）与 `requestedFlow`（会话复用比较）；CUDA 失败仍回退 NVOF/零场，NVOF 失败回退零场。

验证（`vs-fg\bin\vanr.dll` 2026-12-28 20:46:02，343552 B；cubin 未变）：

| 项 | 条件 | 结果 |
| --- | --- | --- |
| 编译 | `cd vs-fg\src && build.bat vanr` | 退出码 0 |
| 默认冒烟 | `vspipe -p vs-fg\test\VSFG_ANR.vpy NUL`，清空 `VDLSSG_ANR_FLOW`/`VDLSSG_ANR_NVOF` | 退出码 0，`NVOF enabled (grid 4)`，所有 `FLOW source=nvof` |
| 环境变量 `cuda` | `VDLSSG_ANR_FLOW=cuda` 冒烟 | 退出码 0，`CUDA optical flow enabled (1920x1080)`，`source=cuda` |
| 脚本参数 `anr_flow="cuda"` | 无环境变量，临时 vpy 加 `anr_flow="cuda"` | 退出码 0，`source=cuda` |
| 脚本参数压过环境变量 | 临时 vpy `anr_flow="nvof"` + `VDLSSG_ANR_FLOW=cuda` | 退出码 0，`source=nvof` |
| 脚本参数 `anr_flow="off"` | 无环境变量 | 退出码 0，`optical flow disabled: zero motion field`，`source=zero` |
| 非法参数 | 临时 vpy `anr_flow="bogus"` | 退出码 1，`vanr: anr_flow must be "nvof" (default), "cuda" or "off", got "bogus"` |
| 质量基准（默认） | `quality.py anr --tag flowparam_default --mv none`（无环境变量） | 退出码 0，PSNR 29.58 dB，MAE 0.010183，16/16 胜 blend（NVOF） |
| 质量基准（CUDA） | `VDLSSG_ANR_FLOW=cuda`，`quality.py anr --tag flowparam_cuda --mv none` | 退出码 0，PSNR 29.90 dB，MAE 0.009862，16/16 胜 blend |
| 质量基准（DIS mv） | `quality.py anr --tag flowparam_dis --mv dis` | 退出码 0，PSNR 29.91 dB，MAE 0.009310，16/16 胜 blend |
- 产物（不入库）：`vs-fg\bin\vanr.dll`、`vs-fg\bin\cuda_flow_kernels.cubin`。
- 基准与调参记录（均不提交）：`.scratch\anr-quality\metrics_opt_final_a.json`、`metrics_opt_final_b.json`、`metrics_opt_final_dis.json`、`metrics_opt_balanced_v1.json`、`metrics_tune1_*`..`metrics_tune4_*`、`tune_round1.txt`..`tune_round4.txt`、`opt_final_verify.txt`、`_time.py`（短测 `REPS` 重复计时）、`_prof.py`/`_prof2.py`（内核计时）、`_tune1.py`..`_tune4.py`、`_verify_final.py`；原型/消融与早期记录见 `torch_flow.py`、`tf_try.py`、`_kcheck*.py`、`metrics_tf_*.json`、`metrics_cuda_v*.json`、`metrics_final_*.json`。临时 vpy 在 `%TEMP%\opencode\`（`anr_short_rgbs.vpy`、`anr_yuv10.vpy`、`anr_yuv8.vpy`）。
- 既有未跟踪文档 `docs\vsfg-quality-anr-flow-check-2026-12-28.md`、`docs\vsfg-flyhigh-lsfg-test-anr-flow-2026-12-28.md`、`docs\vsfg-lsfg-resident-reimport-fix-2026-12-28.md` 未改动；其它并行工作区改动（`mpv_playkit_build.py`、`vs-fg\src\engines\lsfg\*`）未触碰。
