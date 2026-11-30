# ANR FG 接入 vs-framegen 实现记录

日期：2026-11-29
状态：已实现、已通过判据验证（仅本地提交，未发布）
相关：`docs/anr-fg-integration-research-2026-11-28.md`（前期可行性研究）、`vs-dlssg/src/anr_session.{h,cpp}`、`vs-dlssg/src/fg_io.{h,cpp}`、`vs-dlssg/src/fg_filter.cpp`（帧循环）

## 1. 结论

`vs-dlssg` 新增第六个引擎 `anr`（插件名 `vanr`，滤镜 `core.vanr.FrameGen`），直接 `LoadLibrary` ANR 包里的 `nvngx_dlssg.dll` 并在自己的 `NVSDK_NGX_Parameter` 上调用其 D3D12 导出，不经过 `_nvngx.dll`、不链 `nvsdk_ngx_d.lib`、不需要 OptiScaler。

实测（1080p 实拍 40 帧，隔帧真值）：

| 指标 | 数值 |
| --- | --- |
| 生成帧 vs 真值 PSNR | **28.74 dB** |
| 直接复制左帧 vs 真值 | 23.13 dB |
| 生成帧 vs 左帧 | 34.30 dB |
| 生成胜出左帧的帧数 | 35 / 38 |

几何判据（960×540，竖条每帧移 8 px，重心法）：2X 每个中点槽稳定落在 t=0.49–0.53，即真实中点。

**限制：只支持 2X。** `multi` 上限由 `engineMaxMulti(Engine::Anr)` 返回 2，传 3 及以上在创建节点时报错。

## 2. 为什么只支持 2X

ANR 包按 `MultiFrameCount/MultiFrameIndex` 自己算 t，但它的 t 表不是均分的，且整体被推进了约半个对。实测（同一竖条判据，34 个稳定对取均值）：

| count（= multi-1） | slot1 | slot2 | slot3 | slot4 | slot5 |
| --- | --- | --- | --- | --- | --- |
| 1（2X） | **0.491** | — | — | — | — |
| 2（3X） | 0.691 | 1.224 | — | — | — |
| 3（4X） | 0.771 | 1.140 | 1.431 | — | — |
| 5（6X） | 0.833 | 1.072 | 1.224 | 1.431 | 1.631 |

理想值应为 0.500 / 0.333·0.667 / 0.25·0.5·0.75 / 0.167…0.833。count=1 正确，count>1 全部偏到「对起点 + 半个对以后」，且中间槽互相颠倒（3X 的 slot1 落在 slot2 之后）。与运动幅度无关（每帧 80 px 与 8 px 的偏移量一致），与 `BackbufferFrameID` 无关（改成同一对共用 ID，输出逐位不变）。

## 3. 关键实现决定

### 3.1 喂帧前移一对（`fg_filter.cpp` 的 `kFeedAhead`）

包的 `EvaluateFeature` 返回的是「它此前已完整看到的两个真实帧」之间的插值，而不是刚推进去的那一帧与上一帧之间的插值。因此直接用 `(srcA, srcA+1)` 会产生恒定滞后一整对的输出（二值阶跃判据：`[0,0,0,0,1]` 的第 7 帧应为 0.5，实测 0.0）。

`FG_PLUGIN_VANR` 下 `constexpr bool kFeedAhead = true`，输出帧 n 仍属于 `(srcA, srcA+1)`，但交给引擎的是 `(srcA+1, srcA+2)`：

- `arInitial` 额外请求 `srcA+2`；motion clip 请求也整体前移一帧；
- 尾部 hold 条件增加 `srcA + 2 >= numFrames`（需要额外一帧余量）；
- 场景判定、帧属性、`newVideoFrame`、`applyTimelineProps`、`pairIndex` 全部仍用 `a`/`b`/`srcA`，只有交给会话的 `prev/cur` 用 `feedA/feedB`。

### 3.2 每对一次 evaluate（`AnrSession::generate`）

原实现仿 DLSS-G 的两 pass（先推 prev，再推 cur）。在 `kFeedAhead` 下第一 pass 推的 `prev`（= srcA+1）与上一对第二 pass 推的 `cur`（= srcA+1）是同一帧，包的历史里出现两张相同的 backbuffer，判定静止，每个中点槽都回吐真实帧（960×540 竖条：所有 slot1 的 `frac = +0.000`，精确落在 feedA 上）。

改成每对只做一次 evaluate（推 `cur`），包的一对滞后正好落在本对上：

- `firstPush = newFrame && impl.pushedFrames == 0` 决定 reset；
- `pushedFrames` 每对 +1；`primed = pushedFrames > 2`，流的头两对 `suppressed`（历史不够，交给宿主复制真实帧）；
- 一对内的多个中间槽共用同一个 `pushFrameId`（`BackbufferFrameID`）。

### 3.3 参数与格式

- 颜色 `R16G16B16A16_FLOAT`，深度 `R32_FLOAT`（常量），motion `R16G16_FLOAT`，与 `d3d12_ctx.h` 的 `Gpu` 现成布局一致。
- `colorBuffersHDR = (fgColorFormatFor(Engine::Anr) == DXGI_FORMAT_R16G16B16A16_FLOAT)`（= 1）。缺这一项时日志报 `no program for RGBA16F colors (format 10, HDR 0)` 并 `EvaluateFeature failed (NGX 0xbad00001)`。
- `pOutputRealFrame` 也绑了 `Gpu::realTexture()`（`d3d12_ctx` 新增 `real_` 与 `realState_`，evaluate 前切 UAV）。实测对输出无影响，但 DLSS-G 契约要求非空，保留。
- `nr_fg.ini` 的 `path` 被强制改写为 `d3d12-packed`：`auto` 在 NVIDIA 上选 `vulkan-coopmat`，而 Vulkan 路径需要游戏队列与 DXGI 镜像纹理。Ampere 上该路径无专用程序，包自动降级到 `fg-lite-any-coopmat-scrgb16`（32.2 MiB），属正常。

### 3.4 部署

包必须整目录放在插件 DLL 旁边：`bin\anr\{nvngx_dlssg.dll, nr_fg.ini, path_table.json, size_table.json, kernels\, kernels-portable\, adapters\, programs\}`。所有资源都相对 provider 自身模块路径解析，缺一个就起不来。`isProxyDir()` 以 `nr_fg.ini` 作为该目录的标识文件。

## 4. 代码位置

| 文件 | 内容 |
| --- | --- |
| `vs-dlssg/src/fg_io.{h,cpp}` | 从 `ngx_session.cpp` 搬出的通用像素 IO：`fgColorFormatFor` / `fgUploadColor` / `fgReadbackColor` / `fgUploadMotion` / `fgFillConstantInputs` / `fgBuildEvalOptions` / `fgFitGlobalAffine` / `fgParallelRows` |
| `vs-dlssg/src/anr_session.{h,cpp}` | `AnrValue`/`AnrParameter`（自实现 `NVSDK_NGX_Parameter`）、`AnrProvider`（`LoadLibraryW` + 10 个 D3D12 导出）、`forceD3d12Path`、`rewriteAnrPath`、`pickAdapter`、`evaluateDlssg`（逐条复刻 NGX helpers 的 Set 序列）、`Impl::init/shutdown/runPass/generate` |
| `vs-dlssg/src/fg_types.h` | `Engine::Anr`、`engineMaxMulti` 返回 2（附实测依据） |
| `vs-dlssg/src/profiles.h` | `FG_PLUGIN_VANR`（`vanr` / `anr_session.h` / `anr` / `FG_PROXY_DIR L"anr"`） |
| `vs-dlssg/src/fg_filter.cpp` `fg_create.cpp` `fg_scene.cpp` `fg_props.cpp` | `kFeedAhead`（`fg_filter.cpp:45-49`）、`isProxyDir` 识别 `nr_fg.ini`（`fg_create.cpp:44-52`）、preset 报错带引擎名（`fg_create.cpp:140-169`）、`duplicate_threshold` 钳到 [0,1]（`fg_create.cpp:299-306`）——这些当时都还写在 `frame_gen.cpp` 一个文件里 |
| `vs-dlssg/src/d3d12_ctx.{h,cpp}` | `realTexture()` / `real_` / `realState_` |
| `vs-dlssg/src/build.bat` | `call :build_one vanr FG_PLUGIN_VANR "frame_gen.cpp anr_session.cpp d3d12_ctx.cpp fg_io.cpp"` |

## 5. 验证方法与判据

所有判据都用 VapourSynth 脚本 + `vspipe` 跑（脚本在临时目录，不在仓库内）：

1. **几何判据**（首选）：960×540、41 帧、高斯竖条每帧平移 8 px（远小于条宽），重心法定位每帧条的位置。2X 每个中点槽应落在 t≈0.5。
2. **二值阶跃**：`[0,0,0,0,1]`，唯一非平凡对的插值槽应为 0.5。注意 `BlankClip` 默认 240 帧，判据片必须显式 `length=1`。
3. **实拍真值**：`测试数据\1080p` 的 40 张连续帧，偶数帧就是其奇邻居的真值，直接算 PSNR。
4. 插件要求最小 640×360（320×180 报 `CreateFeature failed (NGX 0xbad00000)`）。

## 6. 未做与后续

- **3X 及以上**：需要弄清包内部 t 表的来源。可能的路线：① 向 Apex 确认 `MultiFrameCount/MultiFrameIndex` 的正确用法；② 对每个 count 实测 t 表后做 index 重映射（实测 t 非单调、槽位交叉，重映射需要额外缓存多帧，代价与收益都不明朗）；③ 只把 2X 作为产品能力（当前选择）。
- **画质**：`fg-lite` 在大位移（每帧 80 px）下表现为两帧叠混而非运动补偿中点（峰值检测看到两个半高峰）；小位移正常。未与 DLSS-G / RIFE 做 VMAF 对比。
- **性能**：未做 1080p/4K 的 ms/帧基准。
- **许可**：ANR 包没有任何 LICENSE/NOTICE，本插件不打包、不镜像其内容，只支持"用户自带 ANR 安装目录"。

## 7. 构建与运行

```bat
cd /d E:\code\dlssg-vfi\vs-dlssg\src
build.bat vanr
```

```python
core.std.LoadPlugin(r"E:\code\dlssg-vfi\vs-dlssg\bin\vanr.dll")
out = core.vanr.FrameGen(clip, multi=2, proxy_dir=r"E:\...\bin\anr")
```
