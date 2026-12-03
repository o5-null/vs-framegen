# HDR10 处理现状：vsdlssg 与 vfg（2026-11-27）

被测样片：`测试数据\hdr10.mkv`
`ffprobe`：vp9 Profile 2 / 3840x2160 / yuv420p10le / color_range=tv / bt2020nc / smpte2084(PQ) /
bt2020 / 30000/1001 fps / 4:19.659。

引擎构建：`vs-dlssg\bin\vdlssg.dll`（2026-11-26）、`vs-dlssg\bin\vvfg.dll`（2026-11-26）。

## 结论

1. **两条链路都不做 HDR 感知处理**。源码里没有任何 `_Transfer` / `_Primaries` 读取，没有 PQ/HLG
   的 EOTF/OETF，没有 primaries 变换，也没有色调映射。
2. **补帧在“编码码值域”完成**：YUV→RGB 只做矩阵 + 量化范围换算，引擎（DLSS-G / NVVFG）对
   码值做插值，结果再按同一矩阵转回 YUV420P10。实测中间帧亮度落在码值算术中点附近，而不是
   线性光中点（见下表），因此只对 SDR 数值上正确。
3. **HDR 标签原样透传**：输出帧由 `newVideoFrame(..., a, core)` 以源帧作 propSrc，继承
   `_Matrix/_Transfer/_Primaries/_Range`；生成帧只多出 `_DLSSG*` 时间轴/标记属性。
4. **位深与帧率**：10bit 源输出仍为 10bit `YUV420P10`，帧率 ×2（59.94 fps）。
5. 因此 HDR10 片源补出的中间帧**绝对亮度偏低**（PQ 码值中点对应的 nit 远低于线性光中点），
   亮度渐变/闪光处会有明暗跳变；色相与色域不错乱（矩阵一致），也不会丢 HDR 标签。
6. 文档层面已经声明此限制：`vs-dlssg\README.md:8,130`、`vs-dlssg\docs\mpv-dlssg.md:45`
   （“只做补帧，不做色调映射”）。

## 代码路径

| 位置 | 行为 |
| --- | --- |
| `vs-dlssg\src\fg_props.cpp:81-102` | `applySourceColor()`：从源帧读 `_Matrix`（缺则用 `_ColorSpace`）、`_Range`（==1 为 full）、`_ChromaLocation`；**不读 `_Transfer`/`_Primaries`** |
| `vs-dlssg\src\fg_filter.cpp:350` | `newVideoFrame(..., a, core)`，a=源帧 → 输出继承全部颜色属性 |
| `vs-dlssg\src\fg_props.cpp:17-45` | `applyTimelineProps()` 只改 `_Duration*`/`_AbsoluteTime`/`_SceneChange*` |
| `vs-dlssg\src\yuv.h` | `yuvCoefficients()` 支持 1/4/5/6/7/9/10（9/10=BT.2020：kr 0.2627/kg 0.6780/kb 0.0593）；YUV↔RGB 只有矩阵+量化范围，**无传递函数** |
| `vs-dlssg\src\ngx_session.cpp:60` | 引擎工作缓冲：DLSS-G 用 `R16G16B16A16_FLOAT`，XeSS-FG 用 `R10G10B10A2_UNORM`；值仍是码值域浮点 |
| `vs-dlssg\src\ngx_session.cpp:932-960` | `yuvRowToRgb()` 逐行按矩阵转 RGB 后送引擎 |
| `vs-dlssg\src\ngx_session.cpp:1137-1145` | 回读 `R10G10B10A2`，解包三通道（alpha 丢弃）再转回 YUV |
| `vs-dlssg\src\ngx_session.cpp:1451-1452` | GPU YUV 回读打包位深 `(force8Bit \|\| bits<=8) ? 8 : 10` |
| `k7sfunc\src\k7sfunc\mod_vpy.py:409-515` | `FRAMEGEN_VPY()`：YUV 源直通插件；仅 RGB 源 `core.resize.Bilinear(..., format=vs.YUV420P10, matrix_s="709")`（492 行，硬编码 709） |

## 实测证据

### 属性透传（6 帧片段，`multi=2`）

vdlssg 链与 vvfg 链输出均为 12 帧、3840x2160、59.940 fps、`YUV420P10`；每张生成帧
（`_DLSSGGenerated=1`）都携带 `_Matrix=9,_Transfer=16,_Primaries=9,_Range=0`，与源帧一致。
部署在 `测试环境\mpv-lazy-nv\vs-plugins\vdlssg.dll`（2026-11-22 构建）行为相同。

### 插值域探针（合成纹理帧，避免 fallback）

两帧纹理相同、整体亮度不同，`_Matrix=9,_Range=0,_Transfer=16,_Primaries=9`，
`scene_threshold=1.0` 关闭切镜检测，取中间帧 Y 平面均值：

| 亮度对 | 码值 | 码值中点 | 线性光中点 | vdlssg 实测 Yavg | vvfg 实测 Yavg |
| --- | --- | --- | --- | --- | --- |
| 100 → 1000 nit | 509 → 723 | 616 | 666（552 nit） | 605.7（290 nit） | 624.7（356 nit） |
| 100 → 4000 nit | 509 → 855 | 682 | 792（2057 nit） | 628.9（372 nit） | 686.5（685 nit） |

vvfg 基本等于码值算术中点；vdlssg 更靠近前一帧（自身运动/混合权重），但两者都远离线性光中点。
→ 插值发生在 PQ 码值域，没有解码到线性光。

### 纯色帧

无纹理的纯色帧对会被判无效（`_DLSSGFallback=1`，保持前一帧），两条链路一致；这解释了一些
亮度骤变场景下的“重复帧”。

## 路径差异与坑

- **mpv 播放路径的帧属性更少**：`vf_vapoursynth` 只写 `_ColorSpace=9`、`_ColorRange=1`、
  `_ChromaLocation`，没有 `_Matrix/_Range/_Transfer/_Primaries`。插件靠 `_ColorSpace` 回退拿到
  矩阵；`_Range` 缺失原先一律按 limited（本片正确，full-range 源会误判）。
  **已修**（2026-11-27）：`_Range` 缺失且没有 `_Matrix` 时改读 `_ColorRange`，按 mpv/libavcodec
  枚举（1=limited、0=full）解释。
- mpv 的 `_ColorRange` 语义与 VS 相反（`mpv-src\video\filter\vf_vapoursynth.c:175`：
  limited 写 1）；正因为相反，别名只在「无 `_Range` 且无 `_Matrix`」的 mpv 签名上生效。
- **场景检测**：原先插件默认 `scene_threshold=0.15`（亮度减均值后的平均绝对差），k7sfunc 的
  `FRAMEGEN_VPY`/vpy 默认 0.25（k7f 只传值，判定在插件内置检测器）。亮度类判据在 HDR 里两头都
  不对：爆闪/闪白会误判切镜（hold 成重复帧），而暗部大范围渐变又可能漏判。**已重做**（2026-11-27）：
  判据换成两帧亮度梯度方向直方图（HOG，9 bin 无符号、4 像素采样）的 L1/2 距离，默认 **0.12**；
  有效梯度覆盖 <5% 的帧（黑场/渐隐/纯色）直接判非切镜。HOG 不含亮度，HDR 爆闪（实测 0.035–0.069）
  与真切镜（0.17+）之间有 2.5 倍以上间隔。另加 `duplicate_threshold=0.005`（32px 块内亮度最大差）
  做重复帧判定，命中即复制前一帧、跳过引擎。
- **部署版本落后**：`测试环境\mpv-lazy-nv\vs-plugins` 里的 vdlssg/vvfg 是 11-22 构建，
  repo `bin` 是 11-26；本次行为结论对两者都成立。
- **RGB 输入硬编码 709**：`mod_vpy.py` 的 RGB→YUV 出口**已修**（2026-11-27）：按源 `_Matrix`
  →`_ColorSpace`→`_Primaries`（BT.2020 → 2020ncl）选矩阵，不再硬套 709。注意 `mod_memc.py` 等
  其它 MEMC 模块仍写死 709，不在本次范围。
- **>10bit**：GPU YUV 路径只接受 8/10bit（`d3d12_ctx.cpp:459,467-475`），12/16bit 源走 CPU 路径，
  输出位深仍随源。

## 本次修复（2026-11-27）

| 文件 | 改动 |
| --- | --- |
| `vs-dlssg\src\frame_gen.cpp`（现拆为 `fg_props.cpp` / `fg_scene.cpp` / `fg_filter.cpp`） | `_Range` 缺失且无 `_Matrix` 时读 `_ColorRange`（mpv 枚举 1=limited/0=full）；`isSceneCut()` 换成 HOG（`measureScene()`，9 bin 无符号、step 4、幅值门限 0.02、覆盖门限 5%），`scene_threshold` 默认 **0.12**；新增 `duplicate_threshold` 默认 0.005、`_DLSSGFallback=4`（重复帧）与 `_DLSSGDuplicate` |
| `k7sfunc\src\k7sfunc\mod_vpy.py` | RGB→YUV 出口不再写死 `matrix_s="709"`，新增 `_framegen_matrix_s()`：`_Matrix` → `_ColorSpace` → `_Primaries`(BT.2020→2020ncl) → 709；`FRAMEGEN_VPY` 增加 `duplicate` 参数 |
| 四个 `vs-dlssg\mpv\MEMC_*.vpy` | `Scene = 0.25 → 0.12`，新增 `Dup = 0.005` |
| `vs-dlssg\README.md`、`vs-dlssg\docs\engines.md`、`docs\install.md`、`docs\vdlssg-plugin.md`、`docs\vdlssg-presets.md`、`docs\vsdlssg-vs-vdlssg.md` | 同步新的阈值默认值与检测口径、`_Range`/`_ColorRange` 回退说明 |

验证状态：pytest 套件 48 passed（Python 侧）；四个 DLL 已用 `vs-dlssg\src\build.bat` 重新编译，
合成片源与真实素材（TANKCHAIR / Ramparts / PV / HFR / HDR10-4K）上验证通过，4K 检测开销可忽略
（128.0 vs 128.4 ms/源帧）。

## 本次实现（2026-12-03，HDR10 PQ 线性光补帧）

| 路径 | 改动 | 结果 |
| --- | --- | --- |
| VS 插件 DLSS（`vdlssg`/`vxessfg`） | `ColorFormat` 增加 `transfer/primaries`；`applySourceColor` 读取 `_Transfer/_Primaries`；`yuvRowToRgb()` 在 YUV→RGB 后做 PQ/HLG EOTF，`YuvRowWriter` 在 RGB→YUV 前做逆变换；CPU/GPU 上传与回读（`yuvRowToRgb`、`kYuvToRgbShader`、紧凑 `kYuv420Shader`）同步 | 合成 100→1000 nit：生成帧 611.6（旧 605.7，码值中点 616，线性光中点 666）；真实静态 HDR10：生成帧 283.9（源 283.4） |
| VS 插件 DLSS RGB10 实验（`VDLSSG_HDR_RGB10=1`） | DLSS 颜色纹理改为 `R10G10B10A2_UNORM`，上传前把线性光重新编码成 PQ 码值，回读不再二次编码；`opt.colorBuffersHDR=true`；`Gpu::enableYuv420` 接受 RGB10，紧凑 shader 用 `transfer=2` 只做矩阵/量化 | 真实静态 283.4（源 283.4，正确）；合成 605.6（PQ 码值域，等同旧行为）。官方格式一致，但引擎在码值域插值，不优于 FP16 线性 611.6；RGB10 也走 GPU 紧凑回读（10-bit packed），4K 样片 `rb` 约 6–10 ms，不再逐像素走 CPU |
| VS 插件 VFG（`vvfg`） | 保持码值域，不做线性化/反变换（`vfg_session` 显式传 `transfer=2`） | 真实静态 HDR10 生成帧 283.5（源 283.4，正确）；合成片仍为码值中点 624.7。**VFG 引擎不接受本桥的线性输入**：线性输入+反变换会掉到 205，线性输入不反变换掉到 64.8，PQ 输入+反变换升到 806；因此不能在 VFG 侧做线性光，需引擎提供线性模式或保持现状 |
| 原生 DLSS 桥 | `bridge_pipeline::colorOf()` 补 `transfer/primaries`；`d3d12_ctx` 的 `kYuvToRgbShader` 解码、`kRgbToYuv420Shader` 与紧凑 `kYuv420Shader(8)` 编码，`ShareParams`/`YuvParams` 增加 `transfer` | 与 VS 插件共用桥实现，待 mpv 原生滤镜实测 |
| mpv `vf_vapoursynth` + VS/原生旁路 | 输出 `_Matrix/_Transfer/_Primaries`，DV 时加 `_DolbyVision`；VS `fg_filter` 检测后保留源帧并标 `FB_SUPPRESSED`；原生 `vf_playkit` 检测 `PL_COLOR_SYSTEM_DOLBYVISION`/`dovi` 后 `pk_enter_bypass` | 插件据此识别 PQ/HLG；DV 输入不再送引擎，保留源帧（实测 `fallback=2`、亮度 509 不变） |

关键限制：

1. **杜比视界**：已旁路。VS `fg_filter` 检测 `_DolbyVision` 后复制前一源帧并标 `FB_SUPPRESSED`；原生 `vf_playkit` 检测 `PL_COLOR_SYSTEM_DOLBYVISION`/`dovi` 后进入 `pk_enter_bypass`。不做 IPTPQc2 重建，也不生成 DV 帧；P8.1 若想去掉旁路，需要只取 HDR10 基础层并按 PQ 补帧。
2. **HDR10+ 动态元数据**：mpv 把它放在 `params.color.hdr`；生成帧复制的是相邻源帧的元数据，不是插值后的值。当前未改；HDR10 静态元数据在容器里，不经 VapourSynth。
3. **4:2:0 色度**：线性化在 YUV→RGB（色度已双线性上采样）之后；回写时色度按 2×2 块平均的是“编码后的 PQ 码值”，与编码器 box filter 一致，但不是严格的“线性域平均后再编码”。影响小于亮度，暂不展开。
4. **VFG**：`vfg_bridge_gpu` 的 D3D11 VP 仍只做 YUV↔RGB（PQ/G22），没有线性光；与 VS 插件 VFG 的结论一致。
5. **DLSS 官方 HDR 建议** 是 UINT10/RGB10 + HDR10/BT.2100，不支持 FP16/scRGB。本桥用 `VDLSSG_HDR_RGB10=1` 做过对照：RGB10 缓冲区按官方约定装 PQ 码值，真实静态 283.4 正确，合成 100→1000 nit 为 605.6（码值域插值）；FP16 路径先解到线性光，合成 611.6，静态 283.9 也正确。RGB10 更符合官方格式，但插值质量不优于 FP16。RGB10 的 GPU 紧凑回读已启用（`enableYuv420` 接受 RGB10，紧凑 shader 按 `transfer=2` 只做矩阵/量化），4K 样片 `rb` 约 6–10 ms。默认仍保持 FP16。

## 复现

- 探针脚本：`C:\Users\benben\AppData\Local\Temp\opencode\hdr10probe\pq_textured.py`、
  `flags_real.py`、`old_plugin.py`、`pq_domain.py`
- 测试套件：`.venv\Scripts\python.exe -m pytest test\suite` → 48 passed（2026-11-27）；
  其中 `test\suite\cases\test_30_color.py:102-121` 只验证 10bit→16bit PNG 不丢精度，
  **没有覆盖 vdlssg/vvfg 的 HDR10 用例**。
