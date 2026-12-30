# AnimeJaNai (libaji) 的 RIFE 接进 k7：现状

结论先行：**上游没有 VapourSynth 插件**，也拿不到可复现的二进制（release 由作者手工构建上传）。
所以自己写了 VS 插件并**从引擎源码构建 libaji**，代码独立成仓库：

- 插件 + 构建脚本：`E:\code\dlssg-vfi\vsaji`（github.com/o5-null/vsaji，MIT）
- k7 接入：`E:\code\dlssg-vfi\k7sfunc` 的 `RIFE_AJI`（`src/k7sfunc/mod_memc.py:1095`）
- 打包产物：`vsaji/dist/aji/` → 播放器 `<包根>\vs-plugins\aji\`，其中的 `vsaji.dll` 单独进
  `Lib\site-packages\vapoursynth\plugins\`（见 DECISIONS 第 17 条）

本文只留结论与对接约定；构建细节看 vsaji 的 README。

## 1. 上游事实（研究记录）

- `the-database/mpv` 是带 `vf_animejanai` 的 mpv fork，`license: NOASSERTION`，release **只有
  Linux**；Windows 构建在 `the-database/mpv-winbuild`（整只 mpv，不是滤镜）。
- 那个"滤镜"是 mpv 的 `video/filter/vf_animejanai.c`，由 `meson.build:1448-1450` 在
  `cuda-hwaccel` 可用时**静态编进 mpv**，没有任何运行期加载机制；mpv 的 `mp_filter`/`mp_image`
  是内部 ABI，不能做成跨版本 DLL。所以 `--vf=animejanai` 只存在于那只预编译 mpv 里。
- 29 个 `the-database` 仓库里没有任何 VapourSynth 插件仓库；能复用的只有它的
  `video/filter/aji.h`（C ABI，`AJI_API_VERSION 9`）和 `vf_animejanai.c`（LGPL，作参考）。
- 引擎 `the-database/animejanai-inference` 的 Windows 二进制是手工构建上传的，
  `docs/BUILD-WINDOWS.md` 有完整的源码构建流程 —— 我们走这条路，版本按 commit 钉死。

## 2. 我们这套的形态

```
vsaji.dll         VS 插件（本仓库写的胶水，MIT）
aji.dll              libaji dispatcher（上游 release v0.33.0）
aji_trt.dll          后端：CUDA 原生 RIFE 内核 + TensorRT 引擎路径（上游）
aji_dml.dll / aji_vk.dll  DirectML / Vulkan 后端（上游，随包但本宿主用不了）
aji_trtrtx.dll       TensorRT-RTX 后端（同样含原生内核；上游，默认随包）
cudart64_13.dll      CUDA 运行时
aji-runtime.json     {"format":1,"trt":"trt","trtrtx":"trtrtx"}
trt\                 nvinfer_11.dll 等（NVIDIA 公开包，含 cudart 副本）
trtrtx\              TensorRT-RTX 运行库（约 230 MB）
conf\                k7 按模型生成的 rife_only_<code>.conf
rife\                rife_v4.*.onnx
```

要点：

- 插件只声明/使用 `include/aji.h` 的 C ABI，**不复制、不改写引擎代码**；后端 DLL 直接取上游
  release（sha256 钉死），头文件从同一 commit 导出（只把 `AJI_EXPORT` 的 dllexport 去掉）。
  目录搜索、`aji-runtime.json` 预载、后端加载全部由 libaji 自己做。
- RIFE-only conf 下 `aji_configure` 返回 0；引擎默认走 `ajinative`（ONNX 直读 + CUDA 内核），
  **不建 TensorRT 引擎、不调 trtexec**，所以启动快。
- 运行时包校验要求 `trt\` 内有 cudart，只放在 `aji.dll` 旁边会拒绝启动。
- 扁平布局是为了 k7：`Version()` 同时报插件目录与它探测到的 `aji` 目录（同级 `aji.dll` 或
  下级 `aji\`），k7 优先按这个自报路径找 conf/模型，再退回 `vs-plugins\aji`。
- 插件在 `Version()["backends"]`/`["missing"]` 里报告**后端 DLL 的组成**（只查文件，不加载）；
  `backend=""`（auto）按 `CUDA+native=1` → `TensorRT-RTX` → `CUDA+native=0` 的梯队决定，
  必要时写临时 conf；DirectML/Vulkan 永远不会入选——DirectML 要 `ID3D11Device` +
  共享 D3D11 纹理（`aji_dml.cpp:2028`），Vulkan 要 `aji_create_vk` 的 `aji_vk_image` 帧
  （`aji_vk_frames.cpp:24`），本插件只有主机帧 + CUDA context。
- k7 侧默认传 `backend="cuda"`（规范名 CUDA 原生内核，`native=on`），生成的 conf 也写
  `backend=CUDA` + `native=on`；可覆盖为 `auto`/`conf`/`native`/`TensorRT`/`TensorRT-RTX`。
- TensorRT-RTX 后端默认随包（`aji_trtrtx.dll` + `trtrtx\` 运行库，约 230 MB）：conf 写
  `TensorRT-RTX` 或用 `backend="TensorRT-RTX"` 时才走这条链，加载失败 dispatcher 会回落 `aji_trt`。
  `backend=` 可强制后端、强制 CUDA 原生（`native`/`cuda`）或限定 `conf`。

## 3. 插件接口

```python
core.vsaji.Rife(clip, conf, rife_model_dir, factor=2, device=0,
                   matrix=-1, range=-1, scene_prop=1, lib="", fps=25.0, backend="")
```

| 参数 | 含义 |
| --- | --- |
| `conf` / `rife_model_dir` | RIFE-only conf 与 `rife_v4.*.onnx` 所在目录 |
| `factor` | 2..16；时间轴 `src = n / factor`、`t = (n % factor) / factor` |
| `scene_prop` | 1 = 读 `_SceneChangeNext` 传 scene 0/1；0 = 交 libaji 内建检测（-1） |
| `lib` | `aji.dll` 路径；空则用插件同目录的 `aji.dll`（不再做目录搜索，那是 libaji 的事） |
| `fps` | 只喂 conf 的 `chain_1_max_fps` 判定（必须大于源 fps） |
| `backend` | `""`/`auto` = 梯队 `CUDA+native=1` → `TensorRT-RTX` → `CUDA+native=0`；`conf` = 严格按 conf；`native`/`cuda` = `CUDA` + 强制原生；也可写后端名。k7 默认传 `cuda`；需要换后端时写临时 conf |

- 帧：`phase == 0` 或尾部直接 `copyFrame(a)`；`AJI_SCENE` 时同样输出 `a`。
- 格式：4:2:0 的 8bit（NV12）或 10bit（P010）；10bit 在收发时做 LSB↔MSB 位移。
- 输出帧数：`(源帧数-1) * factor + 1`（30 帧 2 倍 = 59 帧）。
- 实例内部一把锁串行：VS 并行取帧不会撞同一个 CUcontext。

同一个插件还注册了两个 1:1 滤镜：`Upscale`（超分/时序）与 `TemporalFix`（只做时序，链里必须有
`chain_1_temporal_fix_model`，k7 封装分别是 `UPSCALE_AJI`/`TEMPORAL_FIX_AJI`）：

```python
core.vsaji.Upscale(clip, conf, model_dir="", device=0, matrix=-1, range=-1,
                      lib="", fps=25.0, backend="")
core.vsaji.TemporalFix(clip, conf, model_dir="", device=0, matrix=-1, range=-1,
                          lib="", fps=25.0, backend="")
```

conf 换成带超分链的模板（`chain_1_model_1_name` = ONNX 文件名，不含 `.onnx`），输出尺寸取链
自报的 `w×h`。SPAN/SPANF3/Compact 有 CUDA 原生内核（RTX 3080 实测 720p Balanced 26.3 ms/帧、
Performance 10.8 ms/帧；1080p Balanced 57.2 ms/帧），整帧模型仍需能建 engine 的 TensorRT。
模型来源与打包方式见 vsaji 的 `README.md`「超分（Upscale）」。

时序模型（`temporalfix_s1/s2/s3`）也走这个滤镜：conf 加 `chain_1_temporal_fix_model=<模型名>`，
可选 `chain_1_temporal_fix_before_upscale=yes|no`（默认 no = 超分之后）与
`chain_1_temporal_fix_scene_threshold`（默认 0.150）。插件按 `aji_temporal_radius()` 的 r
滚动 `aji_ingest` 再 `aji_infer_seq`，seek/乱序时自动 reset。代价明显：720p HD_PERF 8.4 →
30.2 ms/帧，1080p 38.9 → 189.1 ms/帧（RTX 3080）。只加 `chain_1_temporal_fix_model`、
不给超分模型的纯时序链也支持（输出尺寸不变）。`Rife` 不接受这类 conf（它没有 `model_dir`）。

非时序链默认开 3 槽预取流水线（`aji_flush/aji_wait` 票据 + 每槽一套设备缓冲），把 CPU 侧的
打包/上传/回读和 GPU 计算叠起来。RTX 3080、无后台占用、native 内核下 200 帧均值：

| 场景 | 流水线开 | 关 | 加速（中位） |
|---|---|---|---|
| 720p → 1440p 8bit | 3.56 ms/帧 | 5.03 | 1.41×（1.56×） |
| 1080p → 2160p 8bit | 7.36 ms/帧 | 10.25 | 1.39×（1.64×） |
| 720p → 1440p 10bit | 4.55 ms/帧 | 6.66 | 1.46×（1.83×） |

输出逐帧哈希与关闭流水线时一致（顺序播放和跳帧/倒放混合顺序都比过）；`AJI_PREFETCH=0`
可关掉做对照。时序链不走流水线；RIFE（`Rife` 滤镜）也仍是单槽——`init` 里只有
`upscale_ && temporal_r_==0 && complete_pipeline()` 才给 3 槽，所以插帧路径的 1.00× 是设计
如此，不是流水线失效。k7 侧不需要改动。

## 4. conf 模板（k7 自动生成）

```ini
[global]
config_version=3
backend=CUDA
native=on
logging=no

[slot_1]
profile_name=k7 RIFE
chain_1_max_resolution=4096x2304
chain_1_max_fps=241
chain_1_rife=yes
chain_1_rife_factor_numerator=<factor>
chain_1_rife_factor_denominator=1
chain_1_rife_model=<code>
```

模型编码：`4.14` → `414`、`4.25_lite` → `4251`（4 位代码末位 1 = lite）、
`4.26` → `426`。**`component-rife 3.12.5` 里没有 4.25_lite**（lite 只有 4.12/4.13/4.14/
4.15/4.16/4.17/4.22），所以 `4251` 这个 k7 字面量在该模型包上找不到文件。

## 5. k7 侧

- `src/k7sfunc/mod_aji.py`（原 `mod_memc.py` 的 AJI 段）`RIFE_AJI(input, model, ensemble, fps_in, fps_num,
  fps_den, sc_mode, gpu, backend="cuda")`：`_aji_runtime_dir()` 依次看 `AJI_DIR` →
  `Version()["aji"]` → 插件同级/上级 `aji\` → `<包根>\vs-plugins\aji` → 生成/复用 conf →
  调 `core.vsaji.Rife` → `AssumeFPS(fps_in * factor)`；非整数倍率直接报错。
- `UPSCALE_AJI(input, model="hd_perf", gpu, backend="cuda")`：短名（`hd_perf`/`hd_bal`/
  `hd_perf_sharp`/`hd_bal_sharp`/`sd`）或完整 ONNX 名 → 写 `conf\upscale_<name>.conf` →
  `core.vsaji.Upscale`；模型在 `aji\models\`。
- `TEMPORAL_FIX_AJI(input, model="s1", scene_threshold=0.150, before_upscale=False, gpu,
  backend="cuda")`：短名 `s1`/`s2`/`s3` → `conf\tfix_<name>.conf` → `core.vsaji.TemporalFix`。
  1 帧进 1 帧出、尺寸/帧率不变，因此随便叠：`TEMPORAL_FIX_AJI(RIFE_NV(...))`、
  `TEMPORAL_FIX_AJI(UPSCALE_AJI(...))` 都成立。
- `PLAYKIT_MEMC(..., temporal_fix="off")`：插帧完成后按 `s1/s2/s3` 自动叠时序修复；
  `PLAYKIT_TEMPORAL_FIX(input, model, scene_threshold, gpu)` 是失败即原样返回的安全封装。
- `mpv/portable_config/vs/MEMC_RIFE_AJI.vpy`：`_here` 递归找 `vs-plugins`、`AJI_*` 环境变量。
- `FORK.md:31` 一行改动说明；`doc/Windows.md:585` 起是用户文档。

## 6. 限制

- 每帧一次主机↔设备拷贝：VS 帧在系统内存，拿不到解码器的 GPU 帧句柄；mpv 内置滤镜的零拷贝
  路径这里做不到。4K 输出一次往返约 10 ms（回读 + 拆分占大头），预取流水线只能把它和 GPU
  计算重叠、省不掉拷贝本身。
- 只支持 4:2:0 8/10bit；其他格式先转。
- `Rife` 只吃 RIFE-only conf；带超分链或 `chain_1_temporal_fix_model` 的 conf 请改用同插件的
  `Upscale`（k7 封装：`UPSCALE_AJI`）。`Rife` 没有 `model_dir`，链里其它模型找不到文件时
  整条链不激活。
- `aji_trt.dll` 仍链接 nvinfer（CUDA 原生内核与 TensorRT 后端在**同一个** DLL 里），TensorRT
  运行时必须在 `trt\` 里（`aji-runtime.json` 指路，别手写 PATH）；缺 `nvinfer_11.dll` 时整个
  后端加载失败（error 126），即使 conf 只走原生内核。`Version()["missing"]` 会提前指出。
- 授权：插件 MIT、引擎保留所有权利。仅本机自用时无顾虑；对外分发不要把 libaji 打进包里，
  让使用者自己按 vsaji 的脚本构建。

### 6.1 RIFE 不能多 lane 并发（CPU 路径实测，2026-12-30）

「RIFE 单对 ~8 ms 能不能用多 context/多 stream 的 lane 并发吃掉」的结论是**不能**，原因是
libaji 的 RIFE native 内核整段捕获成 **per-context CUDA Graph**（`aji_cuda.dll` 里有
`CUDA frame graph`、`captured updatable frame graph` 等字符串），一个 graph 实例无法被
并行的 launch 交错，而且共享同一个 CUDA context 时 GPU 工作会排队。RTX 3080 / 1080p /
rife_v414 native 实测（`C:\Users\benben\AppData\Local\Temp\opencode\aji_concurrency.py` 等，
16 iters 均值）：

| lanes | 每 pair 墙钟 | 每 lane 时间 | 有效吞吐 |
|---|---|---|---|
| 1 | 7.73 ms | 7.68 | 1.00× |
| 2 | 14.62 ms | 14.56 | 1.01× |
| 3 | 21.74 ms | 21.68 | 1.00× |
| 4 | 28.89 ms | 28.81 | 1.00× |

- 单 context 内 3 对排队（`aji_flush` 票据后 `aji_wait`）也是 8.11 ms/pair，无重叠。
- 用 `cuEventRecord` 量两路 context 的 event 段：单独 8.2/8.4 ms，同时在飞时各 15.3 ms
  ——两路互相排队，不是并行。
- 两个**独立 CUDA context**（`cuCtxCreate`）更差：第二路几乎不工作。
- 直接调 `aji_cuda.dll` 与走 `aji.dll` dispatcher 结果一致（1.01× / 1.06×）。
- native=off（TensorRT 路径）跑不出来（`configure=0`、0 ms），不可作为对照。
- **多进程（各自一个完整引擎 / 一个 CUDA context）同样不并行，反而更慢**：procs=1 10.75 ms/pair，
  procs=2 20.35 ms/pair（per-proc 各 20.16/20.35），procs=4 38.96 ms/pair（`aji_multiproc.py`，
  子进程依次初始化后用 ready/go 文件对齐起跑）。两条进程各有一个独立 CUDA context，仍互相排队
  ——说明串行不是同进程共享 context 造成的，而是 libaji 的 RIFE native 运行本身在 GPU 上
  没有可并发的空间（或整段一步跑完后才放行）。多开还会多出模型/引擎常驻显存，不划算。
- 唯一实测有效的是 `aji_infer_rife_ids`：帧身份 ids 复用 b→下一对 a 的特征，7.7 → 7.2 ms/pair
  （~6–8%，非流水线化）。`aji_rife_ids_supported() = 1`，但 vsaji 目前没接。
- `aji_infer_rife_with_scene` 传 `scene=-1` 实测只花 0.67 ms 返回（异步），与 `aji.h` 里
  「documented synchronous exception」的注释不符，靠 scene 读回不能省时间。
- 附带结论：`aji_infer_rife_with_scene` 本身只花 ~0.1 ms（只是派发），8 ms 全在
  `cuStreamSynchronize` 等 GPU 完成上。

所以 RIFE 的 8 ms 是内核本征耗时，不是可被「多 lane」隐藏的等待。要做并发只能等上游把
graph 拆成多个可并行的实例（或 native 内核内部去掉全局序列化），vsaji 侧能做的是：
把 `aji_infer_rife_with_scene` 的调用换成 `aji_infer_rife_ids`（小收益）、以及保持单槽串行。

#### 6.1.1 nvidia-smi / Nsight Systems / Nsight Compute 的附加证据

- 连续跑 806 对、100ms 采样 nvidia-smi（`aji_util_probe.py`）：`utilization.gpu` 平均 **96%**、最高
  100%；`utilization.memory` 52%；功耗平均 **265W**（最高 291W）；SM 频率 1880MHz。
  即 RIFE 期间 GPU 确实一直有 kernel 在跑、而非「跑一下歇一下」。注意 `utilization.gpu`
  只表示「至少一个 kernel 在跑」的时间占比，**不直接等于 SM 占用率**。
- **更正（2026-12-30 晚）：之前「nsys/ncu 抓不到 RIFE kernel」是测试脚本布局错误造成的误判。**
  旧脚本 `aji_nsys_run.py` 把 NV12 chroma 平面写成 `stride = w/2`、分配 `(w/2)*(h/2)`，调用在
  `rife staging copy failed`（返回 -4）处就失败，RIFE kernel 根本没执行，所以 nsys/ncu 只看到
  `k_fill_plane` / `k_rife_consts`；「libaji 用 `cuGetProcAddress` 绕过 CUPTI」的推断不成立。
  修正 chroma 布局（`stride = w`，分配 `w*(h/2)`）后，nsys 2026.6.1 / ncu 2026.4.1（管理员）都能
  完整抓到每对 88 个 kernel（`--cuda-graph-trace=node` / `--graph-profiling node`）。
- **ncu 实测（`aji_ncu_run.py`：3 次预热后 `cudaProfilerStart` 跑 1 对；ncu 默认锁频 1.69GHz）**：
  88 个 kernel 合计 **7.374 ms**（与 §8 引擎侧 7.38ms、boost 6.85ms 一致）。按族：
  `k_gconv` 79 次 **5.783 ms（78.4%）**、`k_gather` 4 次 **1.173 ms（15.9%）**、`k_final` 0.204 ms、
  `k_pre_fused` 2 次 0.135 ms、`k_post_fused` 0.072 ms、`k_fill_f16` 0.008 ms；`k_gconv_reduce`
  含在 gconv 时间内（每层约 0.010 ms）。按阶段：encoder 2×0.633=1.266ms，block0(s8) 0.510ms，
  block1(s4) 0.828ms，block2(s2) 1.772ms，block3(s1) 2.568ms，final+pre+post 0.419ms。
- **算力/带宽/占用（ncu）**：大卷积 `Compute (SM) Throughput` 45–51%（代表 96→96 conv：
  Tensor 管线 45%，Memory 298GB/s / 40% 峰值带宽，L1 命中 81%，L2 命中 73%，issue slots 26%，
  每 scheduler 活跃 warp 7.35、可用 0.48，**72% 周期无可发射 warp**；warp 每指令 26.3 cycle 中
  **14.3 cycle（54.5%）在等 L1TEX 全局 load 的长记分板**——内存延迟受限，不是算力或带宽受限）；
  encoder conv 58–61% SM；低分辨率 block0/1 只有 19–39% SM、occupancy 17–25%、grid 216–272 块
  = 0.5–0.7 wave（欠填充）；`k_gather` s2：**Max Bandwidth 93.7%（692.7GB/s）、L2 命中 22.5%**，
  DRAM 带宽跑满（双线性/步长采样导致分散读）；`k_final` SM 83%、occupancy 95%（高效）。
  总有效算力：210.9 GFLOP / 7.374ms = **28.6 TFLOPS**（boost 6.85ms → 30.8），约为 3080
  fp16 tensor 峰值（235 TFLOPS @1.69GHz）的 12%。
- **8ms 不是理论最高性能**：RIFE 4.14 1080p 约 **210.9 GFLOP**（5.3M 参数、每 block 8 个 residual
  conv）；理论算力下限 ~0.9ms、gather 带宽下限 ~1.1ms、理论总下限 ~2.2ms。瓶颈在 kernel 内部
  （gconv 单缓冲 smem、每 tap `__ldg` 读权重导致长记分板延迟；低层小网格欠填充；gather 带宽），
  不在「不能拆分利用 GPU」：kernel 网格已铺满 68 SM、GPU busy 96–99%、两路并发吞吐 1.00×，
  RIFE 4 个 block×8 个 residual conv 是顺序链。它已比同机 TRT 11.4（16.6ms）、TRT-RTX（11.7ms）、
  vs-mlrt（21.3ms）快 2.4–3×；同内核在 5090 上 2.6–2.9ms，与算力比一致。实际优化（双缓冲/权重
  预取/提升低层并行/gather 合并）乐观估计 1.5–2×（4–5ms）。
- 注：`AJI_NATIVE_PROFILE=1` 的逐层时间在 eager 模式下受 CPU launch 间隙污染（同层两次运行可差
  5–10 倍，total 13–17ms），不可用于逐层归因；逐层数据以 ncu 为准。另外本机存在后台 GPU 占用，
  墙钟 10–17ms/pair 波动大，固定 benchmark 需看 ncu 或核对 nvidia-smi 时钟/功耗。

## 7. mpv 侧：一个脚本、一条滤镜

mpv 的 `vf_vapoursynth` 同时只能存在一个实例（`mpv-src/video/filter/vf_vapoursynth.c:582`
在销毁时断言 `!p->in_node_active`），所以「补帧 + 超分 + 时序」不能靠 `vf append` 叠三条链，
必须写进同一个 vpy、由 VS 内部节点串联。

`mpv/portable_config/vs/MIX_AJI.vpy` 就是这个脚本：

```python
Framegen = "vaji"    # vaji|vdlssg|vxessfg|vvfg|vfsr4|off —— 补帧层用哪个引擎
Stages = "f"         # f/u/t 的组合，顺序固定：补帧 → 超分 → 时序
```

- 面板 `scripts/k7f_vpypar.lua` 只维护**一条** `vapoursynth` 滤镜，参数写在 `user-data`
  （`stages=fut;framegen=vaji;rife_model=4.14;upscale_model=hd_perf;tfix_model=s1;device=auto…`）。
  切层/切引擎只是重建这一条，不改脚本文件，也不需要「实时生成 vpy」。
- 键名用长名（`rife_model`/`upscale_model`/`tfix_model`/`device`），`mod_vpy.py` 的
  `_normalize_ud()` 把它们映射回内部短名，单层脚本的旧键（`model`/`model_upscale`/`gpu`）仍然有效。
- vsfg 与 aji 同脚本已双向验证：mpv 里 480x360 源输出 `960x720`（DLSSG 2× 后 aji 超分 2×），
  VS 级（`core.vdlssg.FrameGen` → `core.vsaji.Upscale`）逐帧哈希正常。
- 旧的单层脚本（`MEMC_RIFE_AJI.vpy` / `MIX_UPSCALE_AJI.vpy` / `MIX_TFIX_AJI.vpy`）保留兼容，
  面板会把它们替换成 `MIX_AJI.vpy`。
- 右键菜单预设（`mpv-playkit/manifests/config.yml` 的 `aji_rife/aji_upscale/aji_tfix/aji_stack`）
  不再写 `vf set` 命令，而是 `script-message-to k7f_vpypar set …` + `apply`，由面板统一建链。

### 7.1 换滤镜时 mpv 断言：插件没放 `mapGetNode` 的引用（已修）

现象：只要链里有 vsaji，**任何**销毁路径都会 abort——播放中替换/清空 vf、换片、正常退出，
mpv 的 debug 构建弹 `Assertion failed! … vf_vapoursynth.c Line: 582 Expression: !p->in_node_active`
（用户看到的是弹窗；无窗口测试里表现为 `pipe EOF`、日志停在 `all requests terminated`、
没有 `uninitialized.`）。纯 `std.Expr` 三层链 0% 触发，单层 aji 100% 触发，与预取环
（`AJI_PREFETCH=0` 仍崩）、与几层、与是否正在播放都无关。

根因：`plugin.cpp` 的 `chainCreate()` 用 `mapGetNode(in, "clip")` 拿到一份输入节点引用，存进
`AjiData::node`；`createVideoFilter2()` 的 deps 另持一份。成功路径只 `mapSetNode()` +
`freeNode(outNode)`，销毁回调 `rifeFree()` 也不放 `d->node` → 每个实例对上游节点永久多持
一个引用，上游节点 refcount 不归零，VS 不会调用输入滤镜的 free 回调，
`p->in_node_active`（`vf_vapoursynth.c:649` 置 true、`:541` 置 false）永远是 true。
`destroy_vs()` 在 `drv->unload(p)` 之后立刻断言，必炸。

修法（`vsaji/src/plugin.cpp`，`rifeFree()` 开头）：

```cpp
if (d->node) { vsapi->freeNode(d->node); d->node = nullptr; }
```

不要改 mpv：删断言只是把确定的 abort 换成 UAF，等 `in_node_active` 变 false 则永远不会变。
面板侧也不必（也无从）规避时机——`vf set ""`、先 pause、`vf remove`+`vf add` 都只是多撞一次。

验证（`--vo=null` 与真窗口 `--vo=gpu` 都跑过）：`uninit` 从 0 变 1；播放中整链替换耗时
0.08 s、帧号继续涨；播放中清空 vf 0.07 s；面板 400 帧内连切 5 次 stages/framegen，3 条
`uninitialized.`、无断言。`vsrife/src/plugin.cpp:281-302` 是同一处泄漏的模板，若那条链在用
需同样处理。

排查工具：`VSAJI_TRACE=<文件路径>` 会追加 `free: …` / `clear: …` 阶段日志（`src/aji_debug.h`，
不设环境变量时零开销）；mpv 侧可用 `--input-ipc-server` + `set_property vf` 在播放中复现。


