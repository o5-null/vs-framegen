# vs-fg 新引擎 FlyHigh / LSFG 测试 + ANR 光流组件检查（2026-12-28）

状态：测试完成；ANR 部分发现的缺陷已由后续提交修复（NVOF 播种/全局光流/上采样溢出 `8a8bf15`，原生 CUDA 光流 `4aebc0b`，`anr_flow` 参数默认 NVOF `b7a26ef`）。

## 1. 测试环境

| 项 | 值 |
| --- | --- |
| 仓库 | `E:\code\dlssg-vfi`，`main` @ `ab36f1f` |
| 宿主 | `.venv\Scripts\python.exe` / `vspipe.exe`，VapourSynth R74（Core API 4.2），ffms2 |
| 插件 | `vs-fg\bin\vflyhigh.dll`、`vlsfg.dll`（12-28 15:16 重编）、`vanr.dll`、`vanrvk.dll`（12-26 15:30） |
| 片源 | `media\sintel_trailer_1080p.mp4`，`Trim 90..93`（4 源帧）或 `90..113`（24 源帧，模板） |
| 引擎包 | FlyHigh：`vs-fg\bin\flyhigh`；LSFG：`D:\SteamLibrary\steamapps\common\Lossless Scaling`（含 `lsfg-vk.dll`、`Lossless.dll`）；ANR：`vs-fg\bin\anr` |
| 临时脚本 | `.scratch\new-engines-20261228\`（`test_new_engines.py`、`hash_check.py`、`vanrvk_*.vpy`、日志） |

## 2. FlyHigh（vflyhigh）

| 测试 | 结果 |
| --- | --- |
| `test\VSFG_FLYHIGH.vpy`（`vspipe -p ... NUL`，24 源帧 × multi 4 = 96 帧） | exit 0，`Output 96 frames in 1.20 seconds (79.91 fps)`；首槽 up≈16 ms / 后续槽 up=0（两槽预取生效） |
| `test\all_engines.py flyhigh`（R74） | exit 0，`flyhigh 16 frames, 3 repeats, mean 0.2661 ok` |
| multi 2 / 3 / 4 / 7 / 8，RGBS 1080p（4 源帧） | 全部 PASS：帧数 = N×multi，中间帧非复制（min_inner ≥ 0.0016），尾重复 = multi−1（尾部 hold）；mean blend_err 0.0020–0.0024；含初始化耗时 1.06–1.29 s |
| multi=4，YUV420P8 输入（mpv 路径） | PASS，16/16 帧，1.11 s |
| 参数组合 `force8bit=1 scene_threshold=0.12 duplicate_threshold=0.005 cadence_threshold=0.0 gpu=0`（YUV） | 接受并 PASS（16/16，6.71 s） |
| `force8bit=1`（RGBS） | PASS（16/16，1.07 s） |

结论：FlyHigh 的 multi 2–8、RGBS/YUV 输入、参数面、尾部 hold 均正常，未发现崩溃或帧错位。

## 3. LSFG（vlsfg）

| 测试 | 结果 |
| --- | --- |
| `test\VSFG_LSFG.vpy`（multi=2，4 源帧 = 8 帧） | exit 0，`Output 8 frames in 0.08 seconds`；`session: model=3.1 gpu=RTX 3080 size=1920x1080 flow=1.00 perf=0 fp16=0 shaders=26 resident=0`；R74/API 4.2 走 CPU 路径（预期警告） |
| `test\lsfg_test.py 2` | exit 0，`frames: 8 expected: 8`，3 个中间帧 blend_err 0.0012 / 0.0024 / 0.0024，`repeats: 1 bad: 0` |
| multi 2 / 3 / 4 / 7 / 8，RGBS 1080p | 全部 PASS：帧数正确，中间帧非复制（min_inner ≥ 0.0013），尾重复 = multi−1；mean blend_err 0.0017–0.0020；0.60–0.70 s |
| multi=4，YUV420P8 输入 | PASS，16/16 帧，0.58 s |
| 选项 `lsfg_perf=1` / `lsfg_fp16=1` / `lsfg_flow=0.5` / `lsfg_model=4.0`（multi=2，RGBS） | 全部 PASS（0.59–0.84 s），帧数与中间帧均有效 |

结论：LSFG 3.1 默认与 `lsfg_perf/fp16/flow` 及 4.0 模型路径都能跑通，multi 2–8 正常。

## 4. ANR 光流组件检查

### 4.1 引擎本身

ANR 引擎包（`nvngx_dlssg.dll`）是一个 NGX DLSS-G 兼容 provider：它只接收
`NVSDK_NGX_DLSSG_Parameter_MVecs`（`fgBuildEvalOptions`/`evaluateDlssg`），**引擎自身没有光流估算组件**；
不传运动矢量时，插件只能给它一张零场纹理或由插件一侧自行估算。

### 4.2 D3D12 版 `vanr`

- 代码里加了 NVOF 光流前端：`anr_session.cpp:647-656`（`std::unique_ptr<vdlssg::NvOfMotion> nvof` 等字段）、
  `818-840`（初始化，默认开启，`VDLSSG_ANR_NVOF=0` 可关，`VDLSSG_ANR_NVOF_GRID` 可选 1/2/4）、
  `934-996`（`estimateMotion`）、`1154-1195`（运动来源优先级：宿主 `mv` → NVOF 估算 → 零场）。
- 运行时日志（`test\VSFG_ANR.vpy`，vspipe，1080p 24 源帧 × multi 4 = 96 帧）：exit 0，0.58 s，
  `[vanr] NVOF enabled (grid 4)`。
- **但 NVOF 实际从未测流（缺陷）**：`estimateMotion()` 中唯一能把 `nvofPrevValid` 置真的地方在
  `anr_session.cpp:986`，而进入该处需要 `measured == true`，`measured` 只在 `if (nvofPrevValid && !manual)`
  （`:957`）内被置真；`nvofPrevValid` 初值为 false（`:651`），也没有任何其他路径置真
  （`resetHistory` 只清零）。于是首帧不测流 → 走 `:976-980` 的 `!measured` 分支提前 return（清零后返回），
  永远不会播种。
- 实证（1080p，Trim 90..95，vanr 不传 mv，`log=1` 日志 + 输出 MD5）：
  - 22 对全部 `diag_if_test prev=0 manual=0`，`diag_seed_value=1` 为 0 次；
  - `VDLSSG_ANR_NVOF=1` 与 `=0` 运行输出各帧 MD5 完全相同（`d40b154909 ...`）。
  - 结论：当前二进制下 `vanr` 不传 `mv=` 时实际喂给 ANR 的是零运动场，等于没有光流补偿。
- 另外源码中残留调试日志 `diag_*`（`FGLOG_I("vanr", "diag_...")`，如 `:935/951/955/959/984/987/988/990/993`），
  `log=1` 时每对刷屏，建议清理。

### 4.3 Vulkan 版 `vanrvk`

- `anr_vk_session.cpp` 没有任何 NVOF/光流代码；`generate()`（`:1081-1117`）里
  `const bool hasMotion = prevMv && curMv;`（`:1102`），只有宿主传了 mv 才 `packMotion(*curMv)`
  （`:1107`）并在 `runBatch` 里 `copyMotion` 上传。
- `motionWidth/motionHeight` 直接取 `config.motionWidth/Height`（`:740-741`），没有 D3D12 版的回退
  （`anr_session.cpp:806-807` 的 `config.motionWidth != 0 ? ... : config.width`）；不传 `mv=` 时
  `config.motionWidth = 0`（`fg_create.cpp:1007`）。
- 实证：
  - 不传 `mv=`：vspipe exit 1，报错 `vapoursynth.Error: vanrvk: vanrvk: buffer memory allocation failed`
    （零尺寸 motion 缓冲在 `vk_device.cpp:120` 分配失败）。
  - 传零场 mv（`std.BlankClip(..., color=[0,0,0])`）：exit 0，8 帧，`pair=2 ... suppressed=0 primed=1`。
  - 传常值运动场 mv（`color=[-10,0,0]`）：输出 MD5 与零场不同（frame 5/7/9 哈希不同），证明 mv 确实进入计算。

### 4.4 结论

1. ANR 引擎本身没有光流组件，必须由外部提供运动矢量（`mv=`）。
2. `vanrvk`（Vulkan）确实如此：无 `mv=` 时甚至初始化失败（`buffer memory allocation failed`），
   补上 D3D12 版同款的 `motionWidth/Height` 回退后会走零场。
3. `vanr`（D3D12）虽然自带 NVOF 前端，但由于 `estimateMotion` 的播种死锁，当前实际也未生效
   （NVOF 开/关输出逐帧 md5 相同）。需修播种逻辑后才能真正“不传 mv 也有光流”。

### 4.5 建议修复（待确认，未改代码）

- `anr_session.cpp`：在首帧/无历史时播种 `nvofPrevValid/nvofLumaPending`（把“首次帧”与“测流失败”
  分开处理，首帧写零场后仍置 `nvofPrevValid = true; nvofLumaPending = true`），并清理 `diag_*` 调试日志。
- `anr_vk_session.cpp:740-741`：与 D3D12 对齐，`motionWidth = config.motionWidth != 0 ? config.motionWidth : width`
  （height 同理），让不传 `mv=` 走零场；若需要内部光流，得另给 Vulkan 侧加光流（NVOF 是 D3D12 API，
  不能直接复用 `NvOfMotion`）。

## 5. 回归基线

`test\suite` 全量：`4 failed, 65 passed`（约 194 s）。4 个失败均为既有环境/基线问题，与本次只读测试无关：
`test_20_mpv_frames.py::test_container_fps`、`test_70_vdlssg.py::test_frame_gen_doubles_frames_and_rate`、
`test_85_playkit_pack.py::test_every_vs_preset_runs`（`vanr: CreateFeature failed (NGX 0xbad00000)`）、
`test_85_playkit_pack.py::test_every_native_filter_runs`（stage 缺 vdlssg/dlss45）。
