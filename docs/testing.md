# 测试环境与测试套件（test\suite）

> 从根 `AGENT.md` 拆出的详细说明。根文件留「测试」索引与硬约束；这里放环境搭建、套件详情、临时目录、实测坑。
> 直接跑套件：`.venv\Scripts\python.exe -m pytest test\suite`（约 30 秒）。

## 1. 概要（硬约束）

- **`test\suite` 是唯一自动化测试入口**（pytest，约 30 秒）；新验证先扩现有用例与 `lib/` helper（`frames.py`、
  `metrics.py`、`display.py`、`vpy.py`、`mpv.py`），**不要另起一套测试套件**。
- 一次性脚本放临时目录（`work\` / `.work\` / `.scratch\`，均 gitignore）；历史 `test\*.py` 只读留档，
  新东西不往 `test/` 根加。基准/性能对比归 `bench\`，不在 suite 里另做基准。
- 跑法：`.venv\Scripts\python.exe -m pytest test\suite`（`test\suite\run.ps1` 同义；缺依赖用例 skip 而非 error）。
- 默认样片：`测试数据\test.mp4`（`VFI_VIDEO` 覆盖）；所有测试数据默认从 `测试数据\` 取（`VFI_DATA` 覆盖）。
- mpv：`测试环境\mpv-lazy` 当前工作区不存在，用 `VFI_MPV=dev\mpv\mpv.com`（CPU 主线）或
  `VFI_MPV=vk-interop\dev\mpv-playkit-resident\mpv.exe`（GPU 驻留）指定；见 `docs\dev-player.md`。
- 产物在 `test\artifacts\<YYYYmmdd-HHMMSS>\<nodeid>\<scenario>\`，判失败先看 `mpv.log` / `vs.log`。

## 2. 测试环境（Python / VapourSynth）

脚本用本仓库自己的 uv 虚拟环境 `.venv`（已被 .gitignore 挡住），不要借用其它项目的 venv：

```
uv venv --python 3.12 .venv
uv pip install --python .venv\Scripts\python.exe vapoursynth==82 numpy pytest
```

- 环境统一为 **R82**（API 4.3，vapoursynth==82）：支持 `std.GPUUpload` / `std.GPUDownload` 与
  vvfg 等插件的 GPU 驻留分支（`Resident=0/2`）；旧 R74 环境已删除。
- `测试环境\mpv-lazy\vs-plugins\akarin.dll` 是 API 3 插件，R82 起拒绝加载
  （`uses API 3, which is no longer supported`），依赖 akarin 的 k7sfunc RIFE_NV / RIFE_AJI 用例在
  R82 套件中不可用；需要时另建独立环境，不要回退项目 `.venv`。
- `.venv` 内暂无 ffms2 / imwri（uv 装的是 R82 轮子，不再走 vsrepo==74 渠道）；临时脚本可用
  `std.BlankClip` + `std.FrameNum` + `resize.Bicubic` 合成测试帧，或按路径 `LoadPlugin`。
- 其余插件不进 venv，按路径 LoadPlugin：akarin/vstrt（+ vsmlrt-cuda 运行时）在 `测试环境\mpv-lazy\vs-plugins`；
  aji 运行时是 `work\aji-models`（`vsaji\dist\aji` 的拷贝，用 `AJI_DIR` 指过去）。
- 测速脚本在 `work\aji-rife-test`（不进 git）：`one.py` 一次跑一种引擎+模型，`mk_src.py` 把
  `测试数据\1080p` 的 PNG 转成无损 FFV1（`--source ffv1`），避免把 PNG 解码算进引擎耗时。
- aji 的分阶段计时桩默认关闭，`AJI_PROFILE=1`（`AJI_PROFILE_EVERY=N`，默认 10 帧）打开，
  stderr 出 `[aji-profile/plugin]`（上传/交织/回传）与 `[aji-profile/trt]`（setup…infer…crop）两行；
  桩在 `vsaji\src\aji_host.cpp`、`aji_frames.cpp`；引擎侧那半在 `.deps/engine/src/aji_trt.cpp`，
  只有自建后端时才有——现在包用上游 release，`[aji-profile/trt]` 那行不会出现。

## 3. 测试套件（test\suite）

`test\suite` 是仓库唯一的自动化测试入口（pytest）：

```
.venv\Scripts\python.exe -m pytest test\suite          # 全套，约 30 秒
.venv\Scripts\python.exe -m pytest test\suite -m "not slow"
```

- 覆盖：环境自检 / VS 无头出帧与插件 / mpv 落盘与转换 / 色彩矩阵与位深 / 真实显示路径截图 /
  重复帧与黑帧 / playkit stage / 吞吐 / vdlssg FrameGen / k7sfunc（`SCDetect2` 切镜）。
  判定全部是数值（PNG 序列 → numpy），不靠人眼。
- 需要「真实显示路径」的帧（libplacebo 色彩管理/缩放/抖动之后）时用
  `lib/display.py:capture_display()`：mpv JSON IPC 驱动 `frame-step` +
  `screenshot-to-file`，落 RGBA 16bit PNG，与 `--vo=image` 软件路径做数值对比。
- `Run.vpy(..., debug=True)` 会在 vpy 里逐帧算帧间差并写 `DEBUG {...}` 行（切镜标志 + 重复帧），
  摘要进 `meta.json` 的 `debug`；`VFI_DEBUG=0` 关闭，`VFI_DEBUG_DUP_TOL` 调重复判定阈值。
- 每个子进程都带占用采样：`mem.csv` 是进程树内存（0.2s）与可选每进程显存，`meta.json` 的
  `memory`/`vram` 是峰值摘要；显存以 VS 脚本内的 NVML 整卡采样为准（`delta_mb` 才是本次抬升，
  `nvidia-smi` 的 per-process 在 WDDM 上恒 `[N/A]`）。细节见 `test\AGENT.md`。
- `test\` 根目录的历史一次性脚本只留档：`docs\*.md` 按 `test\<script>.py` 引用它们，
  不要移动或改名，也不要再往里加东西；规则写在 `test\AGENT.md`。
- 详细跑法、产物布局、环境变量（`VFI_MPV`/`VFI_PLAYKIT`/`VFI_DUMP` …）见
  `test\suite\README.md`；写用例前先读 `test\AGENT.md` 的「mpv + VapourSynth 实测坑」

### 3.1 临时目录与测试统一化（不要重复写测试套件）

**唯一的自动化测试入口是 `test\suite\`（pytest）。** 任何新验证/回归/冒烟需求都先看 `test\suite\`
里有没有现成用例或 helper（`lib/frames.py`、`lib/metrics.py`、`lib/display.py`、`lib/vpy.py`、`lib/mpv.py` 等），能扩展现有用例就扩展，**不要另起一套脚本或在别处重复写一套测试套件**。
一次性排查/实验脚本放临时目录，不进 `test\suite\`，也不要在根或其他子目录里长期堆着。

| 目录 | 用途 | 是否入库 |
| --- | --- | --- |
| `test\suite\` | 唯一自动化测试（pytest）：环境自检 / VS 无头 / mpv 落盘 / 显示路径截图 / 色彩 / 时间轴 / playkit / 吞吐 / vdlssg / k7sfunc / 打包回归 | 入库（用例与 lib） |
| `test\artifacts\<时间戳>\<nodeid>\` | 每个用例的运行产物（`mpv.log` `vs.log` `script.vpy` `argv.txt` `meta.json` `mem.csv`），失败先看这里 | gitignore，可清 |
| `test\` 根目录的 `*.py` | 历史一次性脚本**只留档**：`docs\*.md` 按 `test\<script>.py` 引用，不要移动/改名/新增 | 入库（只读） |
| `work\` | 大型临时工作区（`aji-models`、`aji-rife-test`、各种探针/日志，约千项） | gitignore |
| `.work\` | 小型临时工作区（构建日志、本地快照、临时 bat） | gitignore |
| `_scratch\`、`.scratch\` | 草稿/临时脚本（如 `.scratch\perf\trace_run.py` 性能追踪工具） | gitignore |
| `obj\`、`dist\`、`__pycache__\` | 编译中间产物 / 本地归档 / 字节码 | gitignore |
| `测试数据\` | 测试媒体（`1080p`、`hdr10.mkv`、`media` …），只读，不要改 | gitignore |
| `bench\results\` | 基准结果快照（`bench\README.md`），和 `test\suite\` 是两回事 | 入库 |

约定：

- **一次性脚本**（排查、对比、跑一遍就丢的）：放 `work\` / `.work\` / `.scratch\` 等临时目录，**不要放根、
  不要放 `test\suite\`、不要放子项目目录**；需要保留的证据（日志/结果）写进 `test\artifacts\` 或临时目录。
- **要长期保留、可重复执行的验证**：写成 `test\suite\` 的 pytest 用例（放在对应 `test_*.py`，用共享 helper），
  判定用数值（PNG 序列 → numpy），不靠人眼。
- **基准/性能对比**：用 `bench\`（它有自己的 README 和结果快照），不要在 `test\suite\` 里另做一套基准；
  `test\suite` 的吞吐用例只做 60 帧 identity 链的量级检查。
- **子项目专用的小测试**保留在各自仓库（如 `vs-fg\test\`、`vsaji\scripts\test-*.py`、`vk-interop\test\`），
  它们不是 `test\suite` 的替代；跨子项目的端到端验证仍进 `test\suite`。
- 历史 `test\*.py` **只读留档**，不要往里加东西；新东西一律进 `test\suite\` 或临时目录。
- 临时目录都可整个删掉重建；删之前确认没有需要保留的产物（如跑完的 `repos\dist` 归档不要放临时目录，放 `repos\dist\`）。

### 3.2 测试套件详细内容（test\suite）

用例按层编号，文件名前缀即层级（`cases\test_<NN>_*.py`，marker 见 `test\suite\README.md`）：

| 文件 | 层 | 测什么 / 关键做法 |
| --- | --- | --- |
| `test_00_env.py` | env | 自检：python 依赖、VS 绑定（`add_log_handler`、API≥4）、mpv 是否编进 `vf=vapoursynth`（`--no-config --vf=help`）、vspipe/ffmpeg/样片/stage 是否存在；缺项后续用例 skip |
| `test_10_vs_headless.py` | vs | VS 无头出帧、日志回传、帧属性、插件加载与报错 |
| `test_20_mpv_frames.py` | mpv | `--vo=image` 落盘：帧数/命名/尺寸、容器帧率、identity 无损 |
| `test_25_display.py` | mpv+gpu | 真实显示路径逐帧截图（`lib/display.py`）与软件路径对比、纯色平均色一致、运动源确实推进 |
| `test_30_color.py` | mpv | 色彩管线：limited/full range、矩阵 601/709 **按输入标签生效**、10bit 输出保位深、VS 脚本失败必须致命 |
| `test_31_hdr.py` | mpv | HDR10（BT.2020/PQ）10bit 线性光补帧回归：码值 vs 线性光中点、DLSS 接受线性光 / VFG 只能保持 PQ 域 |
| `test_40_temporal.py` | mpv | 时间轴：重复帧、黑帧、冻结画面（`std.Loop(video_in[0:1],400)`）、静态纯色稳定（闪烁指标）、真片推进 |
| `test_50_playkit.py` / `test_75_playkit.py` / `test_76_playkit_abi4.py` | playkit | stage 里的预设层（python 预设）、mpv + identity vpy、ABI4 链路 |
| `test_60_throughput.py` | mpv+slow | 长一点、慢一点的跑法，见下「吞吐怎么测」 |
| `test_70_vdlssg.py` | vs+gpu | vdlssg FrameGen 2×：帧数/帧率翻倍、`_Duration` 属性、经 mpv 链路不崩、显存采样 |
| `test_80_k7.py` | vs/playkit | k7f 导入/预设、`SCDetect2` 切镜属性、阈值校验、mpv 链路 |
| `test_85_playkit_pack.py` | playkit | 打包回归：按 `manifests\config.yml` 启用清单逐个 stage 起 mpv 跑每条 VS 预设与原生滤镜 |

**吞吐怎么测**（`test_60_throughput.py`，不是基准——真基准在 `bench\`）：

- `test_identity_throughput`：用默认样片（`测试数据\test.mp4` 或 `VFI_VIDEO`）跑 identity 链
  （`clip = video_in; clip.set_output()`），`frames=60`、`start=5`、`scale=640x360`；
  `mpv(video, frames=FRAMES, start=5, scale=SIZE)` 用 `--vo=image` 落盘帧。
- 判定：`saved == 60`（落盘帧数必须够），`fps = frames / result.seconds` 只做**明显劣化警报**
  （`fps >= 10`；机器慢时用 `--deselect` 摘掉），并记录 `container_fps`；
  报告写 `case.save("throughput.json", ...)`（`frames_requested/frames_saved/seconds/fps_wall/container_fps/size`）。
- 同时配合 `VFI_DUMP=1`（`procdump`）做长时间崩溃 dump；`slow` marker 可 `-m "not slow"` 跳过。
- 吞吐/性能对比数字以 `bench\` 为准（`docs\benchmark\`、`docs\benchmark.md`），不要在 suite 里另做基准。

**vo=image 出图与真实显示路径（色域错误 / 闪烁）**：

- `mpv.run_mpv(..., vo="image")` 把每帧用 **`--vo=image`** 落成 `frames\00000001.png …`（软件转换路径）。
  `lib\frames.py` 借 `ffmpeg` 解码 PNG 序列 → numpy（支持 8/16bit），`lib\metrics.py` 算
  亮度/通道均值/重复帧/黑帧/闪烁；**断言不看人眼**。
- **色域错误检查**用 `test_30_color.py`：同一组 YUV 只改输入矩阵标签（`--vf=format=...:colormatrix=`），
  VO 转成 RGB 后必须换成另一套 RGB（用 `metrics.yuv_to_rgb` 期望值对比，两种矩阵输出差异须 > 8 才说明标签生效），
  以及 limited/full range 不被拉伸、10bit 保持位深。注意 `colormatrix` 没有 `bt.2020` 用 `bt.2020-ncl`。
  HDR（BT.2020/PQ）见 `test_31_hdr.py`。
- **闪烁 / 时间稳定性**用 `test_40_temporal.py` 的 `metrics.flicker_report(frames)`：亮度一阶/二阶差分，
  `ratio = max(|d2|) / median(|d2|)`（稳定序列接近个位数，抽帧错位/重复帧/亮度泵动会顶到几十以上）；
  静态纯色源应当稳定，冻结/重复帧必须能被检出。
- **真实显示路径（libplacebo 色彩管理/缩放/抖动之后）**用 `lib\display.py:capture_display()`
  （`test_25_display.py`）：mpv JSON IPC（命名管道）驱动 `frame-step` + `screenshot-to-file`，
  `--vo=gpu-next --gpu-api=d3d11`、`--screenshot-sw=no --screenshot-format=png --screenshot-high-bit-depth=yes`
  落 RGBA **16bit** PNG 到 `shots\`，再与 `--vo=image` 软件路径做数值对比（flat 色平均色差 `<0.01`；
  运动源 `metrics.deltas` 必须 > 0，防「冻结在首帧」）。截图路径**不要加 `--window-minimized=yes`**。
- 说明：`--vo=image` 是**软件转换路径**，不是真实显示器上的 libplacebo 输出；要检查「实际显示」的色域/闪烁，
  两者都要看（`vo=image` 数值快、用来定量；`capture_display` 截图是显示器前的真实帧）。

**测试数据存在哪里、有哪些内容**：

| 路径 | 内容 | 说明 |
| --- | --- | --- |
| `media\` | `sintel_trailer_1080p.mp4`（旧的默认样片，已改为不再使用）、旧探针脚本与 `frames`/`seq` 抽帧 | 入库；默认样片现取 `测试数据\test.mp4`，`VFI_VIDEO` 可替换 |
| `测试数据\` | 根：`hdr10.mkv`（4K VP9 PQ，HDR）| SDR 样片 `ah_1080p10.mkv`、`p.webm`、`test*.mp4`（25/50/60/100 fps）、`阿哈角色PV 720p/1080p/2k/4k.mkv`、星铁 4K CG、`test_100fps` 等分片；`1080p\` 为 PNG 序列 `0001.png…`；`hdr\` 为 `output1.mp4 / output2.mkv / output3.mkv`（PQ/BT.2020 与未打标 10bit）；`engines\` 是八引擎基准结果快照（`throughput.json`、`quality.json`、`charts`、`report.md`）；`results\` | **gitignore，不保证存在**（约 7.5 GB）；`VFI_DATA` 可覆盖；`metrics.py` / `paths.data_dir()=测试数据` |
| `测试数据\media\` | **统一命名素材库**（硬链接归拢）：`src/ hdr/ fmt/ codec/ gen/` + `manifest.csv` / `manifest.md` / `README.md` | 命名 `<档位>p_<编码>_<像素格式>_<位深>bit_<色彩>_<时长>s_<来源>_<原名>.ext`（如 `src/2160p_vp9_yuv420p10_10bit_pq_260s_src_hdr10.mkv`）；`fmt/` 是像素格式样本（nv12/p010/yuv444/yuv422/RGB，含全范围与 HDR 打标）；`codec/` 分辨率×编码矩阵；`gen/` 测试现场生成（可重建，含 Dolby Vision `dovi-p5/p7/p7-hvce/p81`）；`hdr/` 为 PQ 样片；`manifest.csv` 有 `dup_of`/备注 |
| `test\artifacts\<时间戳>\<nodeid>\<scenario>\` | 每次运行产物：`mpv.log`、`frames\`（vo=image PNG）、`shots\`（IPC 截图 RGBA16）、`script.vpy`、`vs.log`（含 `VRAM {...}`/`DEBUG {...}`）、`vs_info.json`、`props.json`、`mem.csv`、`stdout.log`/`stderr.log`/`argv.txt`/`meta.json` | gitignore；判失败先看 `mpv.log` 的 `[f]`/`[e]` 与 `vs.log` |
| `bench\results\` | 八引擎基准结果快照 | 和 `test\suite\` 是两回事（真基准） |
| 环境变量 | `VFI_DATA`（数据目录，默认 `测试数据\`）、`VFI_VIDEO`（默认样片）、`VFI_ARTIFACTS`、`VFI_PLAYKIT`（stage）、`VFI_MPV`、`VFI_FFMPEG`、`VFI_VSPIPE`、`VFI_K7`、`VFI_MEM*`、`VFI_VRAM*`、`VFI_DEBUG*`、`VFI_DUMP` | 见 `test\suite\README.md` |

- `测试环境\mpv-lazy` 在当前工作区**不存在**：`paths.py` 默认 mpv 会回退到 playkit stage 或目录下载解压版，
  一般用 `VFI_MPV=dev\mpv\mpv.com`（CPU 主线）或 `VFI_MPV=vk-interop\dev\mpv-playkit-resident\mpv.exe`（GPU 驻留）指定。
- 真实素材（`测试数据\`）缺失时，需要它的用例按 `data` marker / `require()` 转 skip，不会 error。

## 4. mpv + VapourSynth 实测坑（测试/调试通用）

1. vpy 画面必须由 `video_in` 派生：纯 `BlankClip` 直接输出会让 mpv-lazy 崩在 `0xC0000409`。
2. `clips[]` 形参的函数不能"绑定调用 + 位置参数"（`clip.std.Expr([...], [...])` /
   `clip.std.ModifyFrame(clip, [...], sel)` 会参数错位报错）；用 `core.std.Expr(...)` 或
   `clip.std.ModifyFrame(clips=[...], selector=sel)`。逐帧 dump 用 `std.FrameEval(fn, clip)`
   （第二个参数不能是空数组）。
3. VS 输出帧数不能短于输入（mpv 按输入时间轴请求帧）；冻结画面用 `std.Loop(video_in[0:1], 400)`。
4. VS 的 `_Matrix`/`_ColorRange` 属性不参与 mpv 的 VO 转换，色彩标签用 `--vf=format=...`
   （`colormatrix` 没有 `bt.2020`，用 `bt.2020-ncl`）。
5. VS 脚本失败是**静默降级**（mpv 退出码仍 0）——但 k7sfunc 现在会主动打
   `[k7sfunc] ✗ … 初始化失败` 错误块（阶段/参数/原因/traceback）并写 `ok:false` 的
   `<脚本>.k7f.json`，`k7f_vpypar.lua` 还会弹 OSD；上游插件自身的失败打
   `[vdlssg] error: …` / `[vsaji] error: …`。仍要看 mpv 侧时再 grep
   `Script evaluation failed` / `Could not get script output node` / `Disabling filter`。
6. `--vf=vapoursynth=` 的参数里不能出现反斜杠或盘符（`:` 是参数分隔符）。
7. `mpv --version` 不打印构建选项，判断 VS 支持用 `mpv --no-config --vf=help`。
8. 想把「真正显示的画面」抓成图：走 JSON IPC（`--input-ipc-server=\\.\pipe\<名>`）
   驱动 `frame-step` + `screenshot-to-file`，需 `--screenshot-sw=no`；截图是 RGBA 16bit PNG，
   且**不要**加 `--window-minimized=yes`（与 gpu-next 同用截不到帧）。
   `${=vf-metadata}`（`--term-playing-msg`）和 IPC 的 `vf-metadata/vapoursynth.00` 都拿不到
   帧属性，帧属性只能读 vs.log 的 `DEBUG`/`PROPS` 行。
9. 给 VS 滤镜传 `user-data` 时，值里**不能带 `=`**：`--vf=vapoursynth=x.vpy:user-data=multi=4`
   直接 `Error parsing option vf (option not found)`；转义（`\=`、引号、`\;`）都无效。
   倍数一类的参数要写进 vpy 字面量，或改走脚本侧（k7f 面板/属性）。
10. `k7f_multi.lua`（portable_config\scripts）会**给任意** `vapoursynth` 滤镜注入
   `user-data: multi=N`，覆盖 vpy 字面量（mpv 日志可见 `Set property: vf=… "user-data":"multi=4"`）；
   `k7f_vpypar.lua` 会要求 `color` 参数对模板报错。跑性能模板时把这两个脚本移出 `scripts`
   （如 `scripts-disabled`）。
11. 滤镜的 `vapoursynth` 支持 `:concurrent-frames=N` 子选项（`vapoursynth=file:concurrent-frames=1`），
   用来测滤镜在 1 路 / 多路请求下的扩展性。
12. mpv 可能停在 `finished playback` 后不退出（VapourSynth 滤镜析构挂住）；批量测试用计时器
   `Stop-Process` 兜底，只以 `finished playback` 行定位结束。
13. 性能归因用插件自带的 vtrace：`VDLSSG_TRACE=1` 时 dll 往命名管道
   `\\.\pipe\mpv_threadwatch` 写 JSON 行（`tqpc/tid/cat/name/d/args`，时间基 `qpc_freq`），
   管道必须由**服务端** `CreateNamedPipe` 建立（`open()` 只能当客户端，会读不到数据）。
   现成工具：`.scratch/perf/trace_run.py`（收管道+起 mpv）、`analyze_trace.py`（span 中位/
   pair 并发度/空档）。注意 span 只覆盖 CPU 路径（`vfg/pair`、`vfg/scene`、`vfg/generate`、
   `dlssg/pair`），驻留路径没有接 vtrace。
