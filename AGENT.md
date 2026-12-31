这是一个dlss帧生成尝试迁移到视频的项目仓库（vs-framegen；本地目录名是 vs-fg，两者指同一个仓库）
.\测试数据 是用来测试实际生成速度和质量的
.\参考插件 不应该进行更改，只是用于参考
.\bench 是八引擎帧生成基准（脚本 + 结果快照），原始数据在 .\测试数据\engines
源码以 .\vs-fg\src 为准（七个引擎、八个发布 DLL，ANR 有 D3D12/Vulkan 两个后端；build.bat 一次编九个，多出的 sront.dll 只做 SR 对照）；.\archive 与 .\ref 只读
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
| 文档术语 | `k7sfunc-wiki\4_FrameGen.md` 的七引擎表 + 本节；参数表在 `docs\install.md` |

**规范术语**：

| 对象 | 唯一写法 | 不要写 |
| --- | --- | --- |
| NVIDIA DLSS 帧生成 | `DLSS-G` | `Dlss`、`DLSSG`、`DLSS G`（函数名 `DLSSG_NV`、文件名 `MEMC_DLSSG_NV.vpy`、命名空间 `vdlssg` 不在此列） |
| Intel 帧生成 | `XeSS-FG` | `XESSFG`、`XeSS FG`（命名空间 `vxessfg` 除外） |
| NVIDIA Video Frame Generation | `VFG` | `NvVFG`（脚本名 `MEMC_VFG_NV.vpy`、命名空间 `vvfg` 除外） |
| AMD FidelityFX 帧生成 | `FSR4` | `FSR 4`、`FSR-4`（首次出现可写 `AMD FSR 4`，之后用 `FSR4`） |
| Apex Neural Rendering | `ANR` | 单独用 `Apex` 指代引擎（首次出现可写 `ANR（Apex Neural Rendering）`） |
| FlyHigh Engine（wgpu） | `FlyHigh` | `flyhigh` 当显示名（代码标识 `vflyhigh`、`MEMC_FLYHIGH.vpy`、`FLYHIGH` 不在此列） |
| Lossless Scaling 帧生成 | `LSFG` | `Lossless`、`Lossless Scaling` 单独指代引擎（代码标识 `vlsfg`、`MEMC_LSFG.vpy`、`LSFG` 函数名不在此列） |
| RIFE 补帧层（vsaji） | `RIFE-AJI` | `RIFE`、`AJI` 单独指代补帧层（算子/模型名可保留原名） |
| vsaji 超分/时序层 | `AJI` | `Aji`、`AnimeJaNai` 当显示名（首次出现可写 `AJI（AnimeJaNai）`） |
| MVTools 补帧 | `MVTools` | `MVtools`、`MVT`（菜单项 `MVTools_快速` 是预设名，整体保留） |
| vs-framegen 引擎包渠道 | `DLC-vsFG` | `DLC-vsNV`、`自备引擎`、`第三方引擎`、`解锁版` |

**写法规则**：

- 预设标签固定为 `预设 <层> <引擎> <倍率>`：层用 `补帧` / `超分` / `时序` / `叠加`；
  固定倍率也写（`XeSS-FG 2×`、`FSR4 2×`），只有没有倍率概念的层才省略倍率段。
- 渠道后缀只在外置引擎包时加：vs-framegen 七引擎写 `(DLC-vsFG)`，vsaji 叠加写 `(AJI)`，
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

## Logging (global) — 摘要

完整规范见 `docs\logging.md`（改日志前读它）；`vs-fg\src` 的 `FGLOG_E/W/I/D` 映射见 `vs-fg\docs\logging.md`。
必须记住的硬约束：

- **English, ASCII only**：日志默认英文 ASCII，无中文、无 emoji、无 ANSI、无装饰标点；注释不受限；UI 文本（OSD、
  菜单、通知、`vs.Error`）不算日志，按「文案与术语」节。已有非英文行是历史债，碰到就改，不照抄。
- **一行一事件**：`[<tag>] <subject>: <key>=<value> <key>=<value>`；registered tags 见 `docs\logging.md`；
  新组件=新 tag，先加进文档/词表；歧义旧 tag `[dlssg]` `[fg]` `[free]` 不再新增。
- **严重级**：tag 后紧跟 `error:` / `warn:`；info/debug 无关键字。失败行带阶段名+状态码
  （`hr=` / `ngx=` / `win32=`），只有 "failed" 不算日志行。旧 `warning:` 碰到改 `warn:`。
- **频率**：禁止无门控逐帧日志；逐帧行须 env gate（`VDLSSG_*` / `VFG_*` / `VSGPU_*` / `PLAYKIT_*` / `AJI_*`），
  开了门控仍聚合（每 N 帧汇总）；状态变化只在发生处记一次；失败在检测的源头记，调用方不重复打。
- **Sink**：stderr 是默认且 `error:` 唯一 sink；高频诊断走 `fglog::debug_stream()`，
  `VDLSSG_LOG_FILE=<path>` 重定向到 1 MiB 文件；时间线走 `vtrace`（`VDLSSG_TRACE`，不是日志，不重复记）；
  playkit 滤镜走 mpv 日志（`playkit: ` 前缀，级别跟 `--msg-level`），不改；`vs-fg\src` 一律走 `fg_log.h`。
- **冻结行**：`playkit: ` 行是测试契约（`test\suite\lib\playkit.py` 解析），不改格式/re-tag/翻译，新行保持前缀。
- **词表**：`docs\glossary.md` 是全局词表（尚未创建）；新 tag/key 先写进词表再用。

## Release 规则

- 安装与用法只维护 `docs\install.md`，release 正文**只写这一版改了什么 + 附件清单与 sha256**，
  安装说明写一行链接过去：`https://github.com/o5-null/vs-framegen/blob/main/docs/install.md`。
  以后所有 release 都链这一份，不逐版复述目录布局、参数表、推荐装法。
- `docs\install.md` 的推荐顺序固定为：优先 **mpv-playkit-pre 懒人包**（含 `-pack-framegen` 补丁包），
  自行搭建建议用 **K7 包**（K7sfunc 的 mpv 覆盖层）+ 本仓库 release 的 `vs-plugins` 附件。
- 正文里不要再列"引擎插件组"表、不要写版本主线总结、不要写 OSD 参数桥细节（后者归 K7sfunc）。
- 构建产物（DLL、引擎包）不入库，只作为 release 附件分发。
- 附件只有一个：`vs-framegen-<版本>.zip`，含八个插件与七个引擎包；不加 `-mpv-lazy` 之类后缀，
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

## 工作目录与子项目（TODO）

这一节是所有代理的入口索引：**每个子项目的构建/使用细则写在该子项目自己的 `AGENTS.md` / `agent.md` 里**，本文件只做总览。

### 目录总览（`E:\code\dlssg-vfi\`）

| 路径 | 是什么 | 子项目构建/使用说明 |
| --- | --- | --- |
| `vs-fg\` | 帧生成插件源码（五个引擎、六个发布 DLL；`\src\build.bat` 一次编多个 DLL），产物 `\bin\`，交付归档 `\dist\` | `vs-fg\AGENTS.md` |
| `vsaji\` | AnimeJaNai (libaji) 的 VapourSynth 插件（`Rife` / `Upscale` / GPU 驻留），产物 `dist\aji\` | `vsaji\AGENTS.md` |
| `k7sfunc\` | K7sfunc fork：PLAYKIT 预设层、`FRAMEGEN_VPY`、vpy 宿主层（`src\k7sfunc\`、`mpv\portable_config\vs\MEMC_*.vpy`） | `k7sfunc\AGENTS.md` |
| `mpv-playkit\` | `mpv-playkit-pre` 打包链（基础包 + `vsdlssg` / `vs-aji` 档位包） | `mpv-playkit\AGENTS.md`（已有） |
| `mpv-src\` | **已舍弃**：主分支 mpv 源码与 msys 构建树（`build-msys`），playkit-pre 主线已不用它、改为官方 mpv 构建（见 `mpv-src\AGENTS.md`） | — |
| `vk-interop\` | 实验性 Vulkan/D3D11/D3D12 互操作工作区（interop mpv、FFmpeg PR #24316、vsxexport、R82 GPU 帧） | `vk-interop\AGENTS.md`（已有，另有 `agent.md` 指针） |
| `mpv-src\` / `ngxsdk\` / `rife\` / `rife4k\` | 只读/历史素材（`mpv-src` 已舍弃；`ngxsdk` 供 vs-fg 构建） | — |
| `test\` | 历史一次性测试脚本留档 + `test\suite` pytest 套件 | `test\AGENT.md` |
| `bench\`、`spike\`、`media\`、`tools\` | 基准 / 原型 / 媒体处理 / 杂项工具 | README 或文件头 |
| `dev\mpv\`、`vk-interop\dev\mpv-playkit-resident\` | 两份本地测试播放器（见下「两份本地播放器」） | — |
| `docs\` | 面向开发者的信息文档（按日期或主题命名）：排查/实测记录、设计决策、发布记录、`install.md`、`ROADMAP.md` 等；**查历史先搜这里**。推荐入口：`docs\dev-player.md`（两份播放器）、`docs\testing.md`（测试环境/套件/实测坑）、`docs\logging.md`（日志规范） | — |
| `SKILL\` | 工作区级 agent skill（每个 skill 一个 `<名字>\SKILL.md`，如 `SKILL\playkit-release-devmpv\SKILL.md`：发 release / 更新 dev/mpv 的流程清单）；不在 `~/.config/opencode/skills` 维护 | — |
| `k7sfunc-wiki\`、`k7sfunc-wiki-pages\`、`vs-framegen-wiki-pages\` | wiki 源与静态页输出 | `k7sfunc\AGENTS.md` |
| `repos\dist\`、`repos\.cache\` | 共享产物归档与下载缓存（多子仓库共用） | `mpv-playkit\AGENTS.md` |
| `archive\`、`ref\`、`参考插件\`、`测试数据\` | 只读参考 / 测试媒体（不要改） | — |
| `_scratch\`、`.scratch\`、`.work\`、`work\`、`obj\`、`dist\` | **临时目录**（全部 gitignore）：一次性脚本、日志、草稿、中间构建、本地归档都放这里，见「临时目录与测试统一化」 | — |

各子项目都是**独立 .git**（被根 `.gitignore` 挡住，根仓库不一起提交）；跨仓库改动分别提交。三层分工（任务状态/排期 → GitHub Projects #4；计划 → `docs\ROADMAP.md`；现状约束 → 本文件）不变。

### 记录与查记忆（`docs\`）

- **会话结果写进 `docs\`**：每完成一段有价值的工作（排查结论、根因、设计取舍、实测数字、发布/构建变化），在
  `docs\<主题>-<YYYY-MM-DD>.md` 留一份记录（主题用小写连字符，如 `seek-leak-diag-2026-12-11-night.md`、
  `vvfg-managed-memory-freeze-2026-12-12.md`）。已有同主题文件就追加/更新，不重复开新文件。
  面向用户的使用说明放 wiki，不写进 `docs\`（`docs\` 只放面向开发者的信息）。
- **查记忆先查 `docs\`**：回答「之前怎么定的」「这个问题以前排查过吗」「某参数的根因/实测数据」之类问题时，
  先 `grep`/`rg` 搜 `docs\`（标题或文件名带主题和日期），再问用户或依赖记忆摘要；
  本文件只记**现状约束**，历史过程和取舍在 `docs\` 里。`docs\ROADMAP.md` 是计划，`docs\install.md` 是安装与参数表，
  `docs\multi-repo-workspace.md` 是多仓库分工。
- 记录文件写清：目标、结论/根因（先结论后细节）、改了哪些文件（绝对路径+行号）、验证命令与结果、未决/待确认项。

### 本机调试工具（WinDbg）

本机**已安装 WinDbg**（Microsoft Store 版 `Microsoft.WinDbg` 1.2612.1001.0）；
`cdb` 不在 PATH，用全路径 `C:\Program Files\WindowsApps\Microsoft.WinDbg_1.2612.1001.0_x64__8wekyb3d8bbwe\amd64\cdb.exe`
（GUI 是 `%LOCALAPPDATA%\Microsoft\WindowsApps\WinDbgX.exe`）。`.dmp` 默认在
`%LOCALAPPDATA%\CrashDumps\`，项目转储在 `work\dump\`。用法 `cdb -z <dump> -c ".ecxr; k 30; q"`
或 `!analyze -v`。详情见 `docs\windbg-debug-tools-2026-12-15.md`。
（此条取代此前文档里「本机无 cdb / windbg」的旧说法。）

### 管理员运行 Nsight Systems / ncu（免 UAC）

本机安装了 **Nsight Systems 2026.6.1**：
`C:\Program Files\NVIDIA Corporation\Nsight Systems 2026.6.1\target-windows-x64\nsys.exe`
和 **Nsight Compute 2026.4.1**：
`C:\Program Files\NVIDIA Corporation\Nsight Compute 2026.4.1\target\windows-desktop-win7-x64\ncu.exe`
（两个都能用下面这套机制以管理员跑）。

已配置好一个**最高权限计划任务**，调用它**不需要每次弹 UAC**（2026-12-30 建立并验证）：

- 任务名：`NsightSystemsAdmin`（`RunLevel=Highest`，登录用户 `benben`，按需触发）。
- 它运行 `C:\Users\benben\AppData\Local\Temp\opencode\nsys_wrapper.ps1`：读参数文件 `nsys_args.txt`
  （首行是 exe 路径，其余行是参数），执行后输出到 `nsys_wrapper.out` / `.err`，退出码写 `nsys_wrapper.exit`。
- 用法（推荐，封装在 `C:\Users\benben\AppData\Local\Temp\opencode\nsys-admin.ps1`）：

  ```powershell
  . C:\Users\benben\AppData\Local\Temp\opencode\nsys-admin.ps1
  Invoke-NsysAdmin -Tool "<exe 全路径>" -Arguments @("profile","--trace=cuda","-o","C:\out","<被测程序>")
  ```

  或手写 `nsys_args.txt` 后 `schtasks /run /tn NsightSystemsAdmin`，再读输出文件。
- 注意：这些脚本/参数文件在 `%TEMP%\opencode\`（**不是仓库内**，任务里登记的绝对路径），临时目录被清理后需重注册。
  `nsys` 本身在非提权下也能跑；管理员权限是为 `ncu` 准备的（读 GPU 性能计数器要管理员令牌，否则报 `ERR_NVGPUCTRPERM`）。

**已验证的局限（别误判）**：以管理员身份跑 nsys **或 ncu**，`vsaji` / libaji 的 RIFE 推理 kernel 依然抓不到
（nsys、ncu 都只看到 `k_fill_plane`/`k_rife_consts`；`ncu --graph-profiling node|graph` 全量抓 20 个 kernel 也
没有一个 RIFE 推理 kernel）——libaji 用 `cuGetProcAddress` 动态取函数指针绕开了 CUPTI 的 API 钩子，
不是权限问题。详见 `docs\k7-aji-rife.md` §6.1.1。

### 构建入口速查

| 目标 | 命令 | 说明 |
| --- | --- | --- |
| vs-fg 插件（vdlssg/vxessfg/vvfg/vfsr4/vanr/vflyhigh…） | `vs-fg\src\build.bat` | MSVC x64 + CMake/Ninja 并行增量构建 + NGX SDK(`ngxsdk`) + CUDA；`VS_INCLUDE`/`VS_R82_INCLUDE`/`VCVARS` 可覆盖，默认见 `vs-fg\AGENTS.md`；`build.bat <目标>` 可只编单个目标 |
| vsaji 插件 | `vsaji\scripts\build-plugin.ps1` 或 `vsaji\src\build.bat` | 只链 `cuda.lib`；GPU 驻留需 R82 头 + nvcc + Vulkan 头（否则退回 host 帧版本） |
| mpv-playkit 包 | `mpv-playkit-build.bat [d|x|h]`（根下薄壳 → `mpv_playkit_build.py`） | `d/dev` 本地互操作构建并覆盖 `dev\mpv`（不生成压缩包）、`x/cl` 只重编本地插件 DLL |
| mpv-src（playkit 主分支） | **已舍弃**，不参与当前构建 | playkit-pre 的 mpv 改用官方 shinchiro 构建（`sources.lock.json` 的 `mpv` 组件） |
| vk-interop 全套 | `cd vk-interop; .\build.ps1 -Target list|all|engines|mpv|vsxexport|ffmpeg|vs` | 同步进 `vk-interop\dev\mpv-playkit-resident`；先关掉正在播放的 mpv |
| 测试套件 | `.venv\Scripts\python.exe -m pytest test\suite` | 全约 30 秒 |
| 测试 Python 环境 | `.venv`（vapoursynth==82，R82 核 / API 4.3） | 建法与包见下「测试环境」 |

### 两份本地播放器（避免混淆）

| 目录 | 路径 | 形态 | 属于哪条路径 |
| --- | --- | --- | --- |
| `dev\mpv\` | `E:\code\dlssg-vfi\dev\mpv` | `mpv-playkit-pre` 的 `vsdlssg` 档位包副本（`PACK_INFO.json name=vsdlssg`，shinchiro 官方 mpv 构建，无 playkit 原生滤镜） | **playkit-pre 主线 / 官方 R82 宿主**：模板链头 `VPY_GPU_CHAIN.head()` 自动上传 GPU 帧并保持整链在显存，官方宿主边界自动回读；已无 `Resident` 参数；`dev\sync.cmd` 同步 k7sfunc 工作树，`mpv-playkit-build.bat d` 整体镜像覆盖 |
| `vk-interop\dev\mpv-playkit-resident\` | `E:\code\dlssg-vfi\vk-interop\dev\mpv-playkit-resident` | 全驻留测试包（约 1.5 GB，`PACK_INFO.json name=mpv-playkit-resident`）：interop mpv（Vulkan/D3D11 互操作分支）+ 带 GPU 驻留补丁的 VapourSynth R82 + 自建 FFmpeg PR #24316 | **实验性 VK 互操作 / GPU 驻留**：只启用 DLSS-G 与 VFG 两个 vpy，GPU 帧直交给 interop mpv 的 Vulkan VO；模板同样用 `VPY_GPU_CHAIN.head()` 上传、链尾不回读；由 `vk-interop\build.ps1` 构建同步，**不打 zip**，`dist\` 保持空 |

不要把 `dev\mpv` 当成互操作包，也不要把 `vk-interop\dev\mpv-playkit-resident` 当成主线包；两者的 mpv、VS、FFmpeg 都不同。

### CPU 驻留 vs GPU 驻留 —— 具体路径对照

| 概念 | 含义 | 插件/脚本路径 | 构建产物路径 | 测试包路径 | 关键入口 |
| --- | --- | --- | --- | --- | --- |
| **CPU 路径**（playkit-pre 主线） | 输入为 CPU 帧：VS 交 CPU 帧，插件内部上传→生成→回读并打 fallback warning | `vs-fg\src\*`（含 `dlssg_gpu.cpp` 的 import/upload/readback 分支）；`k7sfunc\src\k7sfunc\mod_vpy.py`、`mod_framegen.py`；模板 `k7sfunc\mpv\portable_config\vs\MEMC_*.vpy` | `vs-fg\bin\`（`vdlssg.dll`/`vvfg.dll`/…）；`vsaji\dist\aji\` | `dev\mpv\`（`vsdlssg` 档位）；`mpv-playkit\dist\stage\` / `repos\dist\` 的 `vsdlssg` 档位包 | `FRAMEGEN_VPY(...)` / `AJI_VPY(...)`（无 `resident/stack`）；测试脚本 `test\official-mpv-longplay.ps1 -Vpy _r82_cpu_dlssg.vpy` |
| **GPU 帧路径 / VK 互操作**（实验） | 帧在显存里：VS `vnode:all`/`vnode:gpu` + GPU 帧，宿主接 GPU 帧；模板链头 `VPY_GPU_CHAIN.head()` 自动上传 | `vs-fg\src\dlssg_gpu.cpp`、`vfg_gpu.cpp`、`vfg_bridge.cpp`、`vfg_bridge_gpu.cpp`、`vsgpu_cu.cpp`（Vulkan 导出/导入分支）；`vsaji\src\aji_gpu.cpp`、`aji_vs_gpu.cpp`、`aji_gpu_kernels.cu`；`vk-interop\vs-plugin\vsxexport.c` + `vsx_ring.h`；`vk-interop\mpv-src\video\filter\vf_vapoursynth*.c`、`vf_vsgpu*.c` | `vk-interop\dev\mpv-playkit-resident\vs-plugins\vsxexport.dll` 等；`vk-interop\mpv-src\build-interop\mpv.exe`；`vs-fg\bin\` 的 GPU 分支 DLL | `vk-interop\dev\mpv-playkit-resident\`（只留 `MEMC_DLSSG_NV.vpy`/`MEMC_VFG_NV.vpy`）；另见 `vk-interop\dev\mpv-playkit-resident\portable_config\vs\` | `VPY_GPU_CHAIN.head()` + `std.GPUUpload`（链尾不手动 `GPUDownload`，由宿主边界处理）；测试脚本 `MEMC_DLSSG_NV.vpy`/`MEMC_VFG_NV.vpy`；`vk-interop\build.ps1` |

判定规则与失败形态见下文「两条路径：CPU 主线 vs VK 互操作（不要混为一谈）」——测试报告必须写明宿主、输入帧路径（CPU / GPU 链）、脚本名。

## 两条路径：CPU 主线 vs VK 互操作（不要混为一谈）

同一个 `vdlssg.dll` / `vvfg.dll` 里有**两套互不相同的进出帧方式**。改代码、跑测试、看日志、
报问题之前先确定自己在哪条路径上；两条路径的失败原因、宿主要求、验收方法都不一样，
把一条上的现象套到另一条上做结论是最常见的误判来源。

| | CPU 路径 | GPU 帧路径 / VK 互操作（GPU 常驻） |
| --- | --- | --- |
| 路径选择 | 无 `Resident` 参数：插件按输入帧是否 `gpu_resident` 自动选路；CPU 帧进 CPU 路径并打 fallback warning | 输入 GPU 帧自动走 GPU 路径；模板开头 `VPY_GPU_ENV()` 检查核心能力，`VPY_GPU_CHAIN.head()` 链头 `std.GPUUpload` 上传一次，链尾不手动回读 |
| VapourSynth 要求 | CPU 路径 API 4.2 即可（`FF_VAPOURSYNTH` 普通滤镜） | 必须 API 4.3 / VapourSynth R82（`vnode:all` 与 Vulkan GPU 帧，见 `frame_gen.cpp:220`、`dlssg_gpu.cpp:162`） |
| k7sfunc 入口 | `FRAMEGEN_VPY(...)` / `AJI_VPY(...)`（无 `resident/stack`） | 同一入口；`k7f.VPY_GPU_CHAIN(env=VPY_GPU_ENV()).head(clip, ...)` 决定是否上传，`chain.tail()` 不再回读 |
| 帧的形态 | VS 交 CPU 帧（YUV plane 指针），插件上传再生成再回读 | 帧已在显存里：`VapourSynth` 的 `VSVULKANAPI` / `VSVulkanExportedMemory` 导出的 Vulkan 资源 |
| 插件侧实现 | `vs-fg/src/dlssg_gpu.cpp`、`vfg_gpu.cpp` 的 import/上传/回读（`importFrame`/`importOutput`/`copyFrame`） | 同上文件的 Vulkan 导出导入分支（`getVulkanAPI`、`VSVulkanCoreInfo`、`addBorrow`、`VSVulkanExportedSemaphore`）；VFG 的镜像/IAT 补丁在 `vfg_bridge.cpp`、`vfg_bridge_gpu.cpp`，CU 侧辅助在 `vsgpu_cu.cpp` |
| 属性来源 | 逐帧由插件自建 `_Duration`/`_AbsoluteTime`/色彩属性 | `k7sfunc.color_carrier()` 在链头把色度属性钉到每一帧；切镜/节奏检测由 k7 的 `GPU_SCENE` / `GPU_CADENCE` 在链上跑，插件只读帧属性 |
| 宿主要求 | 任意 VS 宿主（mpv 的 `vf_vapoursynth`、python 直调） | 宿主必须能接 GPU 帧（interop mpv / `vsxexport`）；普通 `vf_vapoursynth` 会在边界隐式回读或报错 |
| 典型日志 | `GPU YUV readback: N-bit packed`、`frame: n=... up_ms=/rb_ms=` | `import HIT memId=...`、`NGX initialised (nvngx=...)`、`different GPUs` 报错 |
| 测试脚本 | `test/official-mpv-longplay.ps1 -Vpy _r82_cpu_dlssg.vpy`（及 `_r82_cpu_vfg.vpy`） | `-Vpy MEMC_DLSSG_NV.vpy` / `MEMC_VFG_NV.vpy`（模板链头自动启用 GPU 帧链） |

**判断规则**：

- 日志里没有 `import HIT` / `initializeVK` 一类字样就是 CPU 主线；插件在回读就说明是 CPU 主线。
- 只有 VK 互操作一侧会出现"GPU 选错卡"（多显卡机器上 `std.VSUpload` 选了「最强大设备」而代理在另一张卡）、
  `VSVulkanExportedMemory` 句柄生命周期、`addBorrow` 借用计数一类问题；CPU 主线不涉及这些。
- 退出时 `sm86_backend.dll` / NGX 相关的崩溃两台都有（见 `docs/vs-fg-refactor-r82-test-2026-12-12.md`
  第 4.4 节），不要据此判断是互操作泄漏。
- 报告实验结果必须写明：宿主（自编译 mpv / 官方 mpv / python）、输入帧路径（CPU / GPU 链）、脚本名。
  只说"DLSS-G 崩了"没有意义，四条组合（CPU/互操作 × 两个宿主）是完全不同的东西。

## 参数变更：重建会话，不拒绝（全局约定，2026-12-12）

会话（`NgxSession` / `SrSession` / `VfgSession` / `Fsr4Session` / `AnrSession` …）都是进程级单例，
形状与关键参数一经建立就固化。**当用户改了会改变会话形状的参数时，正确行为是拆掉旧会话、
按新参数重建，而不是报错让用户重启进程。** 这条适用于插件、k7sfunc、测试脚本三处，任何
"restart with a single X" / "only one ... per process is supported" 的报错都应该改成重建。

**会触发重建的参数**（低频，一次 `Shutdown1` + `Init`，含引擎包 ini 重写）：

- `preset`（DLSS-G 模型层级，proxy 装机时钉进 `dlssg_sm86.ini`）
- `sr`（开/关、目标尺寸、顺序）、源尺寸/目标尺寸/像素布局
- 引擎切换、`gpu=`（选卡）、`force8bit`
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

## 开发用播放器（`dev\mpv` 与 `vk-interop\dev\mpv-playkit-resident`）

两份互不相同的测试播放器，**不要混用**；详见 `docs\dev-player.md`：

- `dev\mpv\` —— playkit-pre 主线 / 官方 R82 宿主（模板链头自动上传 GPU 帧、边界自动回读；`PACK_INFO name=vsdlssg`）；更新：
  `mpv-playkit-build.bat dev vsdlssg` + `dev\sync.cmd`（先 config 后 sync）。
- `vk-interop\dev\mpv-playkit-resident\` —— 实验性 VK 互操作 / GPU 驻留（interop mpv 直收 GPU 帧，仅
  `MEMC_DLSSG_NV`/`MEMC_VFG_NV`、不打 zip）；更新：`vk-interop\build.ps1`，见 `vk-interop\AGENTS.md`。
- 对照表与两份包各自的内容/刷新方式见 `docs\dev-player.md`（或根目录表「两份本地播放器」「CPU 驻留 vs GPU 驻留」）。

## 测试环境与测试套件

- Python/VapourSynth 环境、`test\suite` 详细内容（层级表、吞吐、`vo=image` 与真实显示截图、测试数据、
  临时目录与测试统一化、mpv+VS 实测坑）见 `docs\testing.md`；硬约束只有两条：
  **`test\suite` 是唯一自动化测试入口（新验证先扩现有用例，不另起套件）**；
  一次性脚本放临时目录（`work\` / `.work\` / `.scratch\`），
  历史 `test\*.py` 只读留档；默认样片 `测试数据\test.mp4`（`VFI_VIDEO` 可覆盖）。
- 环境速记：`.venv`（vapoursynth==82，R82 核；R74 环境已删除）；跑法
  `.venv\Scripts\python.exe -m pytest test\suite`（约 30 秒）。
- 性能/吞吐/质量/准确度/基准/分析统一框架：`python bench\vfi.py`（`inventory|throughput|quality|accuracy|analysis|benchmark|batch`，
  用法与口径见 `bench\VFI_BENCH.md`）；`test\suite` 仍是正确性门禁，不替代它。
- **各版本性能数据统一记在 `docs\vs-framegen-perf-history.md`**（版本总览 + 每个版本的测试条件/DLL
  SHA-256/稳态吞吐/原始结果目录 + 下次发版更新流程）；每次发版或性能提交后必须追加，不在别处另起台账。
  批量 A/B 对比用 `python bench\vfi.py batch --plan bench\plans\<计划>.json`（内置 `vfg-release-ab.json` /
  `vfg-mpv-dev-cadence.json` / `smoke-ab.json`，支持 `--var` 覆盖、`--dry-run`，子运行在 `runs/<label>/`，
  自动生成 `artifacts/compare.md`）；单跑可用 `throughput --plugins-dir <旧DLL目录> --repeat N --env KEY=VALUE`
  换 DLL/注入环境变量（如 `VVFG_CADENCE=0`、`VFG_MODE=1`），不要另写一次性批量 PowerShell。
- **性能对比：100ms 采样记录全过程（预热 + 稳态）**：理论吞吐与 mpv 实际吞吐都每 100ms 记录一次累计输出帧数，
  完整采样落 `raw/*_samples.{csv,tsv}`，再统一按「相邻 1s 窗帧率差 ≤8%」判稳态起点，同时报告
  `warmup_s/warmup_frames/steady_out_fps/steady_src_fps/overall_out_fps`；对比前核对采样时长/预热口径。
  `throughput --mode theory` 默认 `--steady-seconds 20`（vvfg 走 `steady_bench.py` 长跑；`0` 走 `perf_ab.py` 固定 `--frames` 短跑，
  两条路径都带 100ms 采样；`perf_ab` 自身仍单列 `first_ms` 并预热 `2*multi` 帧后计 `out_fps`）；
  `gpu_xfer_4k` 先 `get_frame(0)` 加 `warm` 帧预热（当前仅 1 帧）；
  `throughput --mode mpv` 默认 `--method lua`（探针每 100ms 采样，默认跑 `--mpv-seconds 20` 秒，自适应稳定窗口
  ≥1 s、连续两个 1 s 窗口帧率差 ≤8%、最长等 12 s）；`--method wall` 用「只跑 warm 帧」与
  「跑 warm+meas 帧」两进程墙钟差（不产 100ms 采样，兼容保留）。
  `quality` / `accuracy` 只比画质或哈希，不断言吞吐；`analysis gpu-sample` 不自动跳启动段，
  包装短命令时须由被包裹命令自行预热（`threadwatch` 有 `--warmup`，默认 2 s）。

## Python 环境与包管理（uv）

本仓库的虚拟环境与软件包管理一律用 **uv**（`uv venv` / `uv pip install --python …` / `uv run`），
不要用 `python -m venv`、裸 `pip`、conda 或借用其它项目的 venv；`uv` 已在 PATH（`C:\software\Python312\Scripts\uv.EXE`）。
新建的环境目录统一叫 `.venv`（或实验用 `.venv*`），都在 .gitignore 里。

## 性能与瓶颈分析（Nsight Systems / nsys）

子代理做性能/瓶颈测试前先读专用指南：**`test\perf-testing-agent.md`**（vfi.py 统一入口与 batch 计划、
perf_ab 端到端、4K5x 标准命令、按对统计与哈希比对、GPU 采样、nsys `--trace=cuda` 采集/导出/判读、回报格式全部在里面）。

硬约束：端到端吞吐只以 `vk-interop\test\perf_ab.py`（固定帧短跑）与 `bench\vfi_bench\workers\steady_bench.py`
（vvfg 定长采样长跑）为准，两者都按 100ms 记录累计输出帧数；帧时间/帧率以不挂 nsys 的运行为准（nsys 有插桩开销）；
中文素材路径先做 ASCII 硬链接；**测试结束只停本次启动的进程，严禁全局 kill mpv**；不自动提交/推送/部署。
