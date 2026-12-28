# 安装与使用（vs-framegen）

本文件是**所有 release 共用的安装说明**，release 正文只写这一版改了什么。目录结构按
vs-framegen 0.3.0 起写（0.6.0 起为八个 DLL、七个引擎包）；更早的 mpv-playkit 预览包只有四个引擎，
换用新构建的包后才有 ANR。0.6.0 起附件加入 FlyHigh 与 LSFG 两个引擎（`vflyhigh.dll` /
`vlsfg.dll` 与 `flyhigh\` / `lsfg\` 引擎包），随 release 附件提供（见第 6 节）。装法只有两种：

| 场景 | 用哪个 |
|---|---|
| 只想直接看效果 | **mpv-playkit-pre 懒人包**（推荐） |
| 自己有 mpv / VapourSynth 管线要接 | **K7 包**（K7sfunc 的 mpv 覆盖层）+ 本仓库 release 的 `vs-plugins` 附件 |

## 1. 推荐：mpv-playkit-pre 懒人包

<https://github.com/o5-null/mpv-playkit-pre>

解压即用的 Windows x64 便携 mpv（自带 Python、VapourSynth、K7sfunc 预设层），不写注册表、不打安装器。
它只通过 GitHub Actions artifact 交付、不发 release，按档位各取一个**完整包**解压即可
（包是 `7z` 最高压缩率，需要 [7-Zip](https://www.7-zip.org/) 或兼容工具）：

| 档位 | 包 | 用途 |
|---|---|---|
| 默认 | `mpv-playkit-pre-<版本>-windows-x64-vsdlssg.7z`（约 338 MB） | 播放 + 五个帧生成引擎（DLSS-G / XeSS-FG / VFG / FSR4 / ANR），大多数机器选这个 |
| 完整 | `mpv-playkit-pre-<版本>-windows-x64-vs-aji.7z`（约 510 MB） | 默认档的全部内容 + aji（AnimeJaNai libaji）补帧/超分/时序（含 TensorRT / TensorRT-RTX 运行库与 8 个模型） |

**不再需要叠加补丁包**：每个归档都是完整播放器，解压出来的目录结构一致：

```text
mpv-playkit-pre-<版本>-windows-x64-vsdlssg\
  mpv.exe                        ← 自维护构建（带 vf_playkit、vf vapoursynth）
  portable_config\               ← K7sfunc 预设层、脚本
  Lib\                           ← 嵌入式 Python + VapourSynth + 插件
  vs-plugins\
    vdlssg.dll  vxessfg.dll  vvfg.dll  vfsr4.dll  vanr.dll  vanrvk.dll   ← 所有档位都带，脚本首次使用时 LoadPlugin
    dlss45\  xessfg\  vfg\  fsr4\  anr\  ← 五颗帧生成引擎运行时（默认档）
```

`vs-aji` 档是**默认档的完整版**：五颗帧生成引擎与上面完全一样，另外在同样结构上多出
`vs-plugins\aji\`（`vsaji.dll` + `aji.dll` / `aji_trt.dll` / `aji_trtrtx.dll`、
TensorRT 与 TensorRT-RTX 运行库、conf、8 个模型）和
`Lib\site-packages\vapoursynth\plugins\vsaji.dll`。两个包各自独立，想换档就整个目录换掉。

双击 `mpv.exe`（不带文件）会打开 `No file - mpv` 空窗口并常驻：包里
`portable_config\playkit-preset.conf` 默认 `idle = yes`，覆盖了上游 `mpv.conf` 的 `idle = no`，
关窗或按 `q` 退出。双击视频文件、把文件拖进窗口照常播放。

`Ctrl+Shift+p` / `Ctrl+Shift+o` 是 PLAYKIT 的超分/插帧预设开关（走 RIFE / RIFE_AJI），
**不包含这五个帧生成引擎**。帧生成要在 mpv 里单独挂：包里已经带 `portable_config\vs\MEMC_DLSSG_NV.vpy`
这类脚本，加一条滤镜即可，例如

```ini
# input.conf
y  vf toggle vapoursynth="~~/vs/MEMC_DLSSG_NV.vpy"
```

脚本里的 `Multi` / `Preset` / `Scene` 等默认值可以改文件，也可以用 `vf` 的 user-data 覆盖；
播放中调参用 `k7f_vpypar.lua`（见第 2 节）。五个 `MEMC_*.vpy` 依次对应 DLSS-G / XeSS-FG / VFG / FSR4 / ANR。

## 2. 自行搭建：K7 包

<https://github.com/o5-null/K7sfunc>

K7 包指 K7sfunc 的 `mpv\portable_config` 覆盖层（`vs\` 下的 `MEMC_*.vpy`、`scripts\` 下的
`k7f_*.lua`、`script-opts\`）。把它覆盖到自己 mpv 的 `portable_config`，再从本仓库 release 的
`vs-framegen-<版本>.zip` 取 `vs-plugins\`（八个 DLL + 七个引擎包）。

不建议自己从零拼 `vpy`：参数解析、`proxy_dir` 查找、OSD 调参、算力不足降级都在 K7sfunc 的
`MEMC_DLSSG_NV.vpy` / `k7f_vpypar.lua` / `k7f_memc_guard.lua` 里，直接改那三个文件比复刻省事。

### 引擎包位置

引擎包与 DLL 放在同一层（`vs-plugins\<引擎>\`），插件默认就按 `<DLL 所在目录>\dlss45` 找，
手动 `LoadPlugin` 不用写 `proxy_dir`：

```text
<mpv 根目录>\vs-plugins\
  vdlssg.dll
  dlss45\version.dll             ← 与 DLL 同级
  dlss45\dlssg_sm86.ini
  dlss45\dlssg_sm86\runtime\nvngx_dlssg.dll
  dlss45\dlssg_sm86\kernels\fg_kernels.dll
```

K7 的 `MEMC_*.vpy` 为了兼容会先试 `vs-plugins\bin\<引擎>` 再试同级，命中哪个就把绝对路径传给插件。
所以把引擎包多套一层 `bin\` 也能用，但不是发行包的布局；不要把两种混着放，更不要出现
`vs-plugins\bin\dlss45\bin` 这种双 `bin`。

## 3. release 附件

只有一个包：

| 文件 | 内容 |
|---|---|
| `vs-framegen-<版本>.zip` | 八个插件 DLL（`vdlssg` / `vxessfg` / `vvfg` / `vfsr4` / `vanr` / `vanrvk` / `vflyhigh` / `vlsfg`）+ 三个 CUDA cubin（`dlssg_kernels.cubin` / `vsgpu_kernels.cubin` / `cuda_flow_kernels.cubin`）+ 七个引擎包（`dlss45` / `xessfg` / `vfg` / `fsr4` / `anr` / `flyhigh` / `lsfg`），都在 `vs-plugins\` 下、与 DLL 同级；`xessfg\` 内带 `RTXMFG-XeSS\`（xemfg provider 运行库） |

每个 release 正文里附 sha256。覆盖安装会保留你自己的 `portable_config`，只动 `vs-plugins\`。
三个 cubin 必须与 DLL 放在同一目录：`dlssg_kernels.cubin` 供 `vdlssg` / `vxessfg` 的 GPU 驻留路径加载，
`vsgpu_kernels.cubin` 供 `vvfg` / `vlsfg` 的 GPU 驻留路径加载，`cuda_flow_kernels.cubin` 供 `vanr` 的
`anr_flow="cuda"` 原生光流加载。

`flyhigh\` 含 `flyhigh.dll` / `dxcompiler.dll` / `dxil.dll` / `models\`（模型权重 CC BY-NC 4.0，
仅非商用）；`lsfg\` 含 Steam Lossless Scaling 的 `lsfg-vk.dll` / `Lossless.dll`（4.0 的 MAKO 回退
还需 `libvkd3d-shader-1.dll`，按需自备或用 `lsfg_vkd3d` 指定）。

`vvfg` / `vfsr4` 的引擎包是 NVIDIA Video Effects 与 AMD FidelityFX 的原厂二进制（体积大，`vfg` 约
200 MB），release 包里随附，各自目录下带 `licenses\`；单独分发时按各自许可处理。`anr` 包来自游戏
随附的私有运行时，授权见下一段。

ANR（`vanr` / `vanrvk`）的引擎包随附件放在 `vs-plugins\anr\`（`nr_fg.ini` 必须在该目录，
或通过 `proxy_dir` / `VANR_PROXY_DIR` 指定），插件才会加载；只有 DLL、没有 `anr\` 时该插件会
报错退出。`vanr` 走 D3D12，`vanrvk` 走 Vulkan，两者用同一个 `anr\` 包。上游包未附
LICENSE/NOTICE，分发与再分发请自行确认授权。

## 4. 参数

| 参数 | 默认 | 说明 |
|---|---|---|
| `multi` | 2 | 生成倍率；`vdlssg`/`vanr`/`vanrvk` 2-6，`vvfg`/`vflyhigh`/`vlsfg` 2-8（VFG 单 context），`vxessfg` 2-4，`vfsr4` 2 |
| `mv` | 无 | 外部运动矢量 clip（两平面，浮点），不给则由插件自己估 |
| `scene_threshold` | 0.12 | 切镜检测阈值：两帧梯度方向直方图（HOG）距离，超过就不生成中间帧、整对 hold。与亮度无关，闪光/曝光跳变不会误判 |
| `duplicate_threshold` | 0.005 | 重复帧检测：两帧块内亮度最大差低于它就复制前一帧、跳过引擎。luma 归一化到 [0,1]，0.005 ≈ 4.4 个 10bit 码值；0 关闭 |
| `proxy_dir` | 见下 | 引擎包目录名，相对 DLL 所在目录（`vdlssg`→`dlss45`、`vxessfg`→`xessfg`、`vvfg`→`vfg`、`vfsr4`→`fsr4`、`vanr`/`vanrvk`→`anr`、`vflyhigh`→`flyhigh`、`vlsfg`→`lsfg`） |
| `mode` | 1 | 仅 `vvfg`：模型档 `0` low / `1` medium / `2` high；`VFG_MODE` 环境变量可覆盖 |
| `lanes` | 1 | 仅 `vvfg`：多 lane CPU 路径的 lane 数，钳到 `min(lanes, 7, multi-1)`；每条 lane 独立 CUDA context、显存每 lane 约 +0.6 GB；只在 CPU 路径生效，默认保持 1 |
| `provider` | 无（`sm86`） | 仅 `vdlssg` / `vxessfg`：`sm86` = 历史 dlssg_for_sm86 代理（默认）；`mfg` = MFG-Unlocker 风格直接驱动 provider（默认走 Vulkan 通道，`VDLSSG_CHANNEL=d3d12` 退回 D3D12；RTX 20/30，2-6×，要求 `proxy_dir` 下有已签名的 `nvngx_dlssg.dll`，不走 `version.dll` 代理）；`xemfg` = MFGUnlocker.dll XeSS-FG provider（默认 Vulkan，`VDLSSG_CHANNEL=d3d12` 退回 D3D12，2-6×，需 `proxy_dir\RTXMFG-XeSS`）；环境变量 `VDLSSG_PROVIDER` / `VXESSFG_PROVIDER` |
| `xemfg_model` / `xemfg_tensor_cores` / `xemfg_tensor_cores_mask` / `xemfg_scene_change_threshold` / `xemfg_hdr10_flag` / `xemfg_output_ring` | `port` / `1` / `1ffff` / `off` / `off` / `2` | 仅 `vxessfg` 且 `provider=xemfg`：模型（`default` / `port`）、Tensor Core 开关与掩码（16 进制 `0..0x1ffff`）、场景切换阈值（`off` / `intel` / `0..1`）、HDR10 标志（`off` / `stock`）、输出环（`1` / `2`）；无 `provider=xemfg` 时传入报错 |
| `lsfg_model` | 3.1 | 仅 `vlsfg`：`3.1`（`lsfg-vk.dll` 的 SPIR-V，可走 GPU 驻留）/ `4.0`（`Lossless.dll` 经 `libvkd3d-shader` 转 SPIR-V 并缓存；首版仅 CPU 路径、仅 SDR sRGB，无 perf/fp16 变体） |
| `lsfg_perf` / `lsfg_fp16` | 0 | 仅 `vlsfg`：性能模式 / fp16 加速（需 Vulkan 1.2 + `shaderFloat16`）；4.0 不支持 |
| `lsfg_flow` | 1.0 | 仅 `vlsfg`：光流强度，钳到 `0.25..1.0` |
| `lsfg_color_space` / `lsfg_transfer` | srgb | 仅 `vlsfg`：输入色彩空间（`srgb`/`hdr10`/`scrgb`/`dcip3`）与传输函数（`srgb`/`linear`/`pq`/`hlg`/`scrgbnl`/`dcip3`） |
| `lsfg_dll` / `lsfg_lossless_dll` / `lsfg_vkd3d` / `lsfg_cache_dir` | 空 | 仅 `vlsfg`：`lsfg-vk.dll`（3.1）/ `Lossless.dll`（4.0）/ `libvkd3d-shader-1.dll`（4.0 缓存未命中时）/ 4.0 的 SPIR-V 缓存目录（默认 `%LOCALAPPDATA%\vs-framegen\lsfg4-cache`） |
| `gpu` | 无 | 指定适配器；多卡机器建议不填，插件跟随代理 install 记录里的卡 |
| `camera` | 0 | 0 自动 / 1–3 强制某种相机模型；一般不动 |
| `log` | 0 | 1 时每帧在 stderr 打计时与槽位 |
| `force8bit` | 0 | 1 时把输出压回 8 bit |
| `preset` | 无 | 仅 `vdlssg`：`a` 或 `c`；不给就沿用引擎包里的值（出厂是 `a`） |
| `sr` | 无 | 仅 `vdlssg`：超分上限，`1080`（= `h:1080`）/ `w:1920` / `h:1080,w:1920` / `1920x1080` / `2x` / `dlaa`（不放大、只锐化）；按源比例缩放不拉伸，目标不大于源时自动跳过；`multi=1` 即只超分不插帧 |
| `sr_order` | 1 | 仅 `vdlssg`：`1`（默认）先补帧再超分——插帧在源尺寸做、交付帧逐张放大；`0` 先超分再补帧——补帧在目标尺寸做（零拷贝，边缘/运动矢量更准，但 SR 历史被插出的帧打断）；`multi=1` 时不能给 |
| `sr_sharpness` | 0 | 仅 `vdlssg`：DLSS 对比度自适应锐化，`-1..1` 钳制、`0` 不注入；`sr=dlaa` 时单这一项也生效 |

直接调用示例：

```python
core = vs.core
core.std.LoadPlugin(r"D:\mpv\vs-plugins\vdlssg.dll")
out = core.vdlssg.FrameGen(src, multi=6, preset="c")
```

## 5. 模型预设（`preset`，仅 DLSS-G）

预设不是 NGX API 参数，而是引擎包里 `dlssg_sm86.ini` 的 `[DLSSG] Preset` 键，解锁代理在装载
`version.dll` 的那一刻钉死。插件因此在装载代理**之前**改写这个值：

| 值 | 语义 | 1080p 6× 每输出帧（RTX 3080） |
|---|---|---|
| `a` | 出厂模型 | wall 6.4 ms / GPU 3.9 ms / p50 3.1 ms |
| `c` | FG Lite，生成帧的 GPU 时间少约三成 | wall 6.0 ms / GPU 3.6 ms / p50 2.7 ms |

画质：静态画面与 `a` 逐像素相同；运动段 PSNR 45.6–48.0 dB，差别集中在 HUD 与遮挡边缘。
`preset="b"`（UI 重组）会直接报错：它要同时拿到无 UI 画面、UI 颜色与遮罩，本插件只有一张已合成的
画面，运行库只会按 `a` 跑。

两点行为要注意：

- 改写**落在引擎包文件上**。跑过 `c` 之后包就停在 `C`，下次不给 `preset` 也会是 `c`；想回到 `a`
  就传 `preset="a"` 跑一次。mpv 侧的 K7sfunc 脚本默认 `preset=a`，每次播放都会顺手顶回 `a`。
- 预设是**进程级**的。同一进程里第二个过滤器要求不同预设会报错，换预设要另起进程（mpv 里换预设
  等于重建滤镜，没问题；一次 vspipe 里挂两条只能用同一个值）。

## 6. 引擎与硬件

| 插件 | 引擎 | 倍率 | 依赖 |
|---|---|---|---|
| `core.vdlssg.FrameGen` | DLSS-G | 2-6× | RTX 20/30 系（sm86 解锁）；6× 需要本仓库 `dlss45` 包 |
| `core.vxessfg.FrameGen` | XeSS-FG（model 15） | 2-4× | 无硬件锁定，走同一套代理；上限 4×（`MaxGeneratedFrames=3`）；sm86 上旧的 3×/4× `0xe0d55001` 已由新桥修复；`provider=xemfg` 走 MFGUnlocker XeSS-FG provider（2-6×，需 `xessfg\RTXMFG-XeSS\`） |
| `core.vvfg.FrameGen` | VFG（NVIDIA Video Frame Generation） | 2-8× | NVIDIA Video Effects 运行库（不随本仓库源码分发） |
| `core.vfsr4.FrameGen` | FSR4（AMD FidelityFX Frame Generation） | 2× | Vulkan，需 vkd3d-proton 运行库（不随本仓库源码分发） |
| `core.vanr.FrameGen` | ANR（Apex Neural Rendering，D3D12） | 2-6× | 引擎包 `anr\` 随 release 附件提供；上游无 LICENSE/NOTICE，再分发自行确认授权 |
| `core.vanrvk.FrameGen` | ANR（Apex Neural Rendering，Vulkan） | 2-6× | 同上，两个后端共用一个 `anr\` 包 |
| `core.vflyhigh.FrameGen` | FlyHigh（FlyHigh Engine，wgpu） | 2-8× | 引擎包 `flyhigh\` 随 release 附件提供（模型权重 CC BY-NC 4.0 仅非商用）；纯 CPU 路径，无 GPU 驻留 |
| `core.vlsfg.FrameGen` | LSFG（Lossless Scaling） | 2-8× | 引擎包 `lsfg\` 随 release 附件提供（Steam Lossless Scaling 的 `lsfg-vk.dll` / `Lossless.dll`） |

`dlss45` 引擎包与 stock `dlssg_sm86` 的唯一差别是 `MaxGeneratedFrames=5`：stock 最高 4×，6× 只能用它。
0.6.0 起源码七个引擎、八个发布 DLL（ANR 的 D3D12/Vulkan 两个后端；FlyHigh / LSFG 随附件分发），`build.bat` 一次编九个（`sront.dll` 是 SR 对照构建，不随 release 分发）。

## 7. 排错

| 现象 | 原因 / 处理 |
|---|---|
| `proxy version.dll not found in the plugin directory` | `proxy_dir` 指错了，或引擎包没和 DLL 同级 |
| `LoadLibraryW(version.dll) failed` | 同目录缺 `dlssg_sm86\runtime\nvngx_dlssg.dll` 等运行库，重下完整引擎包 |
| `CreateDlssgFeature` 返回 `0xbad00002` | 多卡机器选错卡；删掉 `gpu=` 让插件跟随代理，或换一个索引 |
| `another NGX engine plugin ... already initialized NGX` | `vdlssg` 与 `vxessfg` 不能同进程，按引擎分进程 |
| `only one frame size, pixel layout and engine per process` | 一个进程里挂了两种尺寸/格式的源 |
| `preset must be "a" ... or "c"` / `preset b ... is not offered` | 见第 5 节 |
| 画面变糊但帧率没涨 | 可能落到 `_DLSSGFallback`（运动估计失败），开 `log=1` 看 stderr |
| 越跑越占空间 | `dlss45\dlssg_sm86\logs\dlssg_sm86.log` 每个进程追加一条，可随时删 |

底层机制、四引擎对照实测见 `docs\` 下的 `vdlssg-presets.md`、`vdlssg-multiframe.md`、`engines-benchmark.md`。
