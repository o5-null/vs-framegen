# LSFG 切镜识别机制与真实番剧素材测试（2026-12-30）

## 1. 结论摘要

- **LSFG 引擎本身不做切镜检测**：本地 lsfg-vk（v2.1.0）只负责光流插帧，没有 scene/cut 判定；切镜识别由 vs-fg 插件的公共层完成。
- **插件内建算法是 HOG（方向梯度直方图）**：默认 `scene_threshold=0.12`，无外部 `_SceneChangeNext` / `_SceneChangePrev` 属性时才启用；有外部属性时属性优先。
- **HOG 在真实番剧上召回率很低**：4 个有效样本、60 个视觉确认的孤立硬切，HOG@0.10 只命中 16 个（27%）。主要漏检原因有两类：
  1. `min_coverage=0.05` 覆盖率门限把黑场帧（覆盖率 0）和平涂特写（0.047/0.049）直接归零；
  2. 即使覆盖率正常，平涂动画里不同人物特写的梯度方向分布几乎一样，原始 HOG 距离只有 0.011–0.096，远低于 0.10；亮度均值也几乎不变（如 ToaruItem 260 两帧均为 0.555），但内容/边缘差明显。
- **单纯去掉覆盖率门限只能把召回从 16/60 提到 22/60（37%）**，无法解决平涂动画方向直方图退化的问题；必须与亮度/结构/颜色类特征组合，或依赖外部场景属性。

## 2. LSFG / vs-fg 切镜链路

- 上游 lsfg-vk 克隆位于 `E:\code\dlssg-vfi\.scratch\lsfg-vk`（commit c75507c）：`pipeline.cpp:903` 固定时间戳 `(index+1)/(total+1)`，无 scene/cut/confidence 逻辑；`uiThreshold=0.5` 只是 UI 检测；`hooks.cpp` 只拦截 present/swapchain，无帧差判断。
- vs-fg 公共层：
  - `vs-fg/src/common/fg_pair.cpp:136-190` `decidePairFromMeasure`：优先读 `_SceneChangeNext` / `_SceneChangePrev`，存在外部 `sceneMode=1` 后不再跑内建检测。
  - `vs-fg/src/common/fg_scene.cpp:123-273` `measureScene`：4px 步长采样亮度，9 bin 无符号梯度方向直方图，`minMag=0.02`，覆盖率 `<5%` 或能量 `<=1e-8` 返回 `hog=0`；距离 `hog = 0.5*Σ|pA-pB|`，`>= scene_threshold`（默认 0.12）判切镜。同一趟还计算 32×32 块最大亮度差 `blockMax`，`< duplicate_threshold`（默认 0.005）判重复对。
  - 切镜命中后不调用引擎，hold 前一帧并打 `_DLSSGSceneCut=1`；GPU 驻留路径用设备侧 `gpu::measurePair`（CUDA kernel 回读 `VfgGpuMeasure`，算术与 CPU 一致）。
- 外部属性入口：k7 `GPU_SCENE` / `SCDetect2` / `std.SCDetect` 可写 `_SceneChangeNext`；`MEMC_LSFG_3.1.vpy` / `MEMC_LSFG_4.0.vpy` 当前只传 `scene=Scene`，没有显式插入 `GPU_SCENE`。

## 3. 测试方法

- 测试脚本（临时）：`C:\Users\benben\AppData\Local\Temp\opencode\hog_drama_bench.py`、`hog_gate_eval.py`、`make_cut_sheets.py`。
- 复用 `bench/src/real_data_bench.py` 的 CUDA 硬解与 `bench/src/scene_algos.py` 的检测器复刻，统一输出 10bit 亮度平面，每段取 480 帧，起点 1000 帧。
- 样本（`D:\番剧`）：
  - `番剧-TANKCHAIR`：`[LoliHouse] TANK CHAIR - 04 ...mkv`
  - `番剧-Horemajo`：`[Nekomoe kissaten&LoliHouse] Horemajo - 02 ...mkv`
  - `番剧-ToaruItem`：`[LoliHouse] Toaru Anbu no Item - 01 ...mkv`
  - `番剧-Ramparts`：`The.Ramparts.of.Ice.S02E06...mkv`（实际是动画，不是实拍）
  - 跳过的损坏/占位文件：SAKAMOTO DAYS - 01（0 字节）、Ghost in the Shell SAC_2045 - 01（文件头全 0）。
- 真值定义：以 `plugin-new`（减均值 MAE）`>=0.12` 且前后相邻边界 `<0.10` 的孤立峰作为硬切候选，再用缓存帧拼图人工目视核对。排除连续爆闪/条纹运动段（TANKCHAIR 280–324、Ramparts 170–250），避免把“HOG 对闪光不敏感”误算成漏检。
- 对照检测器：`plugin@0.12`（原始采样 MAE）、`plugin-new@0.12`（减均值 MAE）、`content-edge@27/255`、`comp-mae@0.20`、`hog@0.10` 以及不同覆盖率门限的 HOG。

## 4. 测试结果

### 4.1 HOG 召回（孤立硬切）

| 样本 | 孤立硬切数 | HOG@0.10 命中 | 召回 | 漏检主因 |
|---|---:|---:|---:|---|
| TANKCHAIR | 11 | 4 | 36% | 4 个黑场帧覆盖率 0 + 2 个平涂特写覆盖率 0.047/0.049 |
| Horemajo | 11 | 6 | 55% | 5 个覆盖率正常（0.15–0.19）但原始 HOG 距离仅 0.011–0.043 |
| ToaruItem | 33 | 2 | 6% | 31 个覆盖率 0.28–0.46，原始 HOG 距离仅 0.011–0.096 |
| Ramparts | 5 | 4 | 80% | 1 个同构图硬切，hog=0.066 |
| **合计** | **60** | **16** | **27%** | |

### 4.2 覆盖率门限消融

| 检测器 | TP | FN | FP | 召回 | 精确率 | F1 |
|---|---:|---:|---:|---:|---:|---:|
| `hog@0.10`（gate=0.05，现默认） | 16 | 44 | 29 | 0.27 | 0.36 | 0.30 |
| `hog(gate=0.005)@0.10` | 18 | 42 | 30 | 0.30 | 0.38 | 0.33 |
| `hog(gate=0)@0.10` | 22 | 38 | 34 | 0.37 | 0.39 | 0.38 |
| `plugin@0.12` | 59 | 1 | 143 | 0.98 | 0.29 | 0.45 |
| `plugin-new@0.12` | 60 | 0 | 145 | 1.00 | 0.29 | 0.45 |
| `content-edge@0.106` | 60 | 0 | 209 | 1.00 | 0.22 | 0.36 |
| `comp-mae@0.20` | 23 | 37 | 64 | 0.38 | 0.26 | 0.31 |

注：真值候选由 `plugin-new` 的孤立峰筛选后人工目视确认，因此 `plugin-new` / `content-edge` 的高召回带有选择偏差，仅用于定位 HOG 漏检原因，不能当作公平的算法排名。FP 包含 TANKCHAIR 280–324、Ramparts 170–250 的连续条纹/动作段；这些段是否应判切镜取决于产品取舍，本表主要用召回和漏检原因定位 HOG 缺陷。

### 4.3 典型漏检帧

- TANKCHAIR 223/240/258/278：黑场 → 画面硬切；两帧覆盖率 `(0.083, 0.000)`、`(0.407, 0.000)` 等，现实现直接返回 0；原始 HOG 距离 0.669/0.500/0.500/0.500。
- TANKCHAIR 392/436：海报/特写 → 人脸/群像，覆盖率 0.049/0.047 刚好低于 0.05，原始距离 0.217/0.206。
- Horemajo 166/178/180/182/185：人物特写互相切换；覆盖率 0.15–0.19，原始 HOG 距离 0.011–0.043；`plugin-new` 0.15–0.32、`content-edge` 0.15–0.37。
- ToaruItem 260–332、434–461：每 3 帧一次的真实快速蒙太奇；两帧亮度均值几乎相同（如 260 为 0.555/0.555），覆盖率 0.28–0.46，原始 HOG 距离 0.011–0.096；`plugin-new` 0.12–0.15、`content-edge` 0.14–0.18。
- Ramparts 398：同构图切换，hog=0.066；`plugin-new` 0.292、`content-edge` 0.324。

## 5. 修复建议

1. **不要把 HOG 单独作为唯一内建判据**。HOG 适合“高纹理 + 方向分布剧变”的硬切和抗闪光，但在平涂动画、黑场/渐隐、同构图切换上系统性漏检。
2. **拆分覆盖率门限语义**：黑场/纯色帧不应简单返回 0，而应作为独立候选（亮度接近黑 + 相邻帧有明显内容变化 → 判切镜）；平涂特写的门限建议下调到 0.01–0.02，或改用自适应门限（相对该帧能量/边缘像素数）。
3. **加入亮度/结构/颜色特征做融合**：`plugin-new`（减均值 MAE）、`content-edge`、`blockMax`、颜色直方图等对平涂动画更敏感；用三帧/孤立峰规则（前后邻域低变化）抑制爆闪与条纹运动段的连续误报。
4. **保留外部属性优先路径**：对番剧/影视内容，离线或预处理用更强检测器（如 TransNetV2 或 k7 `GPU_SCENE`）写 `_SceneChangeNext`，让插件直接读取，是当前最稳的方案。
5. 后续改动应补一组真实番剧回归样本（本次 4 个样本 + 人工标注帧号），避免只用合成片源评估导致 HOG 指标虚高。

## 6. 优化实现与验证（2026-12-30 已落地）

- **代码改动**：
  - `vs-fg/src/common/fg_scene.h`：`SceneMeasure` 增加 `mae`、`corr`、`whiteFlash`；新增 `isWhiteFlash()` 与共享判定 `sceneCutFromMeasure()`（HOG 主判据 + `corr/mae` 回退，阈值按 `threshold/0.12` 缩放，`<=0` 或 `>=1` 关闭）。
  - `vs-fg/src/common/fg_scene.cpp`：CPU 采样 band 内累加 `sumA/sumB/sumA2/sumB2/sumAB/sumAbsDiff`，在 HOG 覆盖率早退之前计算 `mae/corr/whiteFlash`。
  - `vs-fg/src/common/vfg_measure.h`、`vs-fg/src/gpu/gpu_stage.cpp`、`vs-fg/src/engines/ngx/dlssg_kernels.cu`、`vs-fg/src/engines/vfg/yuv_kernels.cu`：GPU 结构体扩展亮度累加字段，两份 `scene_measure` kernel 用 warp shuffle 归约 + 少量 shared/global atomicAdd 填充；主机端按与 CPU 相同的公式计算。
  - `vs-fg/src/common/fg_pair.cpp`、`fg_filter.cpp`：切镜判定统一调用 `sceneCutFromMeasure()`；`fg_schedule.cpp` 的 `traceCut` 增加 `mae/corr/white` 字段。
- **验证结果**：
  - 构建：`cmd /c build.bat vdlssg vxessfg vvfg vlsfg` 通过（EXIT=0，两个 cubin 与四个 DLL 重新生成）。
  - 合成片（320×180，含方向切镜、平涂切镜、纯白闪光、重复帧）：CPU 与 `resident=2` GPU 驻留路径逐帧属性完全一致；切镜命中 3 个预期硬切，纯白闪光两对均不误判；`scene_threshold=1.0` 时 CPU/GPU 均无切镜。`vlsfg` 直接加载新 DLL 的合成片冒烟测试同样命中切镜对索引 `[1, 3, 5, 8]`，与 `vvfg` 结果一致。
  - 真实番剧（TANKCHAIR 10-bit HEVC，640×360 解码，起点 41.7s，240 帧）：CPU 与 GPU 均检出 `[62, 109, 141, 223, 225, 226, 228, 230]`，包含此前因覆盖率归零漏检的第 223 帧黑场硬切，且两条路径结果一致。
  - VFG D3D11 native bridge（`vfg_bridge_gpu.cpp`）：已同步新判据。保留 96 字节 HOG/计数缓冲，另加 `RWBuffer<float>` 按 16×16 线程组写入 6 个亮度统计量，主机端按 double 汇总后调用共享 `sceneCutFromMeasure()`。`test/probe/vfgbridge.cpp` 新增 pattern 3/4：均匀亮度变化（`hog=0, mae=0.5845, corr=0`）命中回退切镜；纯白闪光（`white=1`）不误判并正常插值；条纹 HOG 切镜仍为 `diff=1.000`。
