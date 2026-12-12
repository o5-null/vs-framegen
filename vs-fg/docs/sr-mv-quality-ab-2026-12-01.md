# SR 运动矢量画质影响 A/B 实测（2026-12-01）

## 问题

回答「SR 有没有 MV、影响大不大」。DLSS SR 的 `pInMotionVectors`（`sr_session.cpp:499`）理论上用于时域重投影，但缺量化证据：现有 `sr_smoke.py` 的 MV 是常量 (5,0) 场，只校验 finite/非平，不测画质。

## 方法

脚本 `test/sr_mv_ab.py`：

1. 合成高分辨率 GT（1280×720，高频锯齿+棋盘图案，带真实帧间位移）；
2. 2×2 box 下采样成 SR 输入（640×360）；
3. 构造匹配的 MV clip（`real` 给与位移匹配的值，`zero` 全零），两组装 clip 都走同一 mv 代码路径，只差数值；
4. `FrameGen(multi=1, sr=1280x720, camera=0, mv=...)` 纯超分放大回 HR；
5. 逐帧对 GT 算 PSNR/SSIM（skimage），跳过前 4 帧预热取均值。

NgxSession/SrSession 进程级单例，`real`/`zero` 当时分进程跑（同进程切配置会建第二个 SR feature 失败）。
按 2026-12-12 的约定，同进程切配置应当重建 SR 会话而不是失败，见 `AGENT.md`「参数变更」；本表的分进程
做法保留作原始测试记录。场景三种：全局平移、局部运动（静态背景+移动方块）、大位移局部运动（含反符号对照）。

## 结果

| 场景 | MV | D_LR(px/帧) | PSNR(dB) | SSIM |
|---|---|---:|---:|---:|
| 全局平移 | real | 2 | 17.502 | 0.7913 |
| 全局平移 | zero | 2 | **17.513** | **0.7924** |
| 局部运动 | real | 2 | **17.331** | **0.83857** |
| 局部运动 | zero | 2 | 17.311 | 0.83797 |
| 局部运动 | real(+) | 8 | 16.609 | 0.80517 |
| 局部运动 | zero | 8 | **16.945** | **0.81836** |
| 局部运动 | real(−) | 8 | 16.561 | 0.80315 |

## 结论

**在当前插件默认 camera=0 配置下，MV 对 SR 画质几乎没有影响**：

- 所有对照的 PSNR 差异 ≤ 0.34 dB、SSIM 差异 ≤ 0.013，且方向不一致（小位移下 zero 略优或持平，大位移下 zero 反而明显更优）；
- 反符号（real(−)）与正符号无改善，排除「符号给反」的解释；
- 即 MV 的数值（有无、正负、幅值）在 camera=0 下基本不改变输出。

这与机制一致：`camera=0` 时 `buildSrCamera`（`ngx_session.cpp:1414-1459`）给单位阵、ortho、jitter=0，运行库视为静止无抖动相机；`fitGlobalAffine` + `haltonJitter` 只在 `camera>=2` 时启用（`sr_session.cpp:683-687`）。相机矩阵中性时，时域累积权重极低，MV 的时域重投影价值无从发挥。

**证据边界（重要）**：

1. 这是「camera=0 下 MV 影响不大」的结论，**不能**外推为「MV 对 DLSS SR 不重要」。MV 的价值在 `camera>=2` 的完整时域重投影路径，那条路径无法用当前脚本触发（见下）。
2. 图案是合成高频信号，非真实渲染内容；结论反映相对差异，非绝对画质。

## 补测：修复 `camera` 参数解析后的 camera>=2 A/B

### 修复的 bug（已修、已编、已验证）
`camera` 参数此前注册却从未解析：`frame_gen.cpp:75` 注册了 `camera:int:opt`，但 `fg_create.cpp` 无 `mapGetInt(in,"camera")`（全 src 仅 6 处 mapGetInt：mode/sr_order/multi/log/gpu/force8bit），`config.camera` 只被读取（`sr_session.cpp:329`、`acquire` 的 :573）从未赋值 → 永远默认 0。

修复：`fg_create.cpp:439-443` 在 force8Bit 解析后补
```cpp
err = 0;
config.camera = int(vsapi->mapGetInt(in, "camera", 0, &err));
if (err) config.camera = 0;
```
重编 6 个 DLL（vdlssg/vxessfg/vvfg/vfsr4/vanr/sront）全部成功、无 error。铁证转绿：`SR_LOG=1 ... --camera 2` 日志现打印 `DLSS SR ready: 640x360 -> 1280x720, camera=2`。

### camera>=2 实测结果（local 场景，D_LR=2，WARMUP=4）
| camera | MV | PSNR(dB) | SSIM |
|---|---|---:|---:|
| 2 | real(+) | 19.253 | 0.86842 |
| 2 | real(−) | 19.499 | 0.87459 |
| 2 | zero | **19.668** | **0.87776** |
| 3 | real(+) | 19.253 | 0.86842 |
| 3 | zero | 19.668 | 0.87776 |

- camera>=2 的 local 场景 PSNR 约 19.x，比 camera=0 的 17.x 高约 2 dB → 完整相机矩阵 + Halton jitter 的时域路径确实提升整体画质。
- 但 real MV 仍不优于 zero：正符号低 0.42 dB，反符号低 0.17 dB，都够不到 zero；反符号改善但无本质变化。
- camera=3 与 camera=2 结果完全一致（camera>=3 只关 cameraMotionIncluded，local 场景无全局相机运动）。
- global 场景（整幅平移）camera=2：real(+)=15.619 / real(−)=15.598 / zero=15.600，三者 PSNR/SSIM 几乎一致（逐帧抖动大，合成锯齿图案在全局平移下时域对齐失效）。

### 补测结论
即便打通 camera>=2 完整时域路径，合成图案下 real MV 仍不优于 zero——符号（±）都试过、无本质改善。**画质提升来自相机矩阵/jitter 的时域累积，而非 MV 数值本身**。结合 camera=0 的数据，本插件 SR 路径中 MV 的画质价值很小。限制仍是合成图案非真实渲染内容。

## 补测二：真实渲染内容 A/B（去掉合成图案限制）

脚本 `test/sr_mv_ab_real.py`：读 `../../测试数据/test_60fps.mp4`（1920×1080/60fps）真实帧 → resize 到 1280×720 作 GT → 2×2 box 下采样到 640×360 作 SR 输入 → 用 Farneback 光流从相邻帧估计真实 MV（`curr2prev = -flow`，视频无 MV ground truth，光流是标准代理）→ 同样 real/zero 分进程跑 `FrameGen(multi=1)` → 对 GT 算 PSNR/SSIM。

为覆盖不同运动强度，用光流幅值扫描视频选了两个片段：start=300（平均光流幅值 1.37，近乎静止）与 start=810（幅值 14.29，剧烈运动）。

| 片段 | 运动幅值 | camera | MV | PSNR(dB) | SSIM |
|---|---:|---:|---|---:|---:|
| start=300 | 1.37（静止） | 0 | real | 36.204 | 0.99496 |
| start=300 | 1.37（静止） | 0 | zero | 36.199 | 0.99495 |
| start=300 | 1.37（静止） | 2 | real | 36.147 | 0.99528 |
| start=300 | 1.37（静止） | 2 | zero | 36.130 | 0.99525 |
| start=810 | 14.29（剧烈） | 0 | real | 32.480 | 0.97188 |
| start=810 | 14.29（剧烈） | 0 | zero | 32.462 | 0.97144 |
| start=810 | 14.29（剧烈） | 2 | real | 32.415 | 0.97431 |
| start=810 | 14.29（剧烈） | 2 | zero | **32.507** | **0.97512** |

### 真实数据结论
- 真实内容 PSNR 32–36 dB / SSIM 0.97–0.995，远高于合成图案的 17–19 dB → SR 在真实渲染内容上工作正常，合成实验的低分是图案本身高频难超分所致。
- **即便剧烈运动片段（start=810，光流幅值 14.29），real 与 zero 的 PSNR 差异仅 0.018 dB（camera=0）/ 0.09 dB（camera=2，且 zero 反而更高），方向不一致** → 与合成实验一致：MV 数值几乎不改变输出。
- 静态片段（start=300）real/zero 差异 < 0.02 dB，静止场景 MV≈0 本就无差别。
- camera=2 的 SSIM 略高于 camera=0（0.99528 vs 0.99496 / 0.97512 vs 0.97144），再次确认完整时域路径提升画质，但来自相机矩阵/jitter，非 MV。

### 证据边界（更新）
1. 真实 MV 用 Farneback 光流代理，非引擎原始 MV；光流估计误差可能削弱 MV 收益，但即便如此，0.018–0.09 dB 的差异远小于「MV 是关键」应有的量级。
2. camera=0 是插件默认配置，`camera>=2` 需显式传入（且本次修复了 camera 参数解析 bug 后才能生效）。
3. 三段实验（合成 camera=0/2、真实 camera=0/2）方向一致，结论稳健：**本插件 SR 路径中 MV 的画质价值很小**。

## 复现

```bash
cd E:\code\dlssg-vfi\vs-fg\test
python sr_mv_ab.py --mv real --scene global
python sr_mv_ab.py --mv zero --scene global
python sr_mv_ab.py --mv real --scene local
python sr_mv_ab.py --mv zero --scene local
set SR_DHR=16 && python sr_mv_ab.py --mv real --scene local
set SR_DHR=16 && python sr_mv_ab.py --mv zero --scene local
:: camera>=2 完整时域路径（需先修 camera 解析并重编 DLL）
python sr_mv_ab.py --mv real --camera 2 --scene local
python sr_mv_ab.py --mv zero --camera 2 --scene local
set SR_MVSIGN=-1 && python sr_mv_ab.py --mv real --camera 2 --scene local
:: 真实渲染内容 A/B（数据来自 ../../测试数据/test_60fps.mp4）
set SR_START=810 && python sr_mv_ab_real.py --mv real --camera 0
set SR_START=810 && python sr_mv_ab_real.py --mv zero --camera 0
set SR_START=810 && python sr_mv_ab_real.py --mv real --camera 2
set SR_START=810 && python sr_mv_ab_real.py --mv zero --camera 2
```

依赖：numpy 2.2.5 / VapourSynth R77 / scipy 1.16.3 / skimage 0.26.0 / opencv-python 4.12.0（真实数据脚本）。
