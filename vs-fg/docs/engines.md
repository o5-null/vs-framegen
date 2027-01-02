# 补帧引擎：XeSS-FG、NVIDIA VFG、AMD FSR4、ANR、FlyHigh Engine

`vs-fg` 现在是七个独立插件，一个 DLL 一个引擎，互不影响：装哪个用哪个，`multi` 上限与引擎包目录各自不同。

| 插件 | 引擎 | 产物 | 引擎包目录 | `multi` | 输入纹理 |
|---|---|---|---|---|---|
| `vdlssg.FrameGen` | NVIDIA DLSS-G（sm86 解锁） | `bin\vdlssg.dll` | `dlss45\` | 2–6 | RGBA16F |
| `vxessfg.FrameGen` | Intel XeSS-FG model 15/18 | `bin\vxessfg.dll` | `xessfg\` | 2–6（`provider=sm86` 时 2–4） | R10G10B10A2 |
| `vvfg.FrameGen` | NVIDIA Video Frame Generation | `bin\vvfg.dll` | `vfg\` | 2–8（单 context） | R10G10B10A2 |
| `vfsr4.FrameGen` | AMD FSR 4 帧生成（SmoothMyVideo 桥 + FSR runtime） | `bin\vfsr4.dll` | `fsr4\` | 2（固定） | RGBA16F（可退 RGBA8） |
| `vanr.FrameGen` | Apex Neural Rendering（D3D12） | `bin\vanr.dll` | `anr\` | 2–6 | RGBA16F |
| `vanrvk.FrameGen` | Apex Neural Rendering（Vulkan） | `bin\vanrvk.dll` | `anr\` | 2–6 | RGBA16F |
| `vflyhigh.FrameGen` | FlyHigh Engine（wgpu，Vulkan/DX12） | `bin\vflyhigh.dll` | `flyhigh\` | 2–8 | RGBA8（CPU 路径） |

七个插件共用同一份核心（`frame_gen.cpp` 入口 + `fg_create/fg_filter/fg_props/fg_scene.cpp`：帧映射、切镜检测、属性输出）与同一套参数，只有 `profiles.h` 的宏与 `*_session.cpp` 不同。想加新引擎，只需再写一个 session 类并加一个 profile。

同一段源（1080p sintel `Trim 90..113` = 24 源帧，RTX 3080，`test\engine_bench.py`，已排除引擎装载的预热帧）：

| 插件 | multi | 输出帧 | 耗时 | 每输出帧 |
|---|---|---|---|---|
| `vdlssg` | 6 | 144 | 0.97 s | 6.76 ms |
| `vxessfg` | 4 | 96 | 0.75 s | 7.78 ms |
| `vvfg` | 4 | 96 | 1.94 s | 20.17 ms |
| `vvfg` | 6 | 144 | 3.21 s | 22.32 ms |
| `vfsr4` | 2 | 48 | 0.44 s | 9.08 ms |

VFG 比 DLSS-G 慢约 3.5 倍（模型本身重；2026-12-02 起已改为单 context/single effect，见下文更正），FSR4 受桥的语义限制只能 2×。

参数（所有插件完全一致）：

| 参数 | 缺省 | 说明 |
|---|---|---|
| `multi` | 2 | 每对相邻帧插 `multi-1` 张，上限见上表 |
| `mv` | 无 | 可选光流剪辑（RGB(S)，2 或 3 平面，全尺寸或半尺寸），像素单位、第 k 帧指向 k−1 |
| `scene_threshold` | 0.12 | 只在源没有 `_SceneChange*` 属性时用：主判据仍是两帧亮度梯度方向直方图（9 bin 无符号，4 像素采样）的 L1/2 距离；另在同一采样网格上算 Pearson 相关 `corr` 与平均亮度差 `mae`，当 `hog < threshold` 且非纯白闪光、`mae >= 0.10*(threshold/0.12)` 且 `corr <= 0.75*(0.12/threshold)` 时也判切镜（补回黑场/平涂特写/同方向结构切镜）。纯白均匀帧（std<1e-3 且 mean>0.9）不触发回退，避免闪光误判；`threshold<=0` 或 `>=1` 关闭检测（1.0 是测试里的关闭约定） |
| `duplicate_threshold` | 0.005 | 重复帧判定：32px 块内亮度最大差低于它即复制前一帧、跳过引擎（`_DLSSGFallback=4`）。luma 归一化 [0,1]，0.005 ≈ 4.4 个 10bit 码值；0 关闭 |
| `proxy_dir` | `<DLL 目录>\<引擎包目录>` | 引擎包目录 |
| `provider` | 无（DLSS `sm86`；XeSS `xemfg`） | DLSS 专有（`sm86`/`mfg`，缺省 `sm86`），XeSS 专有（`xemfg` 缺省 / `sm86` 原厂代理），其它引擎传了会报错；`mfg` = MFG-Unlocker 直接 provider（默认 Vulkan NGX 通道，`VDLSSG_CHANNEL=d3d12` 退回 D3D12，2–6×；两条通道均支持 CPU 帧与 GPU 帧链——输入 GPU 帧自动走驻留路径），`xemfg` = MFGUnlocker.dll XeSS-FG provider（缺省，2–6×，需 `xessfg\RTXMFG-XeSS\`），`sm86`（XeSS）= 原厂 XeSS-FG 包代理（2–4×），见 `docs\vdlssg-mfg-provider.md` |
| `gpu` | 0 | 适配器序号 |
| `camera` | 0 | DLSS 专有（相机类型），其它引擎忽略 |
| `preset` | 无（沿用引擎包） | DLSS 专有（`a`/`c`），其它引擎传了会报错；见 `docs\vdlssg-plugin.md` |
| `log` | 0 | 每帧向 stderr 打一行毫秒数 |

输出属性：`_DLSSGGenerated`、`_DLSSGFallback`、`_DLSSGSceneCut`、`_DLSSGMultiFrameIndex`（名字沿用，四个插件一致）。

---

## XeSS-FG

不需要 Intel 的 `libxess_fg.dll`：`dlssg_for_sm86` 0.4.2 的代理里已经把 XeSS-FG 的两个模型（model 15 = 2X、model 18 = 4X 图）编译成自己的 CUDA kernel，放在 `dlssg_sm86\xefg\xefg_kernels.dll`。所以只要把 `dlss45\` 整目录复制成 `xessfg\`，再把 `dlssg_sm86.ini` 改成：

```ini
[FrameGeneration]
Engine=XeSS
MaxGeneratedFrames=3

[XeSSFG]
FlowResolution=Middle
UseHudless=Auto
```

- `MaxGeneratedFrames` 最大 3（4× 输出）；超过 3 代理直接拒绝（`max_generated_frames_unsupported`）。
- XeSS 只收 8/10-bit backbuffer，插件因此把颜色纹理切成 `R10G10B10A2_UNORM`（`d3d12_ctx` 的 `colorFormat` 参数）：RGBA16F 会被判 `backbuffer_format_<n>` 并 `xefg_feature_refused`。
- 深度与运动矢量是硬要求（XeSS 用 Warp 做遮挡）。插件沿用 DLSS 的做法：深度填常量 0.5、没给 `mv` 时填零场。XeSS 比 DLSS-G 慢，但在 1080p 上仍是 1–3 ms/张量级。
- 日志证据（`xessfg\dlssg_sm86\logs\dlssg_sm86.log`）：`"engine":"XeSS-FG model 15 ..."`、`"colour_format":"R10G10B10A2_UNORM"`、`"event":"xefg_reset" ... "graph":"2x"`、`"cuda_image":"cubin_sm86"`。
- 实测：1080p 四倍帧 `Output 96 frames in 1.09 seconds (87.87 fps)`（24 源帧，`test\VSFG_XESSFG.vpy`）。

## NVIDIA VFG

`vvfg` 直接调 NVIDIA Video Effects SDK 的 `nvVFXVideoFrameGeneration.dll`（`vfg\` 四个文件：`NVCVImage.dll`、`NVVideoEffects.dll`、`nvVFXVideoFrameGeneration.dll`、`cudart64_12.dll`）。它只带 sm_89 / sm_120 两种 cubin，RTX 30（sm_86）要解锁，否则模型加载报 `the model's load failed: unknown error (status -1999)`。

解锁在插件进程内完成（不需要 `winmm.dll` 代理，也不需要改参考插件）：`vfg_session.cpp` 在 `LoadLibrary` 之后、`NvVFX_Load` 之前改 `nvVFXVideoFrameGeneration.dll` 自己的导入表，把 `nvcuda.dll` 的两个槽换成 hook：

1. `cuDeviceGetAttribute`：`attrib == 76`（COMPUTE_CAPABILITY_MINOR）且值为 6 时改报 9 —— 8.6 冒充 8.9。
2. `cuModuleLoadData`：先扫一遍 fatbin，把 ELF 头 `e_flags` 低字节 89 改成 `0x00560556`、fatbin 条目里 sm 字段 89 改成 86，再交给原函数。

两条 hook 只影响这个 DLL 自己的 IAT，不影响进程里其它 CUDA 使用者。

**`multi` 2–8：一对帧只绑一次，逐张 `FrameMultiplier=multi`、`FrameIndex=1..multi-1`（一个 CUDA context/effect）。** 2026-12-02 更正：上面那段旧结论（同一 context 只能出一张、必须每个 in-between 一条 lane；`FrameMultiplier`/`FrameIndex` 无效）已被证伪 —— 旧 probe 每次 Run 都重绑输入，SDK 因此判为「新的一对」。现在 SrcImage0/1 只绑一次，逐张换 DstImage0 和 FrameIndex 即可出齐 5 张（6×）或 7 张（8×），与旧 5-lane 路径逐位相同；见 `docs/benchmark/vfg-single-context-2026-12-02.md` §7.1、§8、§9。下文 2026-11-25 的 lane/显存账本均为旧设计的历史记录。

**同 context 多 effect 并发（2026-12-02 实测）**：SDK 允许在一个 context 内建多个 VFG effect，每个 effect 各持独立 stream、按 `FrameIndex` 切片，输出与单 effect 逐位相同；1080p medium 用 4 个 effect 约 **1.26×**、high 约 **1.08×**，7 个 effect 不再提升。每个额外 effect 约 +400 MiB（medium）/+200 MiB（high），且仍需各自 `NvVFX_Load`。它不改变 8× 的 `FrameMultiplier` 硬上限，更高倍率仍需级联。见 `docs/benchmark/vfg-multi-effect-2026-12-02.md`。

- 代价一：显存。1080p 下每条 lane 约 1.4 GB（模型 + 三张 4 字节/像素的面），6× 的 5 条 lane 共约 5.6 GB；10 GB 卡上 1080p 6× 还剩约 3.2 GiB，4K 不可行。
- 代价二：建 lane。每条 lane 要 `NvVFX_Load` 一次模型，1080p 约 0.5–0.7 s（320x180 约 0.55 s，与面积关系不大，主要是权重上传），所以 multi=N 的首 N−1 个中间帧会出现秒级尖峰，之后稳定。
- 像素格式固定 RGBA / RGB10A2（BGRA 会红蓝互换），插件走 `R10G10B10A2` + `P32`；`pitch = width*4`。`VFG_EIGHT_BIT=1` 环境变量可切到 RGBA8/U8（供排查，语义与 10-bit 完全同构）。
- 实测（`test\VSFG_VFG.vpy`，1080p，Trim 90..113 = 24 源帧；vspipe 口径，时间含引擎装载与 lane 建造，所以比开头那张表低）：
  - `multi=4`：`Output 96 frames in 3.78 seconds (25.41 fps)`，lane 0/1/2 建造 691/508/491 ms，显存余量 8885 → 7479 → 6073 MiB。
  - `multi=6`：`Output 144 frames in 6.81 seconds (21.14 fps)`，5 条 lane 596/579/552/539/571 ms，余量 8885 → 7479 → 6073 → 4667 → 3261 MiB。
  - 稳态每个中间帧约 25–40 ms（RTX 3080，10-bit；比 DLSS-G 的 1.4 ms 重一个数量级，这是 VFG 模型本身的成本）。
  - 源帧打包在 lane 之间共享（`vfg_session.cpp` 的 `packed` 两槽缓存 + `packedIndex[2]`）：同一帧只跑一次 RGBS→RGB10A2 循环，省掉 4/5 的打包 CPU 时间，4× 由 4.47 s 降到 3.78 s、6× 由 7.81 s 降到 6.81 s；H2D 次数不变（每个 context 一份自己的显存面，跨 context 不能 D2D）。
  - 打包与回读解包都按行分带并行（`parallelRows`，最多 16 线程，同 `ngx_session.cpp` 的做法）：4× 再降到 1.94 s / 20.17 ms 每输出帧，6× 6.08 s（含 2.9 s 建 lane，稳态约 3.2 s）。`vfg_multi_check.py` 结果不变（`multi=4` 正文 12 帧 delta 0.0020–0.0025，`multi=6` 18 帧 0.0010–0.0021，末尾 hold 帧数正确）。
  - 并发上不去：`nvidia-smi` 采样稳态 GPU 占用 70–78%（含装载期 21–44%），把 `VFG_EIGHT_BIT=1`（拷贝字节减半）后耗时 20.36 ms 与 10-bit 的 20.17 ms 持平 —— 说明稳态是模型 GPU 计算受限，不是宿主或带宽受限，多条 lane 并发提交最多填掉那 22% 空档。真正还能省的是「一次算完整对」的批量提交，但它要把 filter 层改成缓存整对的 multi−1 帧，收益预计 <20%（后来实测为负，见下文《为什么并发和多帧流水都拿不到收益》）。
- 质量校验：`test\vfg_multi_check.py`（`VFG_MULTI=6`，Trim 90..93）逐帧算相邻差，正文 18 帧 delta 0.0010–0.0021 全部不同，无重复帧；末尾 `multi-1` 个 slot hold 最后一帧是框架侧行为，脚本已跳过。

### 用户侧表现：刚挂上滤镜时会卡一下（引擎初始化进显存）

VFG 的每条 lane 都是一个独立 CUDA context，`NvVFX_Load` 要在里面装载模型权重、建好三张设备面，然后才能出第一帧。这部分时间没有任何办法与播放重叠（引擎 API 就是同步装载），所以：

- 第一次挂上滤镜、换 `multi`（lane 数变了）、换分辨率、或者换文件重开进程，都会先卡一段：**medium 每 lane 1.5–2.5 s、high 0.5–0.7 s**（low 1.4–1.9 s），`multi=N` 是 N−1 条 lane 串起来建，1080p 6× medium 首次约 10 s 才出第一张生成帧；之后的帧对不再建 lane，进入稳态。
- 播放器里看到的就是「开始播放/切滤镜后画面停一两秒（或更久）然后才流畅」，不是掉帧、不是死锁，也不是显存不足；`VFG_TIMING=1` 会把每段建 lane 时间打到 stderr（context / pinned / create / model load / surfaces 五段，见上文档位一节）。
- 建 lane 的时间几乎全在引擎装载权重（`NvVFX_Load` 一步），与分辨率关系不大，所以缩分辨率救不了这段等待；想让首次卡顿短一些就降档（high 最快建 lane，medium/low 的权重装载慢约 4 倍）。

### 模型档位 `mode=`（2026-11-25）

DLL 的公开参数里 `Mode (uint32)` 是三档：0 low、1 medium、2 high，包内也确实带两套权重（`model_medium_*`、`model_small_*`，后者另有一套 `_fp8` 变体）。插件原先写死 high。现在：

- 滤镜参数 `mode=0|1|2`，默认 1（medium，2026-11-25 夜从 2 改过来，理由见下文《默认值改为 medium》）；`VFG_MODE` 环境变量仍可覆盖，供一次跑多档的基准脚本用。其它引擎不认这个参数，给了会直接报错而不是静默忽略。
- 实测（1080p sintel Trim 90..113，`test\engine_bench.py` 同源，每输出帧 wall，best-of-3，机器上另有 mpv/MuMu/wallpaper engine 占 GPU，±15% 噪声）：

  | multi | high | medium | low |
  | --- | --- | --- | --- |
  | 2 | 14.8 ms | 6.3 ms | 5.7 ms |
  | 4 | 18.8 ms | 5.9 ms | 4.4 ms |
  | 6 | 20.7 ms | 5.6 ms | 4.5 ms |

  同口径 DLSS-G 是 multi=6 5.7 ms、multi=2 12.4 ms，即 medium 档在 2× 时反而快近一倍。4K（3840×1632 阿哈 PV，trim 300..323，multi=2）每输出帧：high 51.9 / medium 15.5 / low 12.9 ms。
- 质量（PV 三个真实中间帧，PSNR / SSIM / 锐度比 GT）：high 33.91 / 0.9765 / 0.512，medium 33.52 / 0.9740 / 0.407，low 32.33 / 0.9692 / 0.427。medium 的代价主要是更软——VFG 本来已是几家里最软的（锐度/GT 0.652），选档时要按这个话题权衡，而不是只看 PSNR。
- 阶段分解（1080p multi=2，每个 tween）：high 打包 2.2 + `run` 3.1 + 回读 25.0 ≈ 30 ms；medium 2.1 / 0.4 / 7.1 ≈ 9.6 ms；low 2.3 / 0.5 / 4.2 ≈ 7.0 ms。注意 `NvVFX_Run` 只是入队，真正等模型的是 `download` 里的 `streamSynchronize`，所以那 25 ms 是模型本身。
- 建 lane 变慢：high 0.42–0.68 s，medium 1.6–2.3 s，low 1.4–1.9 s。`VFG_TIMING=1` 现在把建 lane 拆成 context / pinned / create / model load / surfaces 五段打印，实测中低档多出来的时间**全部在 `NvVFX_Load` 一步**（high +0.41 s，medium +1.95 s，low +1.53 s），其余四段三档一致（65–124 / 104–129 / 271–342 ms）。把 `CUDA_CACHE_PATH` 指到空目录再跑，目录里仍是 0 个文件，所以不是 PTX JIT 缓存在重建，是引擎自己在装载中低档权重时慢约 4 倍。6× 的首帧尖峰因此从约 2.5 s 涨到约 10 s。
- 宿主侧同时改了两处：`packRow`/`unpackRow` 换成 AVX2 八像素并行（`/arch:AVX2` 本来就是构建底线），`upload` 去掉多余的 `streamSynchronize`（H2D 与 `NvVFX_Run` 在同一个 stream 上，顺序天然保证，join 放在 `download`）。打包耗时 1080p 2.7→2.1 ms、4K 6.5→4.4 ms（4K 剩下的主要是 `yuvRowToRgb` 的标量转换）；端到端在 high 档看不出差别（GPU 占 80%），medium/low 档仍被噪声盖住。
- 验证：PV 三个时刻 × 三档共 9 帧与旧标量构建**逐字节相同**（max|diff| 0），`mode=` 与 `VFG_MODE` 产出同一帧。另记一条坑：同一进程里重复跑同一个帧对会走 pass-through（模型的新鲜度规则），做档位对比必须每例单独进程。
- 还能再要的：见下一节——三条结构性路线都试过，全部没有收益。
- mpv / k7sfunc 侧三条入口都已接上（2026-11-26）：`MEMC_VFG_NV.vpy` 的 `Mode = 1` 字面量、`user-data="mode=2"`、环境变量 `VVFG_MODE`，优先级 `字面量 < VVFG_MODE < user_data`；`k7f_vpypar.lua` 的 OSD 只在 VFG 脚本上多出一行「档位 低/中/高」（按脚本 basename 判断），模块算子 `VFG_NV(mode=0|1|2)` 同理。注意 `mode=0` 是合法值，转发时不能用 `if values[key]` 这种真假判断。

### 为什么并发和多帧流水都拿不到收益（2026-11-25）

围绕「把 CPU 的打包/解包藏到别的 lane 的 GPU 时间后面」试了三条路线，都实测否掉，代码已回退，只保留 `VFG_TIMING` 的分段诊断：

1. **lane 并发（去全局锁，per-lane 暂存 + 池化分带线程）**：功能与画质都对（逐帧 md5 与串行构建全同：1080p 2×/6×、YUV420P10、4K 各一例），但收益为零，因为**本插件永远收不到并发请求**。在 `generate` 里数在途调用，python 多线程与 `vspipe -r 6` 下峰值恒为 1：`fg_create.cpp` 用 `fmUnordered` 注册（同一实例一次只调一帧）。
2. **改成 `fmParallelRequests` 强开并发**：core 会同时持有多个在途输出帧，10 GB 卡上 5 条 lane ×1.4 GB 直接进 WDDM 分页，1080p 6× medium 从 9 ms 变成 ~700 ms（130 帧 91.75 s → 274 s），用户侧表现为显存爆掉、卡顿。已改回。
3. **整对下发 / 两帧流水（一次把所有 in-between 排进各自 lane 再逐个回读，或回读完一帧再补发一帧）**：high 档 multi=6 从 20.5 ms 变成 22.7 ms（稳定复现 5 次，慢 10%），medium 档 6.09 → 6.03（噪声内）。原因是 high 档 GPU 已饱和，多 context 同时跑反而切碎 SM 与缓存局部性；medium 档的 `wait`（3.4 ms）主要是每条 lane 各自上传同一个源帧（每对 10 次 8 MB H2D 走同一条 PCIe），重叠不解带宽。

（2026-12-02 更正：下句已不成立。绑定一对后只改 `FrameIndex` 即可在同一 context/effect 得到全部 5 张，整滤镜 A/B 输出与旧 5-lane 逐位相同，见 `docs/benchmark/vfg-single-context-2026-12-02.md` §7.1、§8。）旧结论：「让 5 个 in-between 共享一个 CUDA context 不成立：模型的『上一帧』状态记在 context 上而不是 effect 上，同一 context 里第二个 effect 仍会走 pass-through。」这个判断来自每次 Run 都重绑输入，SDK 因此判为新的一对。

于是现状即平台期：high 档受限于模型计算（GPU 20.5 ms/输出帧），medium/low 档受限于每帧 16 MB 的 PCIe 往返；剩下的旋钮只有 `mode=`、`multi`，以及把测量本身挪到空闲 GPU 上。理论可动的量级：medium 档若能把 8 次多余的源帧上传合并起来，还能再省 1–2 ms/输出帧（约 20%），但那需要引擎支持跨 context 的源帧共享或 D2D 拷贝，插件侧做不到。
（2026-11-25 夜更正：源帧共享已经做成了托管内存方案，「整对批量」在静机器上还没重测；这一节的
`wait` 里也还混着每个 lane 各自的上传，请看下面三节的最新账本。）

### 显存账本：每条 lane 一份模型（2026-11-25 夜）

显存不是「一张帧缓存」的量级，结构上等于**模型权重 × lane 数**：每条 lane 自己 `cuCtxCreate` 一个 context，
`NvVFX_Load` 在该 context 里把整套权重加载一遍（这也是模型「上一帧」状态能在 context 里重置的原因）。
实测（插件 verbose 打印的相邻 `free MiB` 之差，1080p，+1.4 GB 进程基线）：

| 分辨率 | high | medium | low |
| --- | --- | --- | --- |
| 480×270 | 622 | 238 | 216 MiB |
| 720p | 1310 | — | — |
| 1080p | 1406 | 714 | 354 MiB |
| 1440p | 1526 | — | — |
| 2160p | 1828 | — | — |
| 3840×1632 | 1990 | — | — |

三点结论：

1. 三档在 1080p 约为 4:2:1；480×270 时 high 仍有 622 MiB，说明其中约 0.6 GB（medium/low 约 0.2 GB）
   是**与分辨率无关的权重 + context 固定开销**，其余才是随分辨率的激活/工作区。
2. high 档随分辨率强烈次线性（622 → 1990 MiB，面积涨 20 倍、显存只涨 3.2 倍），像是模型内部
   downscale/分块后的固定网格。
3. 于是 multi=6 的 5 条 lane：1080p high ≈7 GB（10 GB 卡只剩 ~0.3 GB）、4K ≈10 GB（必爆）；
   medium ≈3.5 GB。这就是默认档从 high 改成 medium 最硬的理由，和 `fmParallelRequests` 一开就
   进 WDDM 分页（见上一节）的根因也是同一个。

官方文档（`docs.nvidia.com/maxine/vfx/latest/Filters/VideoFrameGeneration.html`，1.3.0）另外两条硬约束：
「Only a batch size of 1 is supported」（每次 `Run` 只写 `DstImage0`，调用方必须先取走）、
「Video Frame Generation is unsupported on RTX 2060 and RTX 3080」——所以 3080 上我们整条路都是
解锁后的非支持路径，文档也不给任何显存数字。

### 默认值改为 medium（2026-11-25 夜）

`fg_types.h` 的 `Config::quality` 默认 `1`，`test\VSFG_VFG.vpy` 用 `VFG_MODE` 默认 1 传 `mode=`，与引擎
自己的默认档一致。依据（1080p sintel，multi=6，含其它进程 ~1.4 GB 基线显存，`nvidia-smi` 200 ms 采样）：

| 档 | ms/输出帧 | SM util | VRAM used | 功耗 |
| --- | --- | --- | --- | --- |
| high | 18.3–19.1 | 83–84% | 7.7 GB | 302 W |
| medium | 5.5–5.7 | 44–49% | 4.3 GB | 131–177 W |
| low | 4.3–4.4 | 32% | 2.4 GB | 97–100 W |

medium 只用 2.2 倍速度换 0.4 dB PSNR-Y 与一半显存；而 medium/low 的 SM 占用只有 44%/32%，
说明**它们已经不是 GPU 受限**，剩下的时间在宿主侧——这正是下一节的内容。

### 现在的瓶颈：GPU 与解包完全串行（2026-11-25 夜）

阶段拆分（`VFG_TIMING=1`，medium，python 串行请求，机器较静，每 tween）：

| 场景 | up（打包+H2D） | `NvVFX_Run` | wait（模型+D2H） | unpack（解包） | 端到端 |
| --- | --- | --- | --- | --- | --- |
| 1080p multi=6 | 0.48（p50 0.00，命中缓存即跳过） | 0.36 | 2.90 | 2.13 | 5.3 ms/输出帧 |
| 1080p multi=4 | 0.78 | 0.35 | 2.96 | 2.09 | 5.3 ms |
| 1080p multi=2 | 2.22（每帧都要打包） | 0.35 | 3.10 | 2.13 | 5.5 ms |
| 4K multi=4 | 1.77 | 0.39 | 5.06 | 5.45 | 11.6 ms |
| 4K multi=2 | 5.06 | 0.35 | 5.00 | 5.34 | 12.6 ms |

- 1080p 一个 in-between 的账：GPU 约 3.0 ms（模型 ~2.3 + D2H 8.3 MB ~0.7），CPU 解包 1.9 ms，
  两者**完全串行**，所以 5.8 ms 里只有一半在用 GPU（SM 44%）。
- 4K 更极端：解包 5.4 ms 已经和 wait 持平，宿主侧占比过半；4K 的打包也涨到 5.1 ms（`yuvRowToRgb`
  的标量转换 + 786 万像素的量化）。
- 解包内核本身已接近内存带宽上限：独立微基准（1920×1080，10-bit→float×3，60 次/点）用现有
  AVX2 store 内核是 1 线程 0.90 / 4 线程 0.72 / 8 线程 0.82 / 16 线程 1.01 ms；换成
  `_mm256_stream_ps` + `_mm256_stream_load_si256` 反而更慢（1.19/1.06/1.01/1.21），所以
  「非临时存储」不是优化方向。
- `VFG_DIAG=1` 让 `download` 对同一帧缓冲跑第二遍（已热页驻留）：1080p medium unpack 1.94 /
  repeat 1.65，high 2.03 / 1.70 ⇒ 首次触碰新页只占 ~0.3 ms（每轮 `VirtualAlloc` 的新提交内存
  微基准里是 3.2 ms，帧缓冲被复用所以躲过了），其余 1.65 ms 是内核 + 内存流量本身。
- 由此得到唯一还开着的大收益：把 CPU 解包与下一次 GPU 提交重叠，理论上限
  `max(3.0, 1.9)`，即 5.3 → ~3.3 ms/输出帧（约 1.6×），4K 约 1.9×。按帧返回的 API
  （`fmUnordered`，一次一帧）拿不到跨调用的重叠，所以只能在一对内部做——下一节记了落地后的实测。
  - 另外：源帧上传的冗余已经消掉了（见下一条），所以「整对批量」现在能省的只剩解包重叠。

### 流水式批量：把解包藏到下一帧的 GPU 时间后面（2026-11-26）

上一节量出的 1.6× 重叠已经落地：`Impl::batch`（`VFG_BATCH=0` 可关，默认开，只对一对多于 1 个
in-between 时生效，`vfg_session.cpp` 的 `reserveHost`/`issue`/`tween`）。

- 形态：一对的第一次调用先把这一对的所有 in-between 各发到自己的 lane（`issue(i)` 只做
  `NvVFX_Run` + D2H 到该帧的 pinned 槽），之后每次 serve i 是 **sync i → issue i+1 → unpack i**，
  于是 unpack(i)（2.1 ms 纯 CPU）与 GPU(i+1)（~3 ms）真正重叠。早先试过的「整对全发」不行，
  因为 5 条 lane 的 run 同时入队、几乎同时完成，GPU 算完才轮到 5×2.1 ms 的串行解包。
- 1080p medium：每个 in-between 从 5.8 ms 降到 2.6 ms；端到端 multi=6 5.64 → 4.18（−26%）、
  multi=4 6.05 → 4.49（−26%）；high multi=6 17.81 → 16.64（−6.6%，GPU 本来饱和）；
  4K medium multi=4 12.45 → 10.74（−14%）。GPU 被别的进程压着时绝对值都上浮，配对 A/B 仍是
  7.16 → 5.32（−26%），所以比例稳定。
- 4K 的账对不上（账内每对 ~27.9 ms，端到端 42.8）是**宿主**的开销：`core.std.BlankClip(RGBS)`
  空帧的纯 VS 成本就是 3840×1632 3.525 ms/帧、1920×1080 1.146 ms/帧（≈0.55 ms/Mpx），与缺口
  逐毫秒吻合。真实的插件占用是 1080p medium ~2.6 ms/帧（端到端 4.18 里 1.15 是宿主地板）、
  4K ~6.9 ms/帧（端到端 10.7 里 3.5 是宿主）。
- 结论修正：medium/low 已经贴着「GPU 算一帧」的下限（每个 in-between 的端到端 4.18 ms 里
  VS 宿主地板 1.15、插件 2.6，而 GPU 部分本身就是 ~3），剩下的大头是 VS 的宿主地板，插件侧没有下一步了；
  high 的 16.6 ms 里 ~14 是模型本身，解包与宿主都已藏住。旧「已到平台期」的判断对 high 成立，对 medium/low 不成立。
- 代价与约束：pinned 槽每对最多 7 × frameBytes（1080p 5 × 16 MB、4K 5 × 75 MB）；一次请求
  一对里的全部 in-between，取单帧（如质量对比脚本 `get_frame(1)`）时会多做几次 GPU 计算。
- 验证：默认流水路径与共享打包缓存时代的基线逐帧 md5 一致（1080p multi=2/6、YUV420P10、4K
  四组，`verify_seq1.bat` + `cmp_dirs.py`），`VFG_BATCH=0` 与默认产出亦完全相同。


### 源帧跨 lane 共享：CUDA IPC 不行，托管内存可以（2026-11-25 夜）

multi=6 时 5 条 lane 原本各持有一份相同的两帧（1080p 每 lane 80 MB 显存、每对 5×8 MB H2D，其中 4 次冗余）。

- CUDA IPC 在 Windows/WDDM 上不可用：探针里 `cuIpcGetMemHandle` 成功，但 `cuIpcOpenMemHandle`
  flags=0 返回 `1 (CUDA_ERROR_INVALID_VALUE)`、flags=1 返回 `201 (CUDA_ERROR_INVALID_CONTEXT)`，
  连在导出方自己的 context 里打开也是 1；`cuCtxEnablePeerAccess` 返回 217。
- `cuMemAllocManaged`（`CU_MEM_ATTACH_GLOBAL`）分配的指针没有 context 归属，UVA 下换 context
  直接 `cuMemsetD8` 可用（普通 `cuMemAlloc` 的指针跨 context 会返回 1）。
- 于是改成：lane 0 的 context 里分配两槽托管内存，所有 lane 的 `SrcImage0/1` 都指向它；`upload`
  只在上传后立刻 `streamSynchronize`（别的 context 读它，本流的顺序没有意义），`source` 用
  `sharedIndex[2]` 记哪个槽是哪一帧。1080p 显存 80 → 16 MB，每对 5 次上传变 1 次。
- 收益：medium multi=6 每对少 32 MB H2D，约 0.6 ms/输出帧（8%）；high 档被 20 ms 模型计算掩盖，
  看不出差别；multi=2 只有一条 lane，本来就没有冗余。
- 验证：`VFG_TIMING` 里除 lane 0 外其余 lane 的 `up` 都是 0.00，且 1080p 2×/6×、YUV420P10、4K
  四组逐帧 md5 与共享前完全一致（顺带证明引擎只读 `SrcImage0/1`，不把它当草稿区）。


### lanes：多 lane CPU 路径（2026-12-17）

`lanes=`（默认 1，仅 vvfg）把一对 in-between 分给 L 条 lane（各自独立的 CUDA context、stream、
effect、`src[2]`/`dst[8]`），按 `index % L` 分配，L = min(lanes, multi − 1, count)。`lanes > 1` 且
batch 时走 `tweenMulti`：每对开始时所有 lane 各自上传源帧、绑对并发出第一条 in-between，之后每个
serve 是「等本 lane 的事件 → 发本 lane 的下一条 → 解包」。`lanes` 只在 CPU 路径（`tween`）生效，
GPU 驻留路径（`tweenDevice`）始终用 lane 0。CPU 打包缓冲为会话共享的 2 槽 pinned 内存（`packShared`），
覆写前对读过该槽的所有 lane 逐个 `eventSynchronize`。

- 上限 `lanes <= multi-1`（`fg_create.cpp` 的 `readLanes` 校验，multi=2 时只能是 1）；`VFG_LANES`
  环境变量可覆盖做 A/B。
- 显存守卫：`ensureLane` 建每条 lane 前后用 `cuMemGetInfo` 测实际成本；下一条前若
  `free < 上一条成本 + 256 MiB` 就停，`lanes` 回落到已建条数（不报错）。实测每 lane 成本：
  1080p medium ≈ 546 MiB（free 8248 → 7702）、4K ≈ 1574 MiB（6756 → 5182）。
- 官方路径实测（`dev\mpv` 副本：官方 mpv v0.42.0-269-gafd386480 + 官方 VapourSynth R82 轮子，
  `--untimed`，`VFG_TIMING=1` 取 `frame:` 中位，`nvidia-smi` 0.5 s 采样；媒体 1920×816 / 3840×1632，
  medium，1080p 150 帧、4K 60 帧；全部正常退出）：

| 分辨率 | multi | lanes(有效) | median total_ms | mean | p90 | fps_est | 显存峰值增量 |
|---|---|---|---|---|---|---|---|
| 1080p | 4 | 1 | 3.28 | 5.39 | 10.3 | 305 | +1.3 GB |
| 1080p | 4 | 2 | 2.89 | 6.77 | 15.2 | 346 | +1.9 GB |
| 1080p | 4 | 3 | 2.95 | 8.45 | 18.5 | 339 | +2.6 GB |
| 1080p | 6 | 1 | 3.31 | 4.60 | 9.4 | 302 | +1.3 GB |
| 1080p | 6 | 2 | 3.15 | 5.86 | 14.6 | 318 | +1.9 GB |
| 1080p | 6 | 3 | 2.98 | 6.93 | 18.7 | 336 | +2.6 GB |
| 4K | 4 | 1 | 4.66 | 7.44 | 13.2 | 215 | +3.1 GB |
| 4K | 4 | 2 | 4.32 | 9.75 | 20.9 | 232 | +4.9 GB |
| 4K | 4 | 3 | 4.26 | 11.64 | 26.4 | 235 | +6.8 GB（峰值 8.3 GB / 10 GB） |

- 结论：**默认保持 1**。1080p multi≥4 可试 `lanes=2`（中位约 −10%，代价是 p90 抖动接近翻倍、
  显存每 lane +~0.6 GB）；4K 多 lane 几乎无收益（−9% 中位）且显存 +1.5–1.9 GB/lane、lanes=3 峰值
  8.3 GB 接近 10 GB 卡上限，不建议多 lane。显存不足时卫兵会自动回落，不会 OOM 崩溃。


### 公共主机调度层：单 lane CPU 批处理接入 `HostScheduler`（2026-12-20）

单 lane CPU 路径（默认 `lanes=1`、`VFG_BATCH` 未关）已从 `tweenLane0` 的整对批处理改为复用公共
`common/cpu_schedule.h` 的 `fg::HostScheduler` 两槽环（与 `vlsfg` 同一实现）：`VfgSession::Impl`
实现 `fg::HostSession` 的 `hostPreparePair`/`hostSubmit`/`hostWait`/`hostUnpack`/`hostDrain`，
槽位直接映射到 lane 0 的 `dst[slot]`/`batchHost[slot]`/`runDone[slot]`/`done[slot]`（`kHostSlots=2`）。
`hostPreparePair` 做一次 `drainLane` + `reserveHost` + `bindPair`；`hostSubmit` 在 `stream` 上提交
`DstImage0`/`FrameIndex` 与 `run`，并在 `copyStream` 上排 D2H + `done[slot]`；`hostWait` 只等对应槽
的 `done[slot]`；`hostUnpack` 解包到调用方平面。调度器在等待/解包当前中间帧前预取同一对的下一张，
`eval_ms` 首张后降到 ≤~1 ms 即 GPU 算力与主机解包重叠。

- 源帧/请求失配时，`HostScheduler` 先等待并丢弃过期预取，再准备新对；`hostSubmit` 遇到复用槽
  的未决拷贝先等 `done[slot]`。
- `newStream`、`~Impl`、`tweenDevice`（进入设备路径前）和出错路径统一走 `scheduler.reset` →
  `hostDrain`（同步所有 lane 的 `stream`/`copyStream`），保证在途提交在清理前完成。
- 多 lane（`lanes>1`）仍走 `tweenMulti`，`VFG_BATCH=0` 仍走 `tweenLane0` 直连；两条路径与默认
  调度路径 1080p multi=4 全 16 帧逐字节 md5 完全一致（含同对跨槽预取）。
- 实测（1080p 24 源帧 `Trim 90..113`、RTX 3080、medium，同一进程 warm 后稳态每输出帧）：
  `multi=2` 4.86 ms、`multi=4` 4.11 ms、`multi=6` 3.40 ms；`VFG_BATCH=0` 直连为 5.22 / 5.51 / 4.73 ms
  （调度器约 −7% / −25% / −28%）。`lanes=2` 为 `multi=4` 4.85、`multi=6` 3.97 ms。
  `multi=2/3/4/5/7/8` 主体无重复帧，乱序/逆序 seek 与顺序结果逐字节一致。


### GPU 驻留路径：Vulkan ↔ CUDA 零拷贝（2026-12-09）

VapourSynth R82 出了 API 4.3 的 GPU 帧互操作（`getVulkanAPI`、`getNodeResidency`、
`newGPUVideoFrame`、`getExportableFrameFilter`、`createVideoFilterEx2` 的 `ffGPUOutput`），
`vvfg` 现在能直接吃 GPU 帧、直接吐 GPU 帧，不改一行 CPU 路径。

- **选路**：无 `resident` 参数，自动跟随输入帧驻留：输入是 GPU 驻留帧就零拷贝走设备路径，
  是 CPU 帧就走原来的 CPU 路径并打一条 `input frames are CPU resident; falling back to CPU
  path` warning（二进制行为不变）。GPU 剪辑在 CPU 路径无法读取（GPU 平面没有主机映射），
  需要先在链头加 `std.GPUUpload` / `k7f.VPY_GPU_CHAIN.head()`；不支持的选项（如 `sr`）在
  k7 的 `VPY_GPU_CHAIN` 检测层就保持在 CPU 路径。
- **声明必须是 `clip:vnode:all;`**（入参与返回都是）。声明成 `vnode` 时核心会在调用前自动插入
  `std.GPUDownload`（`vscore.cpp` 对 `residency != All` 的入参就是这么做的），插件永远看不到 GPU
  帧；返回 `vnode` 却给 GPU 节点则直接 fatal。所以 GPU 构建注册 `vnode:all`、自己决定驻留，
  CPU-only 构建仍注册 `vnode`，让核心替它下载。
- **每帧的账**：`getExportableFrameFilter` 每个源帧消费一次请求（尾部只 `getFrameFilter`，
  共享平面零拷贝）；导出 NT handle → CUDA 导入（按 `memoryId` 缓存映射，每个 handle 自己关）→
  `scene_measure` 核（替代 `fg_scene.cpp` 的 HOG 主机测量）→ `yuv_to_rgba` 进会话源码面 →
  `generateDevice(1)`（vvfg 的 multi 天生是 2，一次取一个 slot）→ `newGPUVideoFrame` →
  `rgba_to_yuv` 写回 → 发布时间线值 + 逐平面 `setGPUPlaneProducer`。与 Vulkan 的等待全走导出的
  时间线信号量 + `waitGPUFrame`，不碰 Vulkan 对象。
- **保留帧的代价**：cut/重复处的 `slot` 复制是一次 GPU 平面拷贝（`CUDA_MEMCPY2D`，三维）；
  尾部保留帧直接共享平面（未交给外部读取的帧才可共享，`copyFrameWithProps` 会在 GPU 平面上
  读主机内存并崩，已换成 `newVideoFrame2` 共享三平面）。
- **IO 换算与 CPU 路径同一公式**：8bit 单位、`(v - cLow)*cMul*scale`，10 bit 用 `1/64`；
  `rgba_to_yuv` 的色度中性电平做成参数（`cOutOffset`，limited 128、全范围 127.5），原来写死
  128 会让全范围片源偏品红。
- **吞吐（1080p，16 源帧，每输出帧毫秒，下游用 `std.GPUDownload` 取回）**：
  CPU 路径 13.31 ms、GPU 路径 7.32 ms。这里量的是含"最后下载到主机"的端到端值；真实链路
  （`vsxexport` → mpv 的 Vulkan 消费）不下载，省掉的正是那 ~2-3 ms 的 1080p 回读。
  与早期试点插件的 7.38 ms 吻合，说明现在就是 VFG 推理本身在限速，转换与搬运已经不再是瓶颈。
- **实测一致性**：420 8bit（640×360，max 差 0）、420 10bit（差 1）、444 8bit 奇数宽 322×182
  （差 0）、422 10bit（差 1）全 PASS；10 bit 的 1 步差来自 8bit 单位换算的两侧取整。
- 细节、坑与复现命令见 `docs/vvfg-gpu-resident.md`；脚本
  `work/vk-interop/test/vvfg_resident.py`、`vvfg_resident_formats.py`、`vvfg_resident_bench.py`。
- 构建：`build.bat` 在检测到 4.3 头（`VS_R82_INCLUDE`）与 CUDA（`CUDA_PATH`）时按 GPU 版编译
  vvfg（`/DFG_GPU_RESIDENT`，加 `vfg_gpu.cpp`/`vfg_gpu_filter.cpp`/`vsgpu_cu.cpp`，nvcc 生成
  `bin/vsgpu_kernels.cubin`），否则回退 CPU-only 并打印一条说明。

## AMD FSR 4

`vfsr4` 不碰 AMD 的 D3D12 API，也不走 NGX：它加载 `fsr4\smv_fsrfg_bridge.dll`（SmoothMyVideo 的桥），桥自己用 `smv_vkd3d_d3d12.dll`（打过补丁的 vkd3d-proton）建一个 D3D12 设备，创出 `in`（颜色）、`mv`（R16G16F 运动矢量）、`out`（结果）三张共享纹理和一条共享 fence，把 NT 句柄交给宿主导入。`amd_fidelityfx_framegeneration_dx12.dll` + `amd_fidelityfx_loader_dx12.dll` 是 AMD 的 FSR 运行时，`amdxc64.dll` 是桥的 stand-in。

**关键：三张纹理只能用 Vulkan 导入。** SMV 的 vkd3d 补丁（`fsr4\source\vkd3d-proton-bfdb811-smv.patch`）在 `CreateSharedHandle` 里删掉了 `D3DKMTShareObjects`，直接返回 Vulkan 的 OPAQUE_WIN32 导出句柄，并且不再登记到 vkd3d 自己的 shared-handle 表。实测：`ID3D12Device::OpenSharedHandle` 在该资源上返回 `E_INVALIDARG`（vkd3d）或让进程直接退出（系统 d3d12）；CUDA 12 的 `cuImportExternalMemory`（OPAQUE_WIN32 / KMT / dedicated / size 0 全试过）一律 `CUDA_ERROR_INVALID_VALUE`；只有系统 D3D12 能打开 fence。所以 `fsr4_vk.cpp` 用 Vulkan 按 LUID 选同一块显卡，`vkGetMemoryWin32HandlePropertiesKHR` 判断句柄类型（实测颜色/运动/输出都是 `VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D12_RESOURCE_BIT` = 0x40，线性 tiling 可用，导出特性 `EXPORTABLE|IMPORTABLE`；fence 是 `D3D12_FENCE_BIT` = 0x8 的 timeline 信号量），dedicated import 后只在 TRANSFER_SRC/DST 里用，所有拷贝都在 `GENERAL` 布局完成。

**fence 协议**（每次 `generate` 一轮，严格 +1）：

1. 宿主把 `prev`（RGBS→RGBA16F，alpha 填 1.0）写进 `in`，把运动矢量写进 `mv`，用 `vkQueueSubmit` + `VkTimelineSemaphoreSubmitInfo` 把共享 timeline 抬到 `v`；
2. `fsrfg_frame_i(idx, waitValue = v, signalValue = v + 1, reset, 16.6667)`：桥在自己的队列上 `Wait(fence, v)`，跑 prepare V2 + `numGeneratedFrames = 1` 的生成 dispatch，再 `Signal(fence, v + 1)`；调用本身不阻塞；
3. 宿主 `vkWaitSemaphores(v + 1)`，然后立即 `vkCmdCopyImageToBuffer` 把 `out` 回读到 CPU。

桥的语义是「每次喂下一张真实帧，`out` 是上一张与这一张的中点」，所以一对帧要喂两次：`prev` 用 `reset=1`（序列第一帧，`out` 无 tween），随后 `cur` 用 `reset=0`，第二次之后 `out` 才是中点。`fsr4_session.cpp` 因此按 stream+`pairIndex` 记状态：相邻对（`pairIndex == lastPair + 1`）只喂 `cur`，同一对重复调用直接复用上一次的 `out`。

- **`multi` 只能是 2**：桥里 `numGeneratedFrames` 硬编码 1，只有一张 `out` 纹理；`engineMaxMulti(Fsr4)` 返回 2，`multi=3` 会直接报 `vfsr4: the fsr4 engine interpolates one frame per pair, so multi must be 2`。
- 颜色优先 RGBA16F（fmt 1），`fsrfg_create_i` 失败时退回 RGBA8（fmt 0，纯线性 0..1↔0..255），日志会写明。深度不需要：桥内部自己填常量 0.5。运动矢量是像素单位、current→previous；没给 `mv` 时填零场，半尺寸 `mv` 按最近邻放大。
- `camera` 只做平移近似：把该帧运动矢量的均值（clamp 到 ±width/4、±height/4）传给 `fsrfg_set_camera_i`，让 FSR 有一个大致正确的相机步进；旋转/缩放相机无法表达。
- **回读必须用 HOST_CACHED 的主机内存。** 第一版选了第一个 `HOST_VISIBLE|HOST_COHERENT` 内存类型（写合并），GPU 写进去很快但 CPU 读出来只有约 180 MB/s：1080p 一帧要 90 ms。改成优先 `HOST_VISIBLE|HOST_COHERENT|HOST_CACHED` 后回读降到 3–4 ms，这是整条链路唯一真正花的钱。
- 实测（RTX 3080，`test\VSFG_FSR4.vpy` 与 `test\VSFG_FSR4_720.vpy`，`Trim 90..95` = 6 源帧 → 12 帧；vspipe 口径，含装载）：
  - 1080p：`Output 12 frames in 0.15 seconds (78.85 fps)`，首帧 24.4 ms（建上下文），之后 11.5–12.0 ms/帧。
  - 1280x720：`Output 12 frames in 0.11 seconds (107.63 fps)`，首帧 16.3 ms，之后 6.0–6.6 ms/帧。
  - 每帧分解（`VFSR4_DEBUG=1`，1080p）：打包 2–3 ms、上传 1.3 ms、`fsrfg_frame_i` 调用 0.6 ms、等桥 3–4 ms（FSR4 本体 GPU 时间）、回读 3–4 ms。
  - 日志（`log=1`）：`[vfsr4] FSR 4.0.2 on vkd3d-proton over Vulkan, 1920x1080 RGBA16F`、`[vfsr4] frame 5 from 2/3 slot 1/1: 12.07 ms`。
- 已复核：整帧都写满 —— 纯色 1920x1080 的 2 帧测试里 `out` 第 1079 行均值 0.3000，与第 0 行一致。此前「最底 3 行 FSR 不写」的结论是 sintel 自带黑边造成的误判。真正能看到的只是黑边区的极淡溢出：`Trim 90..92` 那对的中间帧在 963–1016 行有 mean≈0.004 的内容（正常黑边是 0），属 FSR 在低对比边缘的正常行为。探针里用竖条纹验证过 tiling 与 fence 语义正确（中点相位准，连续行无条带）。

### 公共主机调度层：FSR4 CPU 路径接入 `HostScheduler`（2026-12-20）

`vfsr4` 的 CPU `generate()`（`engines\fsr4\fsr4_session.cpp`）从内联的 stream/pair 状态机与同步
`feed`+`readback` 改为复用 `common/cpu_schedule.h` 的 `fg::HostScheduler`。`Fsr4Session::Impl` 实现
`fg::HostSession` 五个钩子；`generate()` 保留 multi 校验（只允许 `multi=2`，桥每对只生成一个中点）、
`hookCur/hookCurMv/hookPrevMv/hookFormat/hookStreamId/hookPairIndex` 挂载与 `hookRepeat` 计算
（已有 `stage==2 && sequence==streamId && lastPair==pairIndex` → 同一对的重复调用），然后以
`HostRequest{mfCount=1, mfIndex=1}` 调 `scheduler.run()`：

- `hostPreparePair`：等价旧 generate 的 prev 段——`repeat`/`consecutive`（`stage==2 && sequence==streamId
  && lastPair+1==pairIndex`）都跳过，否则 `stage=0` 并同步 `feed(prev, reset=1)`（桥在 signal 后仍要等
  `writeValue`，旧路径也是同步 `waitShared`）后 `stage=1`；清空两槽 pending。
- `hostSubmit(mfIndex, slot)`：`repeat` 时只标 `slotPending/slotRepeat` 不喂桥（`out` 还在、由本次
  `readback` 复用）；否则 `feedAsync(cur, reset=0)`——上传颜色/运动矢量、`gpu.submit(writeValue)`、
  camera 近似、`bridge.frame(wait=writeValue, signal=writeValue+1)`，**不等**桥，记
  `slotSignal[slot]=signalValue`、`slotPending=true`、`fenceValue=signalValue`。
- `hostWait(slot)`：`repeat` 直接返回；否则 `gpu.waitShared(slotSignal[slot])`（等桥把 `out` 写完
  timeline），成功后 `sequence=hookStreamId, lastPair=hookPairIndex, stage=2`，`slotPending=false`。
- `hostUnpack(req, slot, result)`：`gpu.readback(*req.sink, *format)`（vk 队列提交拷贝到回读 buffer +
  同步 fence 后解包到 sink）；`result.valid=true`、`evaluateMs=0`。
- `hostDrain`：两槽里仍 pending 且非 repeat 的 `waitShared` 收口，清 pending/repeat，`stage=0`。
- 生命周期：`shutdown()` 先 `scheduler.reset(*this)`（有预取先等再 drain）再 `gpu.shutdown()` 并销毁桥；
  `newStream()` 只递增 `streamCounter`（不改旧语义，streamId 变化在下次 `generate` 的 non-consecutive 分支
  里 `stage=0` 重喂 prev）。旧的 `feed` 保留给 `hostPreparePair` 的 prev 同步段；旧内联 generate 流程
  已由钩子取代。`result` 口径：调度器覆盖 `uploadMs`=hostPreparePair 墙钟（含首次对之前的
  `feed(prev)` 同步等待）、`evaluateMs`=eval0→wait1（`feedAsync` 提交+等桥）、`readbackMs`=wait1→unpack
  结束、`gpuMs=evaluateMs`、`copyMs=0`、`wallMs` 全程；旧代码只在 `evaluateMs` 报单轮总耗时。`log=1`
  时 `frame:` 行按调度器字段打印，`VFSR4_DEBUG=1` 另有 `feed breakdown`（prev）、`async submit`、
  `wait bridge`、`readback` 分段行。
- **收益与限制**：`vfsr4` 每个 pair 只有一个输出（`mfCount=1`），`HostScheduler` 的预取分支
  （`mfIndex<req.mfCount`）永不触发，两个槽位不产生「下一对 in-between 的提交/回读与当前帧重叠」；
  桥只有一张 `out` 纹理、一条共享 fence，`fsr4_vk.cpp` 的 `uploadAndSignal/download` 也是同步等
  （本次未改 vk 层），所以接入后吞吐与旧同步路径相同（实测噪声内）。两槽环在 `multi>2` 引擎
  （vvfg/vdlssg/vanr）上能重叠多相位输出，对 FSR4 只是统一了边界和生命周期；要真正重叠需改桥
  （双 `out`/双 staging + 异步 fence），风险高，暂不做。

验证（R74 `.venv` Core API 4.2、RTX 3080 Vulkan、`bin\fsr4\` 桥，`media\sintel_trailer_1080p.mp4`
1080p `ffms2 → RGBS → Trim 90..95`，12 帧；临时脚本 `fsr4_hash.py`/`fsr4_cases.py`）：

- 构建：`cmake --build obj\ninja-fsr4 --target vfsr4`（既有 Ninja 树只重编 `fsr4_session.cpp`）EXIT=0。
- 正确性：`order` 12 帧逐帧三平面 md5 与改动前基线 DLL 全部一致；乱序 seek 序列
  `[5,1,2,7,0,11,3,3,8,0,6]`（含同对重复、跳对、回溯）、新 `FrameGen` 两 stream 交替、`multi=3`
  报错文本、YUV420P10 输入 8 帧均与基线一致。
- 耗时：12 帧总墙钟（含初始化）基线 1.78/1.60 s，新版 1.62/1.69 s，无变化（同步桥未变）；
  `VFSR4_DEBUG=1` 1080p 典型：prev `feed breakdown` pack 3–4 / copy in 1.3–2.0 / dispatch 0.6–1.9 /
  wait 3.5–6.1 ms，cur `async submit` pack 3–4 / copy 2 / dispatch 0.7–1.3 ms，`wait bridge` 2.6–2.8 ms，
  `readback` 4.6–4.8 ms；`frame:` n=3 `eval_ms≈10`、`rb_ms≈4.8`、`wall_ms≈15`。

## FlyHigh Engine

`vflyhigh` 封装 [getflyhigh/flyhigh-engine](https://github.com/getflyhigh/flyhigh-engine)（Rust + wgpu，Vulkan/DX12 后端）：纯 CPU 路径，把 `RGBS` 或平面 YUV 打包成 RGBA8 经 C ABI 喂给 `flyhigh.dll`，`multi` 2–8 的任意相位由 `fh_session_mid(t)` 生成（同一对的多个 slot 共享一次 pair 阶段）。目前没有 GPU 驻留桥（不定义 `FG_RESIDENT`，不接受 GPU 帧链；k7 的 `VPY_GPU_CHAIN` 会把整条链保持在 CPU 路径）。

- 引擎包：`flyhigh\flyhigh.dll`、`dxcompiler.dll`、`dxil.dll` 与 `flyhigh\models\flyhighfg2\`（`graph.json`、`flyhighfg.json`、`flyhighfg.bin`）；也认 `flyhigh\lib\flyhigh.dll`、`flyhigh\flyhighfg2\`、`flyhigh\models\` 等布局。插件默认找 `<DLL 目录>\flyhigh\`，`isProxyDir` 以 `flyhigh.dll` 为标记。
- 加载：`LoadLibraryExW(..., LOAD_WITH_ALTERED_SEARCH_PATH)` 动态加载，首次使用时校验 ABI（需 major=1、minor≥15）；不链接任何 GPU SDK。`tune_cache` 指向 `proxy_dir\tune_cache`，自动调优结果跨进程复用。
- 视频默认选项（对齐上游 Stream 的 video mode）：`fast_render=1 linear_t=1 repair=1 keep_static=1 blend=2 skip_pin=1 contrail=2`，RGBA8 sRGB 码值直接插入（不拆 PQ/HLG 传递函数，避免 8bit 线性压缩动态范围）。环境变量可覆盖：`VFG_FLYHIGH_FAST`、`_LINEAR`、`_REPAIR`、`_KEEP_STATIC`、`_BLEND`、`_SKIP_PIN`、`_CONTRAIL`、`_SKIP_REFINE`、`_PRECISE`、`_NEAREST`、`_STATIC_ANCHOR`、`_RENDER`、`_WARMUP`；`VFG_FLYHIGH_MODEL` 指定模型目录（或包内名称，如 `flyhighfg2s`、`models`）；`VFG_FLYHIGH_ADAPTER` 直接传 flyhigh 的 adapter 选择串（`gpu=` 显式指定时按 DXGI 索引映射为 `#<N+1>`，默认自动选高性能 GPU）。
- 会话单例：尺寸/包目录/adapter 相同则跨滤镜复用（seek 不重建，保留引擎与模型），尺寸不同且无持有者时重建，仍有持有者时报错；pair 缓存按 `(streamId, pairIndex, multiFrameCount, format)` 记，同一对只跑一次 pair。
- 实测（R82 核，RTX 3080 Vulkan，1080p sintel `Trim 90..92`，`multi=4`，`log=1`）：初始化约 1.1–1.5 s（含 autotune 与 warm-up，进程内一次）；每个 pair 的第一个 slot 约 35–42 ms（打包+上传 20–28 ms、pair+mid 1–2 ms、回读+解包 13–15 ms），同对后续 slot 约 13–20 ms。日志标签 `vflyhigh`，`log=1` 时输出 `[vflyhigh] session: ...` 与 `[vflyhigh] frame: ...`。
- CPU 路径已接入公共主机调度层 `common/cpu_schedule.h`（`HostScheduler` + `HostSession` 钩子）：`Impl` 实现五个钩子（`hostPreparePair` 打包并上传两张源帧 + `fh_session_pair`；`hostSubmit` 调 `fh_session_mid(t, outSlots[slot])`；`hostWait` 对 `outSlots[slot]` 调 `fh_session_read_rgba`；`hostUnpack` 解包到 `req.sink`；`hostDrain` 逐个读空待取槽）。`outSlots[2]` 与 `rgbaOut[2]` 组成两槽环（对齐 `fg::kHostSlots`），预取的下一张 mid 写入另一槽，不覆盖当前帧；`newStream()` 与 `shutdown()` 调 `scheduler.reset(*this)`，出错/切对/乱序时调度器先等待或 drain 在途工作。
- 实测（RTX 3080 Vulkan，1080p sintel，30 源帧，`log=0`，新构建 `vflyhigh.dll`）：`multi=2` 约 19.3 ms/输出帧（38.5 ms/源帧），`multi=3` 约 15.1 ms/输出帧（45.3 ms/源帧），`multi=4` 约 14.3 ms/输出帧（57.2 ms/源帧），`multi=7` 约 11.9 ms/输出帧（83.5 ms/源帧）；720p `multi=3` 约 8 ms/输出帧。`log=1` 分解：每对首槽 `up_ms≈14–15`（打包+上传+pair）、`eval_ms≈5–12`、`rb_ms≈4.5–4.7`（解包）、`wall_ms≈28–33`，预取槽 `up_ms=0`、`eval_ms≈3.5–4`、`rb_ms≈4.5`、`wall_ms≈8`；与旧文档的约 13–20 ms/输出帧持平（旧数据含 R82 核口径）。
- 许可：引擎代码 Apache-2.0；模型权重（`models\flyhighfg2`）为 CC BY-NC 4.0，仅限非商业使用；`dxcompiler.dll`/`dxil.dll` 为 Microsoft 许可（见发布包 LICENSE）。

### 公共主机调度层：NGX CPU 路径接入 `HostScheduler`（2026-12-20）

`vdlssg` / `vxessfg` 的 CPU `generate()` 路径（`ngx_generate.cpp` 的 `NgxSession::generate`）从
内联的 round-robin 槽位与 `prefetch` 字段改为复用 `common/cpu_schedule.h` 的 `fg::HostScheduler`
（与 `vlsfg`/`vvfg`/`flyhigh` 同一实现）。`NgxSession::Impl` 实现 `fg::HostSession` 五个钩子
（`ngx_session.cpp`），`HostRequest` 不含运动矢量，故 `generate()` 在 `scheduler.run()` 前把
`prevMv`/`curMv` 存到 `hookPrevMv`/`hookCurMv`（持 `g_lock`，仅在本次调用有效）：

- `hostPreparePair`：按 `lastPairValid/lastPairIndex` 与 `pairSeeded/seededPairIndex` 计算
  `nextPair`/`samePair`，执行与旧代码相同的上传顺序（`nextPair` 为假时 `prev` 经 SR 或
  `uploadColor`、`prevMv` 上传 → reset pass → `cur` 经 SR 或 `uploadColor` → `curMv` 上传），
  再 `pairSeeded=false`。reset pass 在 `hostSubmit` 第一次调用之前提交：异步模式下放在
  `resetSlot=(lastHostSubmitSlot+2)%2`（即下一次 `hostSubmit` 所用槽的下一个槽），同步模式
  （`VDLSSG_ASYNC=0` 或 SR 激活）直接 `runPass(... slot<0)` 并同步取 `gpu->timings()`。
- `hostSubmit(mfIndex, slot)`：若 `resetPassPending` 仍为真，先用 `gpu->resolveSlot(resetSlot)`
  把 reset pass 的时间戳读走累加到 `resetEvalMs/resetTotalMs/resetCopyMs`——两槽环下预取必然
  复用 reset 槽，`beginSlot()` 会重置该槽查询回读；之后才 `runPass(false,true,copyColor,copyMotion,
  hookMfCount,mfIndex,affineCur,error,false,slot,async)`。`copyColor=firstOfPair&&!upscalingActive()`、
  `copyMotion=firstOfPair&&hookCurMv`，并记录 `slotPass[slot]=gpu->slotTimings(slot)`（或同步时
  `gpu->timings()`）供 `hostUnpack` 用，因为 reset 计时读取会让 `timings()` 留在 reset pass 上。
- `hostWait(slot)`：`gpu->waitSlot` → `readColorProbe()` → `gpu->readDisable(error, slot)` 存
  `slotSuppressed`。
- `hostUnpack`：`gpuMs=resetTotal+wt.total`、`copyMs=resetCopy+wt.copy`、`suppressed=slotSuppressed
  && mfCount<=1`、`srMs/srGpuMs` 取本次 `hookSr*`；未抑制时 `readbackColor(*gpu,*req.sink,...)`；
  最后写 `lastPairIndex/lastPairValid/seededPairIndex/pairSeeded`、`result.valid=true` 并清零累计。
- `hostDrain`：`gpu->drain()` + 清空 reset 累计/标志 + 清空四个 pair 缓存（放弃的 pass 可能已覆盖纹理）。
- 生命周期：`shutdown()` 先 `scheduler.reset(*this)` 再释放 SR/feature/params/lease；`resetHistory()`
  先 `scheduler.reset(s)` 再清 pair 缓存和 `lastHostSubmitSlot`；streamId 变化在 `generate()` 开头
  清 pair 缓存，过期预取由 `HostScheduler::run` 按键不匹配 `hostWait` 等掉。`VDLSSG_ASYNC` 在 `init()`
  读取一次存入 `asyncEnv`（`#if FG_PLUGIN_VDLSSG` 下 SR 激活时 `asyncRing()` 恒假）。
- `generateTextures`/`generateTexturesMulti`（共享纹理/批量路径）与 GPU 驻留 `residentRun` 未改，
  仍直接用 `runPass` 与 pair 缓存；批量的 `lastPair*` 写入与调度路径共用同一组字段。
- 时序口径变化：调度器覆盖 `uploadMs=prepare 段墙钟`、`evaluateMs=eval0→wait1 墙钟`、
  `readbackMs=wait1→unpack 结束`、`wallMs=整调用`；`gpuMs/copyMs` 仍来自时间戳 query（含 reset）。

验证（RTX 3080、1080p `sintel_trailer_1080p.mp4` trim 90..、R74 `.venv`、`ngx_host.py`）：

- 正确性：`vdlssg` multi=2/3/4 逐帧 md5 与改动前基线 DLL 完全一致；`VDLSSG_ASYNC=0` 与默认同样
  一致。`vxessfg`（代理包 `dev\mpv\vs-plugins\xessfg`）multi=2 异步与 `VDLSSG_ASYNC=0` 一致，multi=3 正常。
- 性能（multi=2，120 输出帧，`wall_ms_per_frame`）：基线 DLL 8.13–8.82 ms，新 DLL 8.26–8.67 ms，
  `VDLSSG_ASYNC=0` 9.58 ms（单次测量，噪声内持平；调度器的预取与旧内联 prefetch 同为两槽重叠，
  宿主瓶颈在 50 MB/帧回读带宽）。
- 测试宿主进程退出码偶发 `0xC0000005`（0x40000015 终止）在基线 DLL 上同样可见，与改动无关。

### 公共主机调度层：ANR CPU 路径接入 `HostScheduler`（2026-12-20）

`vanr` 的 CPU `generate()`（`engines\anr\anr_session.cpp`）从内联的 newFrame/批量缓存/回读
流程改为复用 `common/cpu_schedule.h` 的 `fg::HostScheduler`。`AnrSession::Impl` 实现
`fg::HostSession` 五个钩子；`generate()` 只做参数规范化、streamId 变化时 `scheduler.reset()`、
`setYuvColor` 与 camera affine 计算，然后构造 `HostRequest` 调 `scheduler.run()`（`curMv`
经 `hookCurMv` 传给 `hostPreparePair`）。

- `hostPreparePair`：等价旧 newFrame 块——上传 `cur` 颜色（`fgUploadColor`）→ `pushFrameId=frameId++`
  / `++pushedFrames`（`hookReset = pushedFrames==0` 即旧 `firstPush`）→ 运动来源决策（宿主
  `curMv` → `fgUploadMotion` 并清 NVOF 历史；否则 NVOF `estimateMotion` 含跳组重播种与
  `nvofFails` 计数；否则 `zeroMotion=true`），`hookCopyMotion = curMv||nvofMotion||zeroMotion`。
  同时算 `hookUseBatch = req.mfCount>1 && !gpu->yuv420Enabled()`。
- `hostSubmit(mfIndex, slot)`：批量路径（RGB `multi>2`）只在 `mfIndex==1` 调
  `runPassBatchAsync(hookReset, true, hookCopyMotion, mfCount, slot, affineCur)`——整对 `count`
  个 `EvaluateFeature`（index 1..count）在一条 command list 内、提交到 Gpu ring 槽 `slot` 且
  不等待；同一对的后续 `mfIndex`（2..count）只是批次成员，不动 GPU。单帧路径（2x `count==1`
  与 YUV，含 YUV 多帧逐 index）每次 `hostSubmit` 调 `runPassAsync`（非首 index 传
  `reset=false/copyColor=false/copyMotion=false`，与旧 `runPass` 对同对第二 slot 的调用一致）。
- `hostWait(slot)`：批量成员在首次等待（`batchPending`）时 `waitSlot(batchRingSlot)` 一次、累计
  `slotTimings` 到 `batchEvalMs/GpuMs/CopyMs`、`mapMultiReadback`→`batch.bytes`（一次），后续成员
  跳过等待直接读同一 host 拷贝；单帧路径 `waitSlot(slot)` 累计 `slotTimings(slot)`。两种路径最后
  都 `gpu->readDisable(error, batch?batchRingSlot:slot)` 存 `slotSuppressed[slot]`。
- `hostUnpack(req, slot, result, error)`：`suppressed = !(pushedFrames>2) || (slotSuppressed &&
  req.mfCount<=1)`、`result.valid=true`、`result.gpuMs/copyMs` 取本次槽/批的 `slotTimings` 累计；
  批量未抑制时按 `(mfIndex-1)*batch.stride` 取段走 `fgReadbackColorFromRaw`，单帧走
  `fgReadbackColor`。写 `lastPairIndex/lastPairValid/seededPairIndex/pairSeeded`。
- `hostDrain`：`gpu->drain()` + 清批量 pending/`batch.valid`/`batch.bytes`、各 `HostSlot`、
  `slotSuppressed`、计时累计与四个 pair 缓存（对应放弃的 pass 可能已覆盖纹理）；**不清
  `pushedFrames`/NVOF 历史**（旧代码只在 stream 变化或 `resetHistory()` 清）。
- 生命周期：`shutdown()` 先 `scheduler.reset(*this)` 再释放 feature/params/GPU；`resetHistory()`
  与 `generate()` 的 streamId 变化分支调 `scheduler.reset(*this)` 后再清 `pushedFrames`/NVOF 状态；
  旧同步 `runPass`/`runPassBatch` 已删除，`runPassAsync`/`runPassBatchAsync` 为唯一路径。
- Gpu 限制：`Gpu` 只有 `kRingSlots=2` 个 ring 槽且 `multiOutputs_/multiReadback_` 为全局单份
  （非每槽），因此批次在飞期间同一时刻只允许一个批次占用其 ring 槽；HostScheduler 对同一对
  只提交一次批次（成员不触 GPU）、等待后才进入下一对，满足该约束。
- 时序口径变化：调度器覆盖 `uploadMs`=hostPreparePair 墙钟（含颜色上传与 NVOF
  estimateMotion 的 submit+wait）、`evaluateMs`=eval0→wait1 墙钟、`readbackMs`=wait1→unpack
  结束、`wallMs`=整调用；`gpuMs/copyMs` 取 GPU 时间戳（批量成员复用首次等待的批次累计值，与
  旧代码对每个 slot 报同一批 `passGpuTotalMs` 一致）。

验证（RTX 3080、R74 `.venv` Core API 4.2、`测试数据\1080p` PNG 序列 960×540 输出、
`proxy_dir` 指向 `bin\anr` 包副本、`log=1`；临时脚本 `anr_host.py`/`anr_phase.py`/`anr_seek.py`）：

- 正确性：`rgb` multi=2/3/4/5/6、`yuv420p8` multi=2/3、`yuv420p10` multi=2 逐帧平面 md5
  与改动前基线 DLL 全部一致；`VDLSSG_ANR_NVOF=0`（零场分支）multi=3 一致；乱序 seek 序列
  （forward/backward/far）、Fresh `FrameGen` 新 stream 序列与基线一致。
- 修复记录：首版批量路径崩溃 `0xC0000005`——`runPassBatchAsync` 未把 `ensureMultiOutput`
  返回的 stride 写回 `batch.stride`，`hostWait` 的 `batch.bytes.assign` 长度算成 0/旧值导致
  `hostUnpack` 越界；补 `batch.stride/batch.count` 后全部通过。

## 每帧开销分解（1080p，RTX 3080）

`test\engine_bench.py` 的 `LOG=1` 把插件自报的毫秒数（stderr）和墙钟一起抓出来，宿主时间 = 墙钟 − 自报：

| 插件 | 墙钟/输出帧 | 引擎自报 | 宿主 | 说明 |
|---|---|---|---|---|
| `vdlssg` 6× | 5.99 ms | 0.93 ms（p50 0.61） | 5.06 ms | NGX 评估极快，宿主是瓶颈 |
| `vxessfg` 4× | 6.00 ms | 1.25 ms（p50 1.03） | 4.75 ms | 同上 |
| `vvfg` 4× | 20.17 ms | 每 tween 约 27 ms（p50 26.7，含建 lane 尖峰） | 约 5 ms | 模型 GPU 受限，见 VFG 一节 |
| `vfsr4` 2× | 8.90 ms | 自报含两次喂帧，不可直接比 | 约 5 ms | 打包/回读/等桥各占一部分 |

- DLSS/XeSS 的 5 ms 宿主时间基本就是内存带宽下限：每输出帧要读回 1920×1080×8 B（RGBA16F，25 MB）再写成 3 个 float 平面（25 MB），合计 50 MB；本机内存带宽下 50 MB 约 5 ms，实测 5.06 ms 已经贴着这个地板。
- 打包/回读循环在 `ngx_session.cpp` 由 `parallelRows` 按行分带并行（最多 16 线程，单线程这类搬运只有约 1 GB/s）；`vfg_session.cpp` 的打包与解包现在同样分带并行。再往上加线程没有收益，因为瓶颈已经从单核速度移到内存总线。
- 引擎内部的 GPU 调用是串行的、有状态的（NGX feature、VFG 的 context 状态、FSR4 的 fence 序），不能把一个引擎的求值拆到多线程；唯一的并发维度是 VFG 的多条 lane（各自独立的 context/stream），而它的稳态 GPU 占用已到 70–78%，并发只能填掉空档。
- 想在 DLSS/XeSS 上再降宿主开销，只能减少字节数：例如把回读格式从 RGBA16F 换成 `R10G10B10A2`（10 MB 而不是 25 MB），代价是输出精度掉到 10-bit；1080p 收益约 1.7 ms/帧，4K 才是它的舞台（回读从 66 MB 变 33 MB）。
- `vfsr4` 的 8.9 ms 里 GPU 只占约 3.5 ms，其余是打包（2–3 ms）、上传（1.3 ms）与回读（3–4 ms）；回读已经是 `HOST_CACHED` 内存下的带宽下限。

## 已知限制

1. 各插件各自单进程单尺寸：换分辨率要重启进程。
2. 输入接受平面 YUV（8..16bit，4:2:0/4:2:2/4:4:4，无色度子采样超过 2 倍）或 `RGBS`（`cfRGB` + `stFloat` + 32 bit + 3 平面）；其它格式报 `clip must be RGBS (float32 RGB) or planar 8..16-bit YUV`。
3. 插件把输出帧率乘上 `multi` 并逐帧写 `_Duration`/`_AbsoluteTime`，不要再自己 `AssumeFPS`。
4. `camera` 只对 DLSS 有效。
5. `vdlssg` 与 `vxessfg` 不能同进程共存：NGX 的核（`nvngx.dll`）和 dlssg snippet 都按名字加载、每进程只能 init 一次，先 init 的代理凭自己的 `dlssg_sm86.ini` 固定 `Engine=DLSS` 还是 `XeSS`，后者的 `EvaluateDlssg`/`CreateDlssgFeature` 会返回 `0xbad00004`/`0xbad00001`。插件现在用进程级命名互斥量提前拦截，报 `another NGX engine plugin (vdlssg) already initialized NGX in this process; ... load only one of vdlssg / vxessfg per script`。`vvfg`、`vfsr4` 不受影响（前者只用 CUDA driver API，后者只用 vkd3d + Vulkan）。对比四个引擎跑 `test\all_engines.py`，它按引擎各起一个子进程。
