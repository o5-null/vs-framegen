这是一个dlss帧生成尝试迁移到视频的项目仓库（vs-framegen；本地目录名是 vs-fg，两者指同一个仓库）
.\测试数据 是用来测试实际生成速度和质量的
.\参考插件 不应该进行更改，只是用于参考
.\bench 是八引擎帧生成基准（脚本 + 结果快照），原始数据在 .\测试数据\engines
源码以 .\vs-fg\src 为准（五个引擎、六个发布 DLL，ANR 有 D3D12/Vulkan 两个后端；build.bat 一次编七个，多出的 sront.dll 只做 SR 对照）；.\archive 与 .\ref 只读
.\dev 是本地开发用播放器（一次性 mpv 副本，不进 git，见「开发用播放器」）
构建产物、引擎包、SDK、第三方装包与媒体素材不进 git（见 .gitignore）；提交前跑 git status 确认没有大文件

## 文案与术语（全局）

根目录与 `k7sfunc` / `mpv-playkit` / `vsaji` / wiki 源与静态页的所有用户可见文本共用一套术语：
菜单、按键提示、OSD、通知、报错、面板、`docs\`、wiki、release 正文。改文案前先读本节；
新增或改名引擎/预设时，把下面「同步清单」走一遍，不要只改自己碰到的那个表面。

**单一来源**（只改来源，不手改生成物）：

| 表面 | 来源 |
| --- | --- |
| mpv 菜单、按键提示 | `mpv-playkit\manifests\config.yml` 的 `presets[].label`；`portable_config\menu.conf` / `input_uosc.conf` 的 `playkit-config:*` 标记区由 `build\config.py` 生成 |
| 引擎名（日志、报错、面板） | `k7sfunc\src\k7sfunc\mod_framegen.py` 的 `FRAMEGEN_ENGINES[ns]["name"]`、`mod_vpy.py` 的 `_FRAMEGEN_TITLES`、`k7f_vpypar.lua` 的 `ENGINES` / `FRAMEGEN_CHOICES` |
| 文档术语 | `k7sfunc-wiki\4_FrameGen.md` 的五引擎表 + 本节；参数表在 `docs\install.md` |

**规范术语**：

| 对象 | 唯一写法 | 不要写 |
| --- | --- | --- |
| NVIDIA DLSS 帧生成 | `DLSS-G` | `Dlss`、`DLSSG`、`DLSS G`（函数名 `DLSSG_NV`、文件名 `MEMC_DLSSG_NV.vpy`、命名空间 `vdlssg` 不在此列） |
| Intel 帧生成 | `XeSS-FG` | `XESSFG`、`XeSS FG`（命名空间 `vxessfg` 除外） |
| NVIDIA Video Frame Generation | `VFG` | `NvVFG`（脚本名 `MEMC_VFG_NV.vpy`、命名空间 `vvfg` 除外） |
| AMD FidelityFX 帧生成 | `FSR4` | `FSR 4`、`FSR-4`（首次出现可写 `AMD FSR 4`，之后用 `FSR4`） |
| Apex Neural Rendering | `ANR` | 单独用 `Apex` 指代引擎（首次出现可写 `ANR（Apex Neural Rendering）`） |
| RIFE 补帧层（vsaji） | `RIFE-AJI` | `RIFE`、`AJI` 单独指代补帧层（算子/模型名可保留原名） |
| vsaji 超分/时序层 | `AJI` | `Aji`、`AnimeJaNai` 当显示名（首次出现可写 `AJI（AnimeJaNai）`） |
| MVTools 补帧 | `MVTools` | `MVtools`、`MVT`（菜单项 `MVTools_快速` 是预设名，整体保留） |
| vs-framegen 引擎包渠道 | `DLC-vsFG` | `DLC-vsNV`、`自备引擎`、`第三方引擎`、`解锁版` |

**写法规则**：

- 预设标签固定为 `预设 <层> <引擎> <倍率>`：层用 `补帧` / `超分` / `时序` / `叠加`；
  固定倍率也写（`XeSS-FG 2×`、`FSR4 2×`），只有没有倍率概念的层才省略倍率段。
- 渠道后缀只在外置引擎包时加：vs-framegen 五引擎写 `(DLC-vsFG)`，vsaji 叠加写 `(AJI)`，
  随包内置的 MVTools 预设不写后缀。后缀是渠道，不是部署状态或引擎全名。
- 叠加层没有单一引擎与倍率，固定写 `预设 叠加 补帧+超分+时序 (AJI)`。
- 内置 MVTools 的档位保留既有写法 `预设 补帧 MVTools_快速`：`_` 后是档位，不写倍率与渠道。
- 倍率用半角连字符加 `×`（U+00D7）：`2-6×`、`2-8×`。不要写 `2-6x`、`2–6×`（en dash）或 `2~6×`。
- 显示文本的 `×` 与机器解析的小写 `x` 分开：`2x`、`1920x1080` 是参数/规格字符串，不要改成 `×`；
  反过来，菜单和文档里也不要拿 `2x` 当倍率写法。
- 标签的括号用半角 `()`、前面留一个空格；中文正文用全角标点。标签里层、引擎、倍率之间各一个空格。
- **部署状态不进名字**：`自备`、`随包`、`需下载` 是 `requires` / 文档里的说明，不是渠道或引擎的称呼。
  引擎包是否随 release 分发不影响标签，ANR 仍标 `(DLC-vsFG)`。
- 历史文档（`docs\*.md` 的变更记录、`DECISIONS.md`、release 正文）引用旧名时可以保留原文，
  但新写的文本一律用上表写法，不要拿历史旧名当现用名。
- 代码标识（函数名、命名空间、脚本文件名、环境变量前缀）不随显示名改；显示名改了，
  旧标识保留，并在注释里对应到新显示名。

**新增或改名引擎时的同步清单**：`FRAMEGEN_ENGINES` → `mod_vpy._FRAMEGEN_TITLES` →
`k7f_vpypar.lua` 的 `ENGINES` / `FRAMEGEN_CHOICES` → `MEMC_*.vpy` 头部 →
`manifests\config.yml` 的 label（再生成菜单）→ `docs\install.md` 参数表 →
`k7sfunc-wiki` 的 `Home.md` / `3_K7sfunc.md` / `4_FrameGen.md` / `5_许可与第三方.md`。

改完在根、`k7sfunc`、`mpv-playkit`、`k7sfunc-wiki` 各自目录自查：

```bash
git grep -n -E "自备引擎|DLC-vsNV"
git grep -n -E "预设 (补帧|超分|时序|叠加)"
```

第二条的输出除 `MVTools_快速`、叠加项这类固定写法外，应全部符合 `预设 <层> <引擎> <倍率>[ (渠道)]`；
`Dlss` / `Aji` 只应出现在代码标识或历史文档里，`DLSSG` 只应出现在函数名、文件名里。

## Logging (global)

A log line exists to answer one question a reader actually has. If a line cannot change a
decision, a diagnosis or a measurement, do not emit it. Scope: every log line this workspace
emits: the C++ plugins (`vs-fg\src`, `vsaji\src`), the playkit filter
(`mpv-src\video\filter`), k7sfunc Python, and all bench / test / tool scripts.

No global logging spec existed before this section. The earlier rules were local: the playkit
log contract in `docs\playkit-packaging-2026-11-28.md` (the log-contract section, asserted by the
packaging smoke test) and
`docs\playkit-rewrite-design-2026-11-28.md` sections 5.7 / 8.3. Those lines are parsed by
`test\suite\lib\playkit.py` and stay frozen (see "Frozen lines"); this section governs everything
else and wins wherever the two do not conflict.

**Language**: log output is English by default, ASCII only: no Chinese, no emoji, no ANSI color,
no decorative punctuation. Comments stay free-form. Text whose reader is the end user in the UI
(OSD, menus, notifications, dialogs, the `vs.Error` message shown to the user) is not log output
and follows the terminology section above. Existing non-English log lines are legacy debt:
convert a line when you touch it, never copy its style.

**Line shape**: one event per line: `[<tag>] <subject>: <key>=<value> <key>=<value>`

- Tag = the component the reader would blame. Registered tags: `[vdlssg]` (DLSS-G plugin and
  shared bridge), `[vdlssg sr]` (SR session), `[vxessfg]` (XeSS-FG), `[vvfg]` (VFG), `[vfsr4]` (FSR4), `[vanr]` /
  `[vanrvk]` (ANR D3D12 / Vulkan), `[vsgpu]` (VS GPU helper), `[vsaji]`,
  `[aji-profile/plugin]`, `[aji-profile/trt]`, `[k7sfunc]`, `[vpy]`, `[playkit]`, `[vpy-debug]`,
  `[spike]` (throwaway tools, never in a shipped DLL). New component = one new tag, added here.
  Do not add lines under the ambiguous legacy tags `[dlssg]`, `[fg]`, `[free]`.
- Severity is a keyword right after the tag: `error:` or `warn:`. Info and debug lines carry no
  keyword: absence of a keyword means "not a failure". Legacy `warning:` becomes `warn:` when the
  line is touched.
- Keys are lowercase, `=` has no spaces, pairs are single-spaced, one trailing newline.
- Units are fixed: time in `ms` with 2 decimals (whole milliseconds only for coarse totals of
  100 ms or more, such as a load time), memory in `MiB`, resolution as `WxH` (`1920x1080`,
  machine form, lowercase `x`), frame indices and counts as plain integers.
- Status codes use one key each: `hr=0x%08lx` (HRESULT), `ngx=0x%08x` (NGX status),
  `win32=%lu` (GetLastError). Every failure line carries the stage name and the code; `"failed"`
  alone is not a log line.
- Handles/pointers only when they tell two live objects apart (`handle=%p`); otherwise omit.
- Print a path only when the path is what failed, and print the path alone, not a command line.
- Lines that predate this section keep their old shape until someone touches them: convert then,
  do not copy.

**Levels**

| Level | Emitted when | Extra rule |
| --- | --- | --- |
| `error:` | the operation failed and the caller cannot continue as intended | stage + code + object identity; always stderr, never a file sink; never rate-limited |
| `warn:` | degraded but continuing: fallback taken, feature disabled, retry | name what was disabled and why; may collapse to one line per session |
| info (no keyword) | lifecycle transitions only: create/close, adapter or backend chosen, config applied, feature on/off | once per transition, never per frame |
| debug (no keyword) | per-frame or high-frequency diagnostics | behind an env gate, aggregated, file sink |

**Frequency**

- No ungated per-frame logging. Per-frame lines require an env gate (`VDLSSG_TIMING`,
  `VFG_TIMING`, `PLAYKIT_DEBUG`, `VSGPU_DEBUG`, `VFSR4_DEBUG`, `VFG_DIAG`, `AJI_PROFILE`, or
  another `VDLSSG_*` / `VFG_*` / `VSGPU_*` / `PLAYKIT_*` / `AJI_*` gate already in the tree) and,
  with the gate on, still aggregate: a summary every N frames, not every frame. Register a new
  gate here when you add one.
- Budget shape to copy: `k7sfunc\src\k7sfunc\_vpy_debug.py` (burst of 90 frames, then every 30,
  plus a summary every 240).
- Log a state change once, where it happens. No enter/leave pairs.
- Log at the origin: the layer that detects the failure prints it; callers propagate the message or
  code and do not re-print the same failure.
- One startup summary beats N per-item lines.

**Sinks**

- Every plugin log line inside `vs-fg\src` goes through `fg_log.h` (`FGLOG_E` / `FGLOG_W` / `FGLOG_I` / `FGLOG_D`); it applies this section, it does not add rules (`vs-fg\docs\logging.md` maps it).
- stderr is the default sink and the only sink for `error:`.
- High-frequency diagnostics go through `fglog::debug_stream()`; `VDLSSG_LOG_FILE=<path>` redirects
  them to a 1 MiB buffered file so the render thread does not block on a pipe
  (`vs-fg\src\fg_debug_log.h`).
- Span/stage timing for thread timelines goes to `vtrace` (`VDLSSG_TRACE`, JSONL over the named
  pipe `\\.\pipe\mpv_threadwatch`, `vs-fg\src\vtrace.h`). That is a trace, not a log: do not
  duplicate a span as a log line.
- The playkit filter logs through mpv (`mp_err` / `mp_warn` / `mp_info` / `mp_verbose` with the
  `playkit: ` prefix), not stderr; its level is mpv's `--msg-level`. Do not move those lines.
- User-visible text (OSD, menus, notifications) is not a log; it follows the terminology section
  above.

**Frozen lines**

The `playkit: ` lines are a test contract: `test\suite\lib\playkit.py` matches them
(`SKIP_MARKERS`, `_LUMA_RE`, `_CHROMA_RE`, `_CS_RE`, `_COLOURS_RE`, `_PAIR_RE`, `_NEWSTREAM_RE`,
`_HASH_RE`). Do not reformat, re-tag or translate them; new lines from that filter keep the
`playkit: ` prefix. The contract is written down in `docs\playkit-packaging-2026-11-28.md` and
`docs\playkit-rewrite-design-2026-11-28.md` sections 5.7 / 8.3.

**Vocabulary file (required)**

Project-wide wording needs one file, not per-file habits: create `docs\glossary.md` as the single
word list for the whole workspace (it does not exist yet). Per term it holds: the one allowed
form, the forms to reject, and where the term appears (log tag, log key, display name, menu label,
documentation). Rules:

- Log tags and log keys are drawn from that file; a new tag or key is added there first, then used.
- Display names stay governed by the terminology section above; the glossary records them so both
  sides read one table.
- Until the file exists, the terminology section above is the authority and the registered tags in
  this section are the word list for logs.

**Before committing a line**: which question does it answer; right tag and level; one ASCII English
line in `key=value` form with units; failure lines carry stage and code; gated and aggregated if
frequent; printed at the origin only.

```bash
git grep -n -E "\[(dlssg|fg|free)\]" -- vs-fg/src     # legacy ad-hoc tags (7 lines): do not add new ones
git grep -n -E "fprintf\(stderr" -- vs-fg/src        # audit: each hit must be error/warn or a gated one-shot
git grep -n -P "(fprintf|snprintf|vsnprintf|printf)\(.*[^\x00-\x7F]" -- "vs-fg/src/*.cpp" "vs-fg/src/*.h" "vsaji/src/*.cpp" "vsaji/src/*.h"   # expect 0
git grep -n -P "(print\(|mp\.msg\.[a-z]+\().*[^\x00-\x7F]" -- "*.py" "*.lua"   # legacy non-English log lines: convert on touch
```

## Release 规则

- 安装与用法只维护 `docs\install.md`，release 正文**只写这一版改了什么 + 附件清单与 sha256**，
  安装说明写一行链接过去：`https://github.com/o5-null/vs-framegen/blob/main/docs/install.md`。
  以后所有 release 都链这一份，不逐版复述目录布局、参数表、推荐装法。
- `docs\install.md` 的推荐顺序固定为：优先 **mpv-playkit-pre 懒人包**（含 `-pack-framegen` 补丁包），
  自行搭建建议用 **K7 包**（K7sfunc 的 mpv 覆盖层）+ 本仓库 release 的 `vs-plugins` 附件。
- 正文里不要再列"引擎插件组"表、不要写版本主线总结、不要写 OSD 参数桥细节（后者归 K7sfunc）。
- 构建产物（DLL、引擎包）不入库，只作为 release 附件分发。
- 附件只有一个：`vs-framegen-<版本>.zip`，含六个插件与五个引擎包；不加 `-mpv-lazy` 之类后缀，
  也不再拆引擎单包。
- 附件布局：引擎包与 DLL **同级**（`vs-plugins\dlss45\`、`vs-plugins\xessfg\`）；插件默认就按
  `<DLL 目录>\<引擎>` 找，这是设计意图。0.1.0 资产里的 `vs-plugins\bin\<引擎>` 是多套的一层，
  K7 脚本会兼容，但不要当成本仓库的发行布局，也不要据此改打包脚本。

## 发布流程（跨仓库）

mpv-playkit / k7sfunc / vs-framegen 发版时按这个顺序做，避免正文、commit、附件对不上：

1. **先找上次 release**：`gh release list` / `git tag --sort=-creatordate` 记下 tag 与 commit；
   再逐个上游仓库列 `git log --oneline <上次>..HEAD`。不能只看当前仓库，vsfg、k7、mpv fork 都要看。
2. **正文照上一版 release 的版式**：标题 `# <项目> <版本> (<短提交>)`；开头两包/附件互斥与内容表；
   附件体积表；sha256 代码块；`## 本次更新`；`## 已知问题`；末尾构建来源。
   新增功能、性能优化排前面，bug 修复放最后。
3. **正文必须回答“自上次 release 后做了什么”**：先按仓库列提交数，再写用户能感知的变化；
   安装步骤、目录布局、参数表不逐版复述，统一链 `docs/install.md`。
4. **附件名与正文一致**：发布前把产物改成 `<项目>-<版本>-windows-x64-<包>.7z`，重新算体积与
   sha256 并回填正文；不要直接上传带 `localmpv2`、`dev`、日期戳的构建名。
5. **提交和标签先落地**：要发的仓库先 push，tag 指向已推送的提交；正文末尾“本地提交/尚未推送”
   只属于草稿，正式 release 不保留。`vs-framegen` 的 tag 与附件必须同一版本。
6. **发布**：`gh release create <tag> --title ... --notes-file ... --draft`，上传附件后
   `gh release edit <tag> --draft=false`；发布后 `gh release view <tag>` 核对资产名、体积、sha。
7. **issue 收尾**：正文写关联 issue；发布后关闭并留评论说明对应提交与验证。没有 issue 的仓库
   （如 k7sfunc）不要为发版强行开 issue。

## 邻近仓库（在仓库根下的同级目录，各自独立 .git，已被 .gitignore 忽略）

- k7sfunc：K7sfunc 的 fork（o5-null/K7sfunc），PLAYKIT 预设层与 RIFE_AJI 算子在这里；改动 push 后由 mpv-playkit 按 commit 钉版本
- mpv-playkit：Windows x64 便携 mpv 预览包的构建链（o5-null/mpv-playkit-pre），manifest + sources.lock
- vsaji：AnimeJaNai (libaji) 的 VapourSynth 插件，产物 dist\aji 供 k7sfunc 的 RIFE_AJI 使用；
  后端二进制取上游 release（`fetch-aji.ps1`），本仓库只构建插件本体，不再编引擎
- mpv-src：mpv 源码与 msys 构建树（只读参考，`run-mpv-test.sh` 等脚本指向它的 build-msys）
- ngxsdk：NVIDIA DLSS SDK 的克隆（`vs-fg\src\build.bat` 的默认 NGX_SDK）
- k7sfunc-wiki：wiki 源；k7sfunc-wiki-pages、vs-framegen-wiki-pages 是静态页输出（不是仓库）

跨仓库的改动要分别提交到各自的仓库；本仓库的 .gitignore 只负责把它们挡在外面，不会被一起提交。

**三层分工**（不要混淆）：

- 任务状态与跨仓库排期：GitHub Projects #4 <https://github.com/users/o5-null/projects/4>
  （已挂 vs-framegen / K7sfunc / mpv-playkit-pre / vsaji，字段：优先级、范围）
- 未来计划与先后顺序：`docs\ROADMAP.md`
- 本文件保持"现状约束"（目录职责、文案与术语、Release 规则、构建与环境要求），**不写会变的计划**

细节见 `docs\multi-repo-workspace.md`。

### 统一产物与共享缓存

`repos\` 只装构建产出的交付归档与下载缓存（子仓库本身留在根下各自目录），多个子仓库共用：

- `repos\dist\`：交付归档（本仓库的 `vs-framegen-<版本>.zip`、mpv-playkit 的基础包与两个档位 7z）
- `repos\.cache\downloads\`：mpv-playkit 的下载缓存（按 sha256 定位，一份资产只存一次）

mpv-playkit 的 `build/common.py` 会自动识别（同级存在 `repos\dist` 或 `repos\.cache`），
CI 上没有这个目录时退回仓库内 `.work\downloads` / `dist\out`。手动指定共享根用
`PLAYKIT_SHARED_ROOT`。构建完的归档请放进 `repos\dist\`，不要留在各仓库的 `dist\out`。

## 两条路径：CPU 主线 vs VK 互操作（不要混为一谈）

同一个 `vdlssg.dll` / `vvfg.dll` 里有**两套互不相同的进出帧方式**。改代码、跑测试、看日志、
报问题之前先确定自己在哪条路径上；两条路径的失败原因、宿主要求、验收方法都不一样，
把一条上的现象套到另一条上做结论是最常见的误判来源。

| | CPU 主线 | VK 互操作（GPU 常驻） |
| --- | --- | --- |
| 对应脚本选项 | `Resident = 0`（默认） | `Resident = 1` / `Resident = 2` |
| VapourSynth 要求 | API 4.2 即可（`FF_VAPOURSYNTH` 普通滤镜） | 必须 API 4.3 / VapourSynth R82（`vnode:all` 与 Vulkan GPU 帧，见 `frame_gen.cpp:220`、`dlssg_gpu.cpp:162`） |
| k7sfunc 入口 | `FRAMEGEN_VPY(..., resident=0)`；`VPY_GPU_CHAIN.head/tail` 都不挂 | `VPY_GPU_CHAIN(1\|2)` → `chain.head()` 先 `std.VSUpload`、`chain.tail()` 按 1 回读 |
| 帧的形态 | VS 交 CPU 帧（YUV plane 指针），插件上传再生成再回读 | 帧已在显存里：`VapourSynth` 的 `VSVULKANAPI` / `VSVulkanExportedMemory` 导出的 Vulkan 资源 |
| 插件侧实现 | `vs-fg/src/dlssg_gpu.cpp`、`vfg_gpu.cpp` 的 import/上传/回读（`importFrame`/`importOutput`/`copyFrame`） | 同上文件的 Vulkan 导出导入分支（`getVulkanAPI`、`VSVulkanCoreInfo`、`addBorrow`、`VSVulkanExportedSemaphore`）；VFG 的镜像/IAT 补丁在 `vfg_bridge.cpp`、`vfg_bridge_gpu.cpp`，CU 侧辅助在 `vsgpu_cu.cpp` |
| 属性来源 | 逐帧由插件自建 `_Duration`/`_AbsoluteTime`/色彩属性 | `k7sfunc.color_carrier()` 在链头把色度属性钉到每一帧；切镜/节奏检测由 k7 的 `GPU_SCENE` / `GPU_CADENCE` 在链上跑，插件只读帧属性 |
| 宿主要求 | 任意 VS 宿主（mpv 的 `vf_vapoursynth`、python 直调） | 宿主必须能接 GPU 帧（interop mpv / `vsxexport`）；普通 `vf_vapoursynth` 会在边界隐式回读或报错 |
| 典型日志 | `GPU YUV readback: N-bit packed`、`frame: n=... up_ms=/rb_ms=` | `import HIT memId=...`、`NGX initialised (nvngx=...)`、`different GPUs` 报错 |
| 测试脚本 | `test/official-mpv-longplay.ps1 -Vpy _r82_cpu_dlssg.vpy`（及 `_r82_cpu_vfg.vpy`） | `-Vpy MEMC_DLSSG_NV.vpy` / `MEMC_VFG_NV.vpy`（`Resident` 由脚本内选项决定，默认 0） |

**判断规则**：

- 日志里没有 `import HIT` / `initializeVK` 一类字样就是 CPU 主线；插件在回读就说明是 CPU 主线。
- 只有 VK 互操作一侧会出现"GPU 选错卡"（多显卡机器上 `std.VSUpload` 选了「最强大设备」而代理在另一张卡）、
  `VSVulkanExportedMemory` 句柄生命周期、`addBorrow` 借用计数一类问题；CPU 主线不涉及这些。
- 退出时 `sm86_backend.dll` / NGX 相关的崩溃两台都有（见 `docs/vs-fg-refactor-r82-test-2026-12-12.md`
  第 4.4 节），不要据此判断是互操作泄漏。
- 报告实验结果必须写明：宿主（自编译 mpv / 官方 mpv / python）、`Resident` 值、脚本名。
  只说"DLSS-G 崩了"没有意义，四条组合（CPU/互操作 × 两个宿主）是完全不同的东西。

## 参数变更：重建会话，不拒绝（全局约定，2026-12-12）

会话（`NgxSession` / `SrSession` / `VfgSession` / `Fsr4Session` / `AnrSession` …）都是进程级单例，
形状与关键参数一经建立就固化。**当用户改了会改变会话形状的参数时，正确行为是拆掉旧会话、
按新参数重建，而不是报错让用户重启进程。** 这条适用于插件、k7sfunc、测试脚本三处，任何
"restart with a single X" / "only one ... per process is supported" 的报错都应该改成重建。

**会触发重建的参数**（低频，一次 `Shutdown1` + `Init`，含引擎包 ini 重写）：

- `preset`（DLSS-G 模型层级，proxy 装机时钉进 `dlssg_sm86.ini`）
- `sr`（开/关、目标尺寸、顺序）、源尺寸/目标尺寸/像素布局
- 引擎切换、`resident` 模式、`gpu=`（选卡）、`force8bit`
- `rgb10Backbuffer` / 色彩格式（特征创建时烘焙进纹理格式）

**不触发重建的参数**（逐帧传参或帧属性）：

- `multi`、`scene_threshold`、`cadence_threshold`、`duplicate_threshold`
- `mode`（VFG 模型档位）、`camera`、日志/统计开关

**重建约定**：

- 顺序固定为 `SrSession::release` → `NgxSession` 析构（feature → params → capabilities →
  `ngxLeaseRelease` → `Gpu`）→ 新 `acquire`；反过来会先放掉补帧会话的 `Gpu`，SR 的输出纹理
  会指向已释放资源。
- 重建后必须重新读能力值（`multiFrameCountMax`、SR 的 `SuperSampling.Available`、色彩格式），
  不能沿用旧实例的那份。
- 重建期间 `ngx_lease` 的进程级租约保持不动：NGX runtime 本身 `Shutdown1 → Init` 在同一进程
  不返回（`0xbad0000b`），所以租约只在"最后一个持有者释放"时才真正 Shutdown。
- 同一进程里"滤镜销毁 → 播放器 loop 重建滤镜"是这条规则的真实场景，已在官方 mpv 下验证
  （`docs/vs-fg-refactor-r82-test-2026-12-12.md` 第 6 节）。

## 开发用播放器（`dev\mpv`）

`dev\mpv\` 是根下的一次性测试播放器：某个 mpv-playkit stage 的完整副本（`mpv.exe`、VapourSynth、
`Lib\site-packages\k7sfunc\`、`vs-plugins\` 里的五个引擎、六个帧生成插件与五套引擎包），双击 `mpv.exe` 就是
portable 模式，`~~/` 展开到 `dev\mpv\portable_config\`。它**不进 git**（`.gitignore` 用 `/dev/*`
挡掉，只保留 `dev\sync.cmd`），随时可以删掉重建：

```
mpv-playkit-build.bat dev vsdlssg --no-archive    :: 装配结果直接镜像覆盖 dev\mpv
robocopy repos\dist\mpv-playkit-pre-<版本>-windows-x64-vsdlssg dev\mpv /MIR   :: 从历史归档重建
```

`dev` 构建按 stage 内容整体覆盖 `dev\mpv`（镜像语义，上一版残留的文件会删掉），
构建期间 `dev\mpv\mpv.exe` 被占用会直接报错，先关掉播放器再跑。

为什么不用 `测试环境\mpv-lazy`：那是上游 K7 包（Python 3.8、没有 k7sfunc 的补帧桥与 `k7f_*.lua`），
`dev\mpv` 是本仓库自维护包的布局，能直接跑 `MEMC_*.vpy` + OSD 调参。

改完代码后的刷新方式（两个来源要分开同步）：

1. **k7sfunc 工作树**（前端 `k7f_*.lua`、`script-opts\*.conf`、`vs\MEMC_*.vpy`、
   `src\k7sfunc\` → `Lib\site-packages\k7sfunc\`）：跑 `dev\sync.cmd`。
   `src\k7sfunc` 走 `/MIR`，删掉的模块会一起消失；`__pycache__` 不复制。
2. **mpv-playkit 的配置清单**（`manifests/config.yml` / `build/config.py` 改了之后），
   在 `mpv-playkit\` 目录下重算标记区：

   ```
   python -m build config --stage E:\code\dlssg-vfi\dev\mpv --pack vsdlssg
   ```

   这条会用基准 `portable_config` 重铺一遍（含 `vs\` 的裁剪），所以**先跑它再跑 `dev\sync.cmd`**，
   否则 `k7f_*.lua` 会被基准版本盖回去。

- 换 mpv 二进制、VS 插件、帧生成引擎包只能重新装配（`mpv-playkit-build.bat d` 会直接覆盖
  `dev\mpv`；从历史归档重建才手工 `robocopy ... /MIR`——这些文件不来自 k7sfunc。
- 这份是 `vsdlssg` 档位包，`vs-plugins\` 只有五个引擎的六个帧生成插件；跑 vs-mlrt / TensorRT 车道请另建一份。
- 运行期状态在 `dev\mpv\portable_config\_cache\`：`k7f_vpypar.json`（按引擎分桶）、`k7f_multi.json`、
  各脚本的 `<脚本名>.k7f.json` 报告（后者已在 `.gitignore` 里）。
- 命令行验证脚本时用 `dev\mpv\mpv.com`（同一份程序，控制台有输出），窗口版用 `mpv.exe`。


## Python 环境与包管理（uv）

本仓库的虚拟环境与软件包管理一律用 **uv**（`uv venv` / `uv pip install --python …` / `uv run`），
不要用 `python -m venv`、裸 `pip`、conda 或借用其它项目的 venv；`uv` 已在 PATH（`C:\software\Python312\Scripts\uv.EXE`）。
新建的环境目录统一叫 `.venv`（或实验用 `.venv*`），都在 .gitignore 里。

## 测试环境（Python / VapourSynth）

脚本用本仓库自己的 uv 虚拟环境 `.venv`（已被 .gitignore 挡住），不要借用其它项目的 venv：

```
uv venv --python 3.12 .venv
uv pip install --python .venv\Scripts\python.exe vapoursynth==74 numpy vsrepo
.venv\Scripts\vsrepo.exe install ffms2 imwri
```

- vapoursynth 钉在 **74**：`测试环境\mpv-lazy\vs-plugins\akarin.dll` 是 API 3 插件，R82 起拒绝加载
  （`uses API 3, which is no longer supported`），而 k7sfunc 的 RIFE_NV / RIFE_AJI 都依赖 akarin。
- ffms2 / imwri 由 vsrepo 装进 `.venv\Lib\site-packages\vapoursynth\plugins\vsrepo`（VS 自动扫描该子目录）。
- 其余插件不进 venv，按路径 LoadPlugin：akarin/vstrt（+ vsmlrt-cuda 运行时）在 `测试环境\mpv-lazy\vs-plugins`；
  aji 运行时是 `work\aji-models`（`vsaji\dist\aji` 的拷贝，用 `AJI_DIR` 指过去）。
- 测速脚本在 `work\aji-rife-test`（不进 git）：`one.py` 一次跑一种引擎+模型，`mk_src.py` 把
  `测试数据\1080p` 的 PNG 转成无损 FFV1（`--source ffv1`），避免把 PNG 解码算进引擎耗时。
- aji 的分阶段计时桩默认关闭，`AJI_PROFILE=1`（`AJI_PROFILE_EVERY=N`，默认 10 帧）打开，
  stderr 出 `[aji-profile/plugin]`（上传/交织/回传）与 `[aji-profile/trt]`（setup…infer…crop）两行；
  桩在 `vsaji\src\aji_host.cpp`、`aji_frames.cpp`；引擎侧那半在 `.deps/engine/src/aji_trt.cpp`，
  只有自建后端时才有——现在包用上游 release，`[aji-profile/trt]` 那行不会出现。

## 测试套件（test\suite）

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
  `test\suite\README.md`；写用例前先读 `test\AGENT.md` 的「mpv + VapourSynth 实测坑」。

## mpv + VapourSynth 实测坑（测试/调试通用）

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
