# vsfg 0.4.0 4K 性能测试记录（2026-12-14）

## 结论

用户反馈「vsfg 0.4.0 之后 4K 原本能 5 倍，现在 2 倍都卡」。实测结论分两条：

1. **单生成帧的串行成本没有回退**：同一 `multi` 下，0.3.0 与 0.4.0 在 1080p、4K 的单生成帧 ms
   差异都在 ±4% 以内（4K m2 三轮中位：vdlssg 49.5→47.7、vvfg 43.9→45.3、
   vxessfg 53.6→54.7）。但**端到端 mpv 极限吞吐**里 0.4.0 的 4K 2× 反而慢 15–30%
   （见「mpv 端到端」节）：串行脚本测不到每对固定开销，端到端把它放大了。
2. **确实存在退化，但退化的是倍率上限**：0.4.0 发布包把
   `vs-plugins/dlss45/dlssg_sm86.ini` 的 `MaxGeneratedFrames` 从 **5 改成 3**，
   运行时报 `multiFrameCount 4 exceeds DLSSG.MultiFrameCountMax 3`，
   于是 multi=5 / 6 直接报错，实际可用上限从 **6× 掉到 4×**。
   0.3.0 的同文件为 `MaxGeneratedFrames=5`（注释自己写明 5 = 6X）。

「2 倍都卡」在端到端 mpv 实测里被复现（见下节）：4K 30 fps 源、2× 目标 60 fps，
0.3.0 引擎能出 63–67 fps，0.4.0 只有 50–56 fps，低于 60 fps 就必然出现不均匀丢帧；
而 0.3.0 的 4×/5×/6× 虽然绝对出帧（73–80 fps）也低于目标，但远高于 60，
按显示刷新均匀丢帧，观感仍然顺。0.4.0 砍掉高倍率档又把用户推回 2×，
恰好落在 60 fps 门槛下方，体感就是「以前 5 倍顺、现在 2 倍卡」。

## 版本与二进制

| 标签 | 来源 | 说明 |
|---|---|---|
| 0.3.0 | `repos/dist/vs-framegen-0.3.0.zip`（12/03） | 发布于 GPU 驻留路径之前；FrameGen 无 `resident`/`cadence_threshold` 参数 |
| 0.4.0 | `vs-fg/dist/vs-framegen-0.4.0.zip`（12/13） | 本次问题版本 |
| dev-1214 | `vs-fg/bin`（12/14 01:28 构建） | 含未提交改动的本地构建；与 0.4.0 三个 dll 哈希均不同 |

注意：`vs-fg/bin` 当前**不是** 0.4.0 发布二进制（`vvfg/vdlssg/vxessfg` 哈希与 zip 全不同），
所以 A/B 必须用 zip 解出的 dll。

两版 `dlss45/dlssg_sm86/runtime/nvngx_dlssg.dll` 哈希相同（`CADEE1AA6DB3`），
差异只在 `sm86_backend.dll`、`fg_kernels.dll`、`version.dll` 与 INI，
说明上限 3 是**新 backend 读 INI 配置**的结果，不是运行时能力本身。

## 测试方法

脚本：`work/vk-interop/test/perf_ab.py`（新增）

- 真实素材解码一次到 raw yuv420p，再经 `ModifyFrame` 写入 VS 帧（VS 构建无源滤镜）；
- 每进程只测一个引擎（引擎会话是进程级单例，后缓冲区格式在建会话时固定）；
- 预热两对（frame 0 直通 + 前两对全部生成帧）：vvfg 的 NVVFX 模型懒加载会在
  **第二次插值**才付一次 ~2 s，不预热会污染均值；
- 只统计生成帧（`n % multi != 0`），直通帧单列；
- `os._exit(0)` 直接退出，规避引擎析构期的假失败退出码；
- CPU 路径（`resident` 不传/mode=cpu），与「官方 mpv + VS CPU」一致。

素材：
- 1080p：`测试数据/media/codec/1080p_h264_yuv420p_8bit_sdr_6s_mtx_h264_1080p.mkv`（1920×816）
- 4K：`测试数据/media/codec/2160p_vp9_yuv420p_8bit_sdr_189s_mtx_vp9_2160p.mkv`（3840×2160）
- 4K 取 `--start 10` 起 16~32 源帧

复现命令（PowerShell）：

```powershell
$env:VAPOURSYNTH_EXTRA_PLUGIN_PATH=''
$py='C:\msys64\clang64\bin\python.exe'
$script='E:\code\dlssg-vfi\work\vk-interop\test\perf_ab.py'
$clip='E:/code/dlssg-vfi/测试数据/media/codec/2160p_vp9_yuv420p_8bit_sdr_189s_mtx_vp9_2160p.mkv'
& $py $script vdlssg cpu 16 'E:\code\dlssg-vfi\.scratch\perf\v040\vs-plugins' `
  --w 3840 --h 2160 --clip $clip --start 10 --multi 5 --tag 0.4.0
# -> [vdlssg] error: multiFrameCount 4 exceeds DLSSG.MultiFrameCountMax 3
```

## 4K 数据（3840×2160，生成帧 ms，越小越好）

| 引擎 | multi | 0.3.0 | 0.4.0 | 说明 |
|---|---|---|---|---|
| vdlssg | 2 | 49.5（3 轮中位） | 47.7（3 轮中位） | 打平，0.4.0 略快 |
| vdlssg | 4 | 17.7 | 18.9 | 打平 |
| vdlssg | 5 | **17.9** | **报错（Max 3）** | 0.3.0 可用；0.4.0 被拒 |
| vdlssg | 6 | **17.0** | **报错（Max 3）** | 同上 |
| vvfg | 2 | 43.9 | 45.3 | 打平 |
| vvfg | 5 | 17.6 | 16.1 | VFG 不受该 INI 影响 |
| vxessfg | 2 | 53.6 | 54.7 | 打平 |
| vxessfg | 4 | 26.8 | 28.4 | XeSS 上限本来就是 4× |

换算到输出帧（每对 multi 帧，含 1 张直通）：

- vdlssg 4K m2：一对 ≈ 44–48 ms → 每输出帧 22–24 ms → **约 42–45 fps**，够不到 48 fps；
- vdlssg 4K m4：一对 ≈ 3×17.7+0.1 ≈ 53 ms → 每输出帧 13.3 ms → 约 75 fps；
- vdlssg 4K m5/m6：每输出帧 ≈ 14–15 ms → 约 68–71 fps。

## 1080p 参考（1920×816，生成帧 ms）

| 引擎 | 0.3.0 | 0.4.0 | dev-1214 |
|---|---|---|---|
| vdlssg | 14.3–14.6 | 14.7–15.1 | 14.6–16.2 |
| vvfg | 17.0–18.0 | 16.9–17.8 | 17.8–18.1 |
| vxessfg | 13.5–13.6 | 14.2–15.3 | 16.0–16.3 |

1080p 下三者都在预算内，版本差异在噪声范围；`cadence_threshold=0.005`
（k7 模板真实传参）实测无可测成本（43.0 vs 48.0 ms 属于 4K 帧内容抖动）。

## 其他默认值变化（未测出性能影响）

两版 `dlssg_sm86.ini` 生效行对比：

```
MaxGeneratedFrames  5 -> 3
Level               2 -> 1      (0=stock, 1=bit-exact accel, 2=tier1+lossy, 3=max lossy speed)
0.4.0 新增 Mode=Quality / Mode=Off 三处
```

`Level` 从 2 降到 1（注释称 tier C 可省 32–54% 单帧 GPU 时间），
但本机 4K 实测两版同 multi 持平，未见该档位带来的差异。

## 修复选项

1. **恢复 INI 默认（发布侧，最快）**：`dlssg_sm86.ini` 的 `MaxGeneratedFrames` 改回 5。
   实测仅改这一行，0.4.0 二进制在 4K m5/m6 即恢复出帧（18.2 ms）。
   风险：新 backend 下 5 张生成帧的**图像正确性与长时间稳定性**未验证，
   且须复核 4K 6× 的显存占用（k7 模板注释称 4K 6× 显存放不下）。
2. **插件按运行时能力收敛（工程侧）**：`create` 时读取 NGX 的 `MultiFrameCountMax`，
   把请求的 multi 收敛到 `Max+1` 并打一次性 warning，而不是直接抛错。
   现状 `engineMaxMulti(Dlss)=6` 与运行时 3 不一致，是所有硬报错的来源；
   k7 `mod_framegen.py:29` 仍登记 `[1..6]`，面板会给出 5/6。
3. **面板压到 4**：能消错但主动放弃 5×/6×，不建议作为首选。
4. **端到端性能回退（新增，0.4.0 专属）**：4K 2× 实测比 0.3.0 慢 15–30%，
   恰好把 60 fps 目标打穿；在新 backend 修好前，4K 2× 建议留 0.3.0 引擎，
   或把 `[DLSSG] Mode` 设 `Performance`（本机 4K m2 约 +6%）。
   这属于引擎回退，不是配置开关能完全补平的。

## mpv 端到端极限吞吐（同日追加）

**目的**：不用脚本内计时，直接在官方 mpv（包自带 gpu-next/Vulkan）里把 VS CPU 路径跑到极限，
看 0.4.0 是否真的更慢。

**做法**：
- 整包复制到 `.scratch/perf/pkg030`、`pkg040`（不写 `vk-interop/dev/mpv-playkit-resident`），
  只把 `vs-plugins` 里的 `vdlssg.dll`/`vvfg.dll`/`vxessfg.dll` 与 `dlss45`/`vfg`/`xessfg`
  换成各版本 zip 的内容；
- 关掉会改写 `user-data` 的两个脚本（`k7f_multi.lua`、`k7f_vpypar.lua`）——`k7f_multi`
  会把面板倍数写进任意 vapoursynth 滤镜的 `user-data`，覆盖脚本字面量，A/B 会被污染；
- mpv 的 vf 解析器拒绝 `:user-data=multi=N`（值里带 `=`），因此每个场景在
  `portable_config/vs` 生成 `_perf_<engine>_m<N>.vpy`（只改 `Multi` 字面量）；
- 命令形态：
  `mpv --no-audio --untimed --frames=N --vo=gpu-next --geometry=4000:3000 --no-border --focus-on=never --vf=vapoursynth=~~/vs/_perf_x.vpy`；
- 口径：日志 `initialized.` → `finished playback` 的用时 ÷ 输出帧数；进程析构会挂住
  （VS 滤镜 uninit），由外部看门狗在读到 `finished playback` 后 kill；
- 每次 480–720 输出帧；脚本 `run-mpv.ps1` / `matrix.ps1`（在 `.scratch/perf/`）。

**素材**：4K 用 `2160p_vp9_..._2160p.mkv`，实际画面 3840×1632（2.35:1 已裁黑边）、30 fps；
1080p 用 1920×816、30 fps。4K 高度 1632 比全高 2160 轻约 30%，全高素材会更吃力。

**4K 结果**（ms/输出帧，越小越好；同批次交错复测）：

| 配置 | 0.3.0 | 0.4.0 | 备注 |
|---|---|---|---|
| dlssg m2 | 15.7 / 15.5 / 14.9 | 19.7 / 17.9 / 20.1 | 0.4.0 慢 15–30% |
| dlssg m4 | 13.8（冷却期）/ 20.5 / 20.7 | 15.2（冷却期）/ 20.9 / 22.8 | 热稳态后打平至慢 8% |
| dlssg m5 | 13.6 | 14.2（INI=5） | 0.4.0 原包直接报错 |
| dlssg m6 | 12.6 | 13.6（INI=5） | 同上 |
| vfg m2 | 25.7 / 30.1 / 29.5 | 34.4 / 35.1 / 32.0 | 0.4.0 慢 8–17% |
| vfg m5 | 23.4 | 23.6 | 打平 |
| vfg m8 | — | 22.1 | 0.4.0 可用 |
| xess m4 | 27.8 | 26.3 | 0.4.0 略快（噪声内） |

参考上限：同命令去掉滤镜（纯解码+VO）4K 为 6.1 ms/输出帧（163.9 fps），
滤镜占绝对成本，上表差异不是 VO 噪声。

**1080p 结果**（ms/输出帧）：

| 配置 | 0.3.0 | 0.4.0 |
|---|---|---|
| dlssg m2 | 5.14（194 fps） | 5.42（185 fps） |
| dlssg m6 | 8.29（121 fps） | 9.82（102 fps，INI 临时改 5） |

0.4.0 未改 INI 时 1080p m6 是 `failed, no action taken` → `Disabling filter vapoursynth`
（滤镜被整个禁用），这是 INI 上限的端到端直接证据，不是「变慢」。

**帧预算**（30 fps 源）：2×→60 fps（16.7 ms）；4×→120 fps（8.3 ms）；6×→180 fps（5.6 ms）。
4K 上只有 2× 接近实时：0.3.0 尚余 6–11%，0.4.0 已越界（19.7 ms > 16.7 ms），
表现为不均匀丢帧；4× 以上两版都远低于目标，靠显示端均匀丢帧维持观感。

**归因（已更正）**：早期把差值归给新 `sm86_backend.dll` / `fg_kernels.dll` 的「每对固定开销」；
干净环境分层后否定：换掉 `vdlssg.dll` 而保留引擎，差值跟着 dll 走；
把 `Dup` 关掉差值消失、只关 `Scene` 差值仍在 → 定位到 0.4.0 插件的重复帧检测路径（见下节）。
配置侧另外试过：`Level=2` 没变快（4K m2 45.3 fps），`[DLSSG] Mode=Performance` 略好
（54.0 fps vs 默认 50.8），都不足以补平 2× 的差距。

**注意热漂移**：同版本 4K m4 从 13.8 ms/帧（测试初期）跌到 20.5 ms/帧（多轮之后），
说明本机连续 4K 负载会降频；跨时段只能看交错复测的相对差，不要比绝对值。

**未采用的测量**：真实节奏（非 `--untimed`）在屏外窗口上拿不到 vblank，
mpv 会把播放拖到约 5 fps，`vo-frame-drop-count` 也不可用，已放弃该方法；
以「极限吞吐 + 帧预算」判断卡顿更可靠。

**环境干扰（历史，已解除）**：上表采集时后台长期有
`SilverPalaceClient-Win64-Shipping` 游戏 + 壁纸引擎，GPU 利用率 62–89%，绝对值不可当基线；
关闭后 GPU 利用率 1%，按下面定位节复测。表内数字保留作趋势参考。

## 定位：0.4.0 插件的重复帧检测（干净 GPU，2026-12-14 13:48–13:53）

**方法**：关闭游戏与壁纸引擎（GPU util 1–14%）后跑 `.scratch/perf/localize.ps1`。
全部同一素材、同一 mpv 参数（4K 3840×1632、240 输出帧、并发帧数默认），
030/040 紧邻交替，用「每对比值」抵消残留漂移。四层：A 基础复现、B 关检测、
C 交叉换 `vdlssg.dll`（引擎目录不动）、D 并发帧数 1 vs auto。

**A 基础复现**（ms/输出帧）：

| 轮次 | 0.3.0 | 0.4.0 | 040/030 |
|---|---|---|---|
| 1 | 14.55（68.7 fps） | 16.72（59.8） | 1.15 |
| 2 | 13.97（71.6） | 16.60（60.2） | 1.19 |
| 3 | 15.11（66.2） | 17.58（56.9） | 1.16 |

中位 1.189。0.4.0 恰在 60 fps 门槛上下，与「2 倍卡」的体感一致。

**B 关检测**（`Scene=0` 且 `Dup=0`）：030 12.58 / 12.43，040 12.40 / 12.57 → 比值 **0.99 / 1.01**。
**差值完全消失**：引擎、插帧、上传下载都快不慢。

**C 交叉换插件 dll**（引擎不变）：
- 0.4.0 引擎 + 0.3.0 dll：14.80 vs 16.31（1.10）、14.23 vs 17.55（1.23）→ 换回 0.3.0 dll 就快。
- 0.3.0 引擎 + 0.4.0 dll：17.27 vs 14.25（0.82）、17.50 vs 14.84（0.85）→ 换入 0.4.0 dll 就慢。
→ **慢的是 `vdlssg.dll`，不是 `dlss45` 引擎目录**。

**D 并发帧数**：`concurrent-frames=1` 对 auto 的比值，040 为 0.86 / 0.87，030 为 0.84 / 0.86
（都变慢约 15%，即多路并发对两版同样有效）→ 不是 0.4.0 把请求串行化。

**再分 Scene / Dup**（各 3 轮，ms 中位）：

| 配置 | 0.3.0 | 0.4.0 | 040/030 |
|---|---|---|---|
| 基础（Scene+Dup 开） | 14.63 | 16.65 | 1.14 |
| `Dup=0`（只留 Scene） | 14.58 | 15.12 | 1.04 |
| `Scene=0`（只留 Dup） | 12.48 | 15.71 | 1.26 |
| 全关 | 12.36 | 13.50 | 1.09 |

差值只在 **Dup 开** 时出现、`Dup=0` 时消失 → 落在**重复帧检测**上（切镜检测没有回退）。
粗估每源帧检测成本：0.3.0 ≈ 2.3 ms、0.4.0 ≈ 3.2–4.2 ms（m2 时 /输出帧）。

**源码对照**：`vs-fg/src/fg_scene.cpp` 与 `v0.3.0:vs-dlssg/src/fg_scene.cpp`
**逐行一致**（157 行、零差异，`sample_step=4` 的 32px 块最大差判据未改）。
调用点也同为 `fg::measureScene(vsapi, a, b, width, height, format)`
（HEAD `vs-fg/src/fg_pair.cpp:169-175`；0.3.0 `vs-dlssg/src/fg_filter.cpp:218-223`，
阈值判断在 `fg_pair.cpp:161/166/190-191`）。
→ 算法没变，变的是**这对帧交给检测时的像素位置/调用时序**（0.4.0 新 bridge 下
源帧可能已被搬到 GPU 侧，检测需要额外一次回读或等同步；0.3.0 直接在 CPU 帧上扫）。
下一步应从 `vdlssg.dll` 侧确认 0.4.0 调用 `measureScene` 前对 `a`/`b` 的取帧路径
（bridge 的 CPU/GPU 归属），再决定是缓存 CPU 视图还是把扫描搬到 GPU 并行。

## 未覆盖

- 端到端 mpv 已完成（上节）；真实节奏的丢帧计数在屏外窗口不可测（见上节说明）。
- 0.4.0 + `MaxGeneratedFrames=5` 的画面质量与长播稳定性未验证。
- 未测 HDR/PQ 4K（本次用 SDR 8bit 4K），HDR 的色彩转换会再增成本。
- 4K 素材实际为 3840×1632，未测全高 2160 与 24 fps 素材。
