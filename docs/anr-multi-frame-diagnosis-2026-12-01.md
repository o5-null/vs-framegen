# ANR 多倍率插帧诊断报告（2026-12-01 ～ 12-02）

## 背景

GitHub issue `o5-null/vs-framegen#5`「ANR 插帧完善（质量对齐 + multi 上限 + 切镜）」OPEN/P1。
用户指令（本会话）：「现在进行质量对齐和高倍率支持加上 vsfg 公用切镜」。
用户经 UI 选定：路径 D（修 motion + 喂光流）、scope 只改 vs-dlssg，k7/k7-wiki 本轮不动。

## 结论摘要（2026-12-02 凌晨更新）

- **2× 正确**：几何判据 t=0.5000±0.0000。
- **3–6× 曾被判定系统性错位**：包内部日志的 t 完全正确，但几何实测相位错位（半对偏移 + 槽位交叉，t>1）。
- **已证伪的假设**：motion 缺失/scale 错误、B20 权重回归、卷积路径（d3d12-packed/dp4a/coopmat）、换回 B15 包。四者都不是根因。
- **真正根因**：host 侧每个 multi-slot 各做一次独立的 evaluate + submit + wait + readback（复用同一个输出纹理），破坏了包"一个 real frame 在一次 submit 内连续 count 次 evaluate"的内部状态机。2× 恰好只有一次 evaluate，绕开了这个问题。
- **修复（2026-12-02）**：按 ANR 官方 replay host 的调用形状重构——同 command list 内连续 count 次 evaluate、每 index 独立输出 UAV、一次 submit/readback、跨 slot 缓存结果。重编后实测 **2–6× 时间正确**：所有 t 落在 [0,1]，4× 完美，3×/5×/6× 的 ±0.04 偏差符合重心法已知量化偏差（有数值模拟佐证）。详见第七节。
- **高倍率已交付**：engineMaxMulti=6，B20 包（provider MultiFrameCountMax=5）支持到 6×；RGB 路径走批量，YUV 路径保留原单帧 evaluate。

## 一、本轮代码改动（仅 vs-dlssg + test）

已提交（`3f3e843` / `c6ad69d`，早期会话）：

1. `vs-dlssg/src/fg_io.cpp` `fgBuildEvalOptions`：`o.mvecScale[0/1]` 从 `1/w,1/h` 改为 `1.0f,1.0f`（ANR 期望像素单位 motion，包内部归一）。
2. `vs-dlssg/src/fg_types.h:58`：Anr `engineMaxMulti` 从 `return 2` 改为 `return 6`。
3. `vs-dlssg/src/profiles.h:70`：VANR profile 加 `#define FG_SESSION_RESET_ON_HOLD 1`。
4. `vs-dlssg/src/fg_filter.cpp`：`resetHistoryOnHold()` 在 tail(:445)/sceneCut(:481)/duplicate(:502) 三个 hold 分支调用 → **vsfg 公用切镜缺口已补**。
5. `vs-dlssg/src/fg_create.cpp:311`：注释更新；`camera:int:opt` 在 `fg_create.cpp:439-443` 补上 `mapGetInt` 解析（`c6ad69d`）。

本会话批量对齐改动（未提交）：

6. `vs-dlssg/src/d3d12_ctx.h/.cpp`：新增 `ensureMultiOutput(count)`（count 个独立 output UAV + 分段 readback，stride 按 512 对齐）、`multiOutputTexture(i)`、`recordMultiPreEvaluate(count,copyMotion)`、`recordMultiPostEvaluate(count)`、`mapMultiReadback/unmapMultiReadback`。
7. `vs-dlssg/src/fg_io.cpp/.h`：抽出 `unpackRgbReadback()`；新增 `fgReadbackColorSlot()`（从分段 readback 的第 slot 段解码）、`fgReadbackColorFromRaw()`（从已 map 的 host 内存解码）。
8. `vs-dlssg/src/anr_session.cpp`：Impl 加 `BatchCache` 与 `runPassBatch()`；`generate()` 在 `multiFrameCount>1 && !yuv420` 时走批量路径（新 pair 一次 begin→count 次 evaluate(index=1..count，独立输出)→一次 endAndWait→缓存分段 readback），后续 slot 从缓存取，不再 evaluate。2× 与 YUV 保留原路径。
9. 新建 `test/anr_multi_geometry.py`：VapourSynth 生成 960×540/41 帧/高斯竖条每帧移 8px + 精确 motion clip，重心法反推每个中间槽的 t，输出 `测试数据/results/anr_multi_geometry.json`。

诊断期临时改动（ANR_DIAG_PQ10 环境变量开关、B15 包替换）**均已撤销**：代码复原、B20 包复原、6 个 DLL 重编成功、基线报告复原。

## 二、判据工具要点（test/anr_multi_geometry.py）

- `std.Expr` 的 `x` 是像素值不是坐标，且无帧号变量（`N/n/X/W/H` 全失败）→ 改用 `core.imwri.Read(path_pattern)` 加载 PNG 序列。
- `imwri.Read` 不接受 `lastnum`，自动检测序列；`resize.Point` 不接受 `fpsnum/fpsden`，用 `std.AssumeFPS`。
- 竖条用高斯剖面 sigma=BAR_W/5=8（硬边条 warp 后 ringing 使重心失真）。
- motion clip：RGBS float32，plane0=--motion（默认 -8，current→previous），plane1/2=0。
- **关键**：ANR 跨输出帧保持 rolling history，必须按 n=0..nout-1 顺序请求所有帧（含 slot0 源帧），只取 slot1 会让 history 错乱、t 从 0.5 掉到 0.4。
- 排除 primed 头两对（`pushedFrames>2`）与尾部 hold（k 从 2 到 FRAMES-3）。
- 环境中 `libimwri.dll` 从 `.venv/.../vapoursynth/plugins/vsrepo/` 拷到系统 Python 插件目录，否则系统 python 跑不了 `core.imwri`。

## 三、实测数据

### 修复后（批量对齐，B20 包，2026-12-02）
motion=-8，每槽 std=0.0000，n=37：

| 倍率 | 实测每槽 t | 期望 t | 判定 |
|---|---|---|---|
| 2× | 0.5000 | 0.5000 | ✓ |
| 3× | 0.3125 / 0.6875 | 0.3333 / 0.6667 | ✓（量化偏差） |
| 4× | 0.2500 / 0.5000 / 0.7500 | 0.25 / 0.5 / 0.75 | ✓ 完美 |
| 5× | 0.1875 / 0.3750 / 0.6250 / 0.8125 | 0.2 / 0.4 / 0.6 / 0.8 | ✓（量化偏差） |
| 6× | 0.1250 / 0.3125 / 0.5000 / 0.6875 / 0.8750 | 0.1667 / 0.3333 / 0.5 / 0.6667 / 0.8333 | ✓（量化偏差） |

所有 t 落在 [0,1]，不再有槽位交叉。实测值是 1/16 量化（0.0625 倍数），误差关于 0.5 奇对称、最大 ±0.0417。

#### 真值对照（test/anr_centroid_truth.py，2026-12-02）

为坐实残留偏差来自测量工具而非 ANR 生成：复现同样条带生成与重心法，对**已知 t 的理想线性混合帧**反推 t，与 ANR 实测并排。

| 倍率/槽 | 理想 t | 真值帧经重心法 | 偏差 | ANR 实测 |
|---|---|---|---|---|
| 2× s1 | 0.5000 | 0.5000 | +0.0000 | 0.5000 |
| 3× s1/s2 | 0.3333/0.6667 | 0.3125/0.6875 | -0.0208/+0.0208 | 0.3125/0.6875 |
| 4× s1/s2/s3 | 0.25/0.5/0.75 | 0.25/0.5/0.75 | 0 | 0.25/0.5/0.75 |
| 5× s1..s4 | 0.2/0.4/0.6/0.8 | 0.1250/0.3750/0.6250/0.8750 | -0.075/-0.025/+0.025/+0.075 | 0.1875/0.3750/0.6250/0.8125 |
| 6× s1..s5 | 0.1667..0.8333 | 0.125/0.3125/0.5/0.6875/0.875 | -0.0417..+0.0417 | 0.125/0.3125/0.5/0.6875/0.875 |

3×/4×/6× 的 ANR 实测与真值帧经重心法的值**逐位一致**；5× s1/s4 有 0.0625 差异但仍在量化范围内、ANR 更接近理论值。**结论：偏差来自重心法的阈值截断 + 像素索引取整（理想帧本身也测出 0.3125/0.6875），非 ANR 生成错误；包的输出时间正确。**

### B20 包修复前（V.B20，sha 138abe36…，nr_fg.ini max_generated=5）
motion=-8，每槽 std=0.0000，n=37：

| 倍率 | 实测每槽 t | 期望 t | 判定 |
|---|---|---|---|
| 2× | 0.5000 | 0.5000 | ✓ |
| 3× | 0.6875 / 1.3125 | 0.3333 / 0.6667 | ✗ |
| 4× | 0.7500 / 1.2500 / 1.5000 | 0.25 / 0.5 / 0.75 | ✗ |
| 5× | 0.8125 / 1.1875 / 1.3750 / 1.6250 | 0.2 / 0.4 / 0.6 / 0.8 | ✗ |
| 6× | 0.8750 / 1.1250 / 1.3125 / 1.5000 / 1.6875 | 0.1667 / 0.3333 / 0.5 / 0.6667 / 0.8333 | ✗ |

motion 扫描 -8..8 对 t 无影响。基线报告 `测试数据/results/anr_multi_geometry_b20.json`。

### B15 包 + PQ10 诊断开关（V.B15，sha ae7424b8…）
2× 0.5000✓；3× 0.6250/1.3750；4× 0.7500/1.2500/1.5000；5× 0.8108/1.2483/1.3750/1.6250；6× 0.8750/1.1250/1.3750/1.5000/1.6250。
**与 B20 几乎一致 → 换包无效。** 报告 `测试数据/results/anr_multi_geometry_b15_pq10.json`。

### 包内部日志（B20，3X，`nr_fg-20261201-225203.log`）
- `:11` GPU path table: ampere, coopmat offered, order d3d12-packed, coopmat, packed, portable
- `:47` d3d12-packed: no program installed → `:48` 加载 fg-lite-any-coopmat-scrgb16（实际跑 Vulkan coopmat）
- `:71` multi-frame 1 of 2, motion scale 1 1, camera motion included 1
- `:76` multi-frame count 2 (3X) from evaluate 1
- `:77` evaluate 1: index 1 of 2 (t 0.3333), frame ID 0
- `:99` index 2 of 2 (t 0.6667)
- **包算出的 t 完全正确，错位发生在包外的几何结果。**

## 四、已证伪的假设

1. **motion 缺失/scale 错误（路径 D）**：改 mvecScale=1、喂精确 motion clip 后 t 表几乎不变；motion 扫描对 t 无影响。证伪。
2. **B20 权重回归**：B15（Veyra 文档称 2–6× 全过）重测仍错位，且与 B20 数值接近。证伪。
3. **卷积路径**：d3d12-packed → d3d12-dp4a，3X t 不变；日志显示实际已 fallback 到 Vulkan coopmat。证伪。
4. **重心法测量缺陷（对大错位）**：数值模拟（sigma=8、step=8、线性混合）误差 ≤0.04，无法解释 0.35 量级的错位。排除——但修复后残留的 ±0.04 偏差正落在这个误差范围内（见第三节）。
5. **Veyra 传参差异**：`DlssFgBackend.h` 确认 `MultiFrameCount=multiplier-1`、`MultiFrameIndex=1..count`、`EvalDesc.mvecScaleX/Y`、frameId 单调递增，与我们的实现一致。差异不在传参值。

## 五、根因分析

**最终根因（2026-12-02 确认）**：host 每个 multi-slot 各做一次独立的 evaluate + submit + wait + readback，且复用同一个 `outputTexture()`（`anr_session.cpp:847`）。包把"一个 real frame 的一次 MultiFrameCount 调用"当作一个连续的整体——count 个 index 应在同一个 command list 里连续 evaluate。我们分次 submit 让包在 slot1 之后推进了内部帧状态，导致 slot2 返回下一对的相位（3× slot2 t=1.3125>1 即铁证）。2× 只有一次 evaluate，天然绕开。

修复前的 host 侧代码（`anr_session.cpp:954-1094` generate + `fg_filter.cpp:347-539` getFrame）关键行为：
- `multiFrameIndex` 钳在 `[1,count]`（:980-985）。
- `samePair = pairSeeded && pairIndex==seededPairIndex`（:996）：3× 时同一 source pair 的第二个 slot 命中 samePair=true。
- 只有 `!samePair` 才上传 cur 并 `frameId++/pushedFrames++`（:1034-1049），同对 slot 共用 `pushFrameId`。
- 注释（:1044-1046）记录：早先尝试 per-slot bump FrameID，结果 4× 历史跑到片尾、每个 slot 返回上一对中点——已回退。**这次修复不改 FrameID**（ FrameID 同 pair 共用是对的），改的是 evaluate/submit 的形状。
- feed-ahead（fg_filter.cpp:47-56，仅 VANR）：host 喂 `prev=srcA+1, cur=srcA+2`，包返回 `(srcA,srcA+1)` 的插值——2× 正确的机制。批量路径保留这一机制。

## 六、官方开源 host 对照（apex-compute/ANR，2026-12-01 晚新增）

用户线索：「看下 optiscale 版本是怎么接管 dlss 的，游戏内多倍工作正常」+「看 ANR 仓库」。查到 ANR 是 bazel 开源项目，自带完整离线 replay host，**用同一个 DLL 跑 2–8× 全部正确**——这是比黑盒猜相位可靠得多的对照，也是本次修复的直接依据。

关键源码（`record/replay/`，经 jsdelivr CDN `https://cdn.jsdelivr.net/gh/apex-compute/ANR@main/...` 获取；GitHub raw/API 直连多次 fetch failed）：

- `generator.h`：`FgSetup.multiplier` = generated frames per real frame plus 1；`FgFrame.count = multiplier-1`，`calls` 是"DLSS-G one per generated frame, index 1 to count"；`FgOutputs` 有 `count` 个独立 generated UAV + 1 个 real。
- `ngx_generator.cpp` 文件头逐字：「one feature, and per real frame one EvaluateFeature per generated frame with that call's recorded parameters」。
- `Evaluate()` 循环：`for (uint32_t i = 1; i <= frame.count; i++) { const Call& c = ...frame.calls[i-1]...; p->Set(MultiFrameCount, frame.count); p->Set(MultiFrameIndex, i); SetMatrices(c, (i-1)*stride); p->Set(OutputInterpolated, outputs.generated[i-1]); ... evaluate_(...); }`
- `HostNames()` = Width/Height/BackbufferFormat/MultiFrameCountMax/MultiFrameCount/MultiFrameIndex/Reset，「Set by this host for every call, never from the recording」；其余参数（BackbufferFrameID、jitter、camera matrices、mvecScale）每个 index 取各自的 recorded call。
- `nr_replay.cpp`：`const double t = index ? (double)index / multiplier : 0.0;`（index 1..count，multiplier=count+1 → t=1/(count+1)..count/(count+1)，与包日志一致）；一个 real 帧的所有纹理一次上传、`generator->Evaluate()` 一次生成全部 count 个再 readback；depth/motion 全程 COPY_DEST，backbuffer COPY_DEST↔NON_PIXEL_SHADER_RESOURCE。
- `HudlessCheck` 逐字：「ANR FG generates from the HUD-less color, so its frames would land one real interval late」——官方专门检测 hudless 是否比自己晚一帧并补偿。

**修复前与我们 host 的三处结构性差异**：①输出 UAV 复用（我们所有 slot 写同一 `outputTexture()`）；②per-index 参数（我们同一 pair 共用一份 opt + 固定 pushFrameId）；③hudless 与 backbuffer 共用纹理、无相位补偿。

**本次修复落实了 ①**（count 个独立 output UAV + 一次 submit 内连续 evaluate）。**②③ 未落实**：官方每个 index 用不同 recorded call 参数，我们的场景没有逐帧录制的 jitter/camera 差异可复刻，且 FrameID 同 pair 共用已被验证是必要的（见第五节注释）；hudless 补偿因我们 host 的 backbuffer 与 hudless 本就是同一帧、无晚一帧问题，暂不需要。实测 2–6× 时间已正确，说明 ① 是关键。

OptiScaler 侧（explorer 结论）：`DLSSG_Dx12` 从不调用 NGX `EvaluateFeature`，只 tag 深度/MV 资源 + 调 `DLSSGSetOptions(numFramesToGenerate)`；真正的多帧相位逻辑在游戏的 Streamline/NGX 内部——这解释了为什么"游戏内多倍正常"而离线 host 错位，也说明对齐方向应参考 ANR 官方 replay host 而非 OptiScaler。

## 七、批量对齐实施（2026-12-02）

按官方 `ngx_generator.cpp` 的调用形状重构，核心是"一次 submit 喂完一个 real frame 的全部 count 个 generated frame"：

1. **Gpu 侧**（`d3d12_ctx`）：`ensureMultiOutput(count)` 懒创建 count 个独立 output UAV 与一个分段 readback buffer（stride = (colorUploadBytes+511)&~511）。`recordMultiPreEvaluate` 一次上传 depth/motion 并把所有 output + real 转 UAV；`recordMultiPostEvaluate` 把每个 output CopyTextureRegion 到 readback 的第 i 段；`mapMultiReadback` 一次 Map 整段。
2. **解码侧**（`fg_io`）：从 `fgReadbackColor` 的非 YUV 分支抽出 `unpackRgbReadback`，`fgReadbackColorSlot` 按 slot 从分段 buffer 解码。
3. **会话侧**（`anr_session`）：Impl 加 `BatchCache{pairIndex,streamId,count,stride,bytes,timings}` 与 `runPassBatch()`。新 pair（`newFrame`）时：一次 begin → 循环 index=1..count（每 index 设 MultiFrameIndex=i、`pOutputInterpFrame=multiOutputTexture(i-1)`、evaluate）→ `recordMultiPostEvaluate` → 一次 endAndWait → 把分段 readback 拷入 `batch.bytes`。后续 slot 命中缓存则直接用 `fgReadbackColorFromRaw` 解码，不再 evaluate。2×（count=1）与 YUV 走原单帧路径。

**编译**：`cmd /c build.bat`（PowerShell 直接 build.bat 报"术语不可识别"），6 个 DLL 全部成功，无 error。

**实测结果**：见第三节"修复后"表——2–6× 全部时间正确。剩余 ±0.04 偏差是重心法的 1/16 量化（数值模拟对 t=1/3 测出 0.3125、2/3 测出 0.6875，与本次 3× 实测逐位一致），属测量工具偏差，不是生成错误。如需坐实可做"理想线性混合真值"对照（用测试脚本生成已知 t 的混合帧，走同一重心法，看是否得到相同偏差）。

**风险提示**：`bin/anr/size_table.json` 中 Ampere（本机 RTX 3080）c coopmat [2,6] 的 source 是 `prediction`（未实测），而 blackwell/ada/ampere-datacenter 是 `measured`。Veyra 的 2–6× 全过用 RTX 5070（Blackwell）。本次在 Ampere 上实测 2–6× 时间轴全部正确，属本机实证补充。

## 八、下一步方向

1. ~~真值对照验证~~ **已完成**：见第三节末尾，坐实残留偏差来自重心法测量工具，非生成错误。
2. **本地 commit**：本会话批量对齐改动（anr_session/d3d12_ctx/fg_io + 测试脚本 + 本报告）待提交；此前 mvecScale/FG_SESSION_RESET_ON_HOLD/camera 修复已在 `3f3e843`/`c6ad69d`。按用户要求只做本地 commit、不 push。
3. **k7 / k7-wiki 更新**：用户明确本轮不动（本轮 UI 也未选该项）；ANR 尚未进入 k7sfunc 注册表。高倍率现已可用，是否纳入待用户决定。
4. **质量对齐 VMAF/PSNR 对比**：仍未做（ENGINES 不含 anr），可选后续。

## 九、未纳入本轮

- k7（`k7sfunc/src/k7sfunc/mod_framegen.py` 的 `FRAMEGEN_ENGINES`）与 k7-wiki（`k7sfunc-wiki/4_FrameGen.md`）**未更新**——用户明确本轮不动。
- 质量对齐的 VMAF/PSNR 对比（`bench/src/common.py:82` 的 ENGINES 不含 anr、`metrics.py:72,109` 硬编码 `C.ENGINES`）未做。
- per-index jitter/camera 参数复刻、hudless 晚一帧补偿：官方有，但我们场景无对应录制数据/相位问题，实测正确，暂不做。
