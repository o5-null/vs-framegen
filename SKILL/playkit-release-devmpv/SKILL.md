---
name: playkit-release-devmpv
description: 在 E:\code\dlssg-vfi 工作区发布 mpv-playkit / k7sfunc / vs-framegen / vsaji 的 release，更新本地测试播放器 dev\mpv（playkit-pre 主线 CPU 驻留包），并分清与实验性 GPU 驻留包 vk-interop\dev\mpv-playkit-resident 的区别。触发词："发 release"、"发布"、"更新 dev/mpv"、"dev/mpv 更新"、"发布播放器包"、"playkit 发版"、"更新测试包"。
---

# playkit 发布与 dev/mpv 更新

工作区根：`E:\code\dlssg-vfi`（各子项目是独立 .git，跨仓库改动分别提交）。
先读根 `E:\code\dlssg-vfi\AGENT.md` 的「工作目录与子项目」「Release 规则」「发布流程（跨仓库）」
「两份本地播放器」「CPU 驻留 vs GPU 驻留」。本 skill 是把那些规则落成可执行步骤的清单。

## 0. 先分清两份本地包（不要混）

| 包 | 路径 | 形态 | 更新方式 |
|---|---|---|---|
| playkit-pre 主线 / **CPU 驻留** | `E:\code\dlssg-vfi\dev\mpv` | `mpv-playkit-pre` 的 `vsdlssg` 档位包副本（`PACK_INFO.json name=vsdlssg`）；官方 shinchiro mpv 构建；`Resident=0` 默认 | `mpv-playkit-build.bat d vsdlssg --no-archive`，随后 `dev\sync.cmd`（见 §2） |
| 实验性 VK 互操作 / **GPU 驻留** | `E:\code\dlssg-vfi\vk-interop\dev\mpv-playkit-resident` | interop mpv（Vulkan/D3D11 互操作分支）+ 带 GPU 驻留补丁的 VS R82 + 自建 FFmpeg PR #24316；`PACK_INFO.json name=mpv-playkit-resident`；只 `MEMC_DLSSG_NV.vpy` / `MEMC_VFG_NV.vpy`，默认 `Resident=2` | `cd vk-interop; .\build.ps1`（默认 mpv）/ `-Target all`；**不打 zip**，`vk-interop\dist\` 保持空 |

不要把 `dev\mpv` 当成互操作包；改 GPU 驻留代码/模板走 `vk-interop`，不要往 `dev\mpv` 覆盖。

## 1. 发布 release（跨仓库）

按根 `AGENT.md`「发布流程（跨仓库）」的顺序，逐步执行：

1. **找上次 release**：在各仓库 `gh release list -R o5-null/<repo>` / `git -C <repo> tag --sort=-creatordate | head` 记下 tag 与 commit；
   再逐个仓库/上游列 `git log --oneline <上次commit>..HEAD`：本仓库（根 vs-fg + k7sfunc、mpv-playkit、vsaji 都要看）
   以及引用的上游仓库（vs-framegen 引擎包、k7sfunc fork、shinchiro mpv、shaders 同步等）。只列本仓库提交不够。
2. **正文照上一版版式**（先 `gh release view <上一版tag> -R o5-null/<repo> --json body` 取上一版正文对照）：
   标题 `# <项目> <版本> (<短提交>)`；开头两包/附件互斥与内容表；附件体积表；sha256 代码块；
   `## 本次更新`；`## 已知问题`；末尾构建来源；末尾一行“安装与用法见 `docs/install.md`”链接。
   新增功能/性能优化排前面，bug 修复放最后；安装步骤与参数表不逐版复述。
3. **正文必须包含自上次 release 以来的全部变化，尤其是上游更改**：
   - 先按仓库列提交数（如“`v0.4.1..7b8aa23`，vs-fg 内 1 个提交”），再写用户能感知的变化。
   - 本仓库只钉了版本/锁文件的提交（如 `build(lock): 重钉 vs-framegen 0.4.2`、k7sfunc 升级、mpv 构建切换、
     `chore: 同步上游 shaders`）也要把**上游那个版本实际修了什么**写进正文（引用上游 release notes 的关键条目，
     如“引擎包升到 vs-framegen 0.4.2：源帧引用泄漏修复……”，参照上一版 release 里“引擎包升到 …”那一节）。
   - 不要把 `gh release create --generate-notes` 自动生成的一行 `**Full Changelog**: …` 当正式正文；
     自动生成的只当核对清单，正文要手写（`--notes-file` 或用 `gh release edit --notes-file` 补写）。
   - 对比链接可以保留，但不能替代正文内容。
4. **附件改名**：产物改成 `<项目>-<版本>-windows-x64-<包>.7z`（vs-framegen 的附件是
   `vs-framegen-<版本>.zip`，含六个插件与五个引擎包，引擎包与 DLL 同级），重算体积与 sha256 回填正文；
   不要上传带 `localmpv2` / `dev` / 日期戳的构建名。
5. **提交和标签先落地**：要发的仓库先 push，tag 指向已推送提交；正文不保留"本地提交/尚未推送"。
   `vs-framegen` 的 tag 与附件必须同一版本。
6. **发布**：`gh release create <tag> --title ... --notes-file ... --draft`，上传附件后
   `gh release edit <tag> --draft=false`；发布后 `gh release view <tag>` 核对资产名、体积、sha256。
   若正文是 `--generate-notes` 自动出的（只有 Full Changelog 一行），发布后按第 2–3 步补写正文
   （`gh release edit <tag> --notes-file <file>`），并重新 `gh release view` 确认。
7. **issue 收尾**：正文写关联 issue；发布后关闭并评论说明对应提交与验证。没有 issue 的仓库不要为发版强行开。

注意：mpv-playkit-pre 的 release 由 `.github/workflows/release.yml` 手动触发（Actions 页面或
`gh workflow run release.yml -R o5-null/mpv-playkit-pre -f tag=pre-<VERSION>-<短提交>`），它会出 7z 并创建
release + tag，`--notes` 走 `--generate-notes`；因此触发后必须按第 2–3 步用 `gh release edit --notes-file`
把正文补成完整发布说明（含引擎包/上游更改）。只做本地 commit，不自动 push 到 GitHub（除非用户明确要求）。

## 2. 更新 `dev\mpv`（playkit-pre 主线 / CPU 驻留）

`dev\mpv` 是 `vsdlssg` 档位包副本，**不进 git**（`.gitignore` 用 `/dev/*` 挡掉，只保留 `dev\sync.cmd`），
随时可删可重建。构建期间先关掉 `dev\mpv\mpv.exe`（被占用会直接报错；镜像语义会删残留文件）。

### 改动来源不同步骤不同

1. **k7sfunc 工作树改动**（`k7sfunc\src\k7sfunc\`、`k7sfunc\mpv\portable_config\vs\MEMC_*.vpy`、
   `k7f_*.lua`、`script-opts\*.conf`）：跑 `E:\code\dlssg-vfi\dev\sync.cmd`。
   `src\k7sfunc` 走 `/MIR`（删掉的模块会消失），`__pycache__` 不复制。
2. **mpv-playkit 配置清单改动**（`manifests\config.yml` / `build\config.py`）：先在 `mpv-playkit\`
   目录重算标记区，**然后**再跑 `dev\sync.cmd`（否则 `k7f_*.lua` 被基准版本盖回去）：
   ```
   cd E:\code\dlssg-vfi\mpv-playkit
   python -m build config --stage E:\code\dlssg-vfi\dev\mpv --pack vsdlssg
   ```
3. **换 mpv / VS 插件 / 引擎包 / 整个包重装配**：只能重新装配：
   ```
   cd E:\code\dlssg-vfi
   mpv-playkit-build.bat d vsdlssg --no-archive      :: 装配结果镜像覆盖 dev\mpv
   mpv-playkit-build.bat x                            :: 只跑 cl 重编 vs-fg + vsaji DLL，不装配
   ```
   （`d` 等价 `dev`，`x` 等价 `cl`，只重编本地插件 DLL 就退出，等价 `build_dev.py --local-dlls-only`；
   `mpv-playkit-build.bat` 是根下薄壳，真逻辑在 `mpv_playkit_build.py`，用 uv 跑。）
   从历史归档重建：`robocopy repos\dist\mpv-playkit-pre-<版本>-windows-x64-vsdlssg dev\mpv /MIR`。
4. **帧生成插件 DLL 改动**（`vs-fg\src\build.bat` 产物在 `vs-fg\bin\`）：`d` 重新装配会从 stage 取；
   若只是临时验证可手动把 `vs-fg\bin\v*.dll` 拷进 `dev\mpv\vs-plugins\`；改引擎包同样手动拷。
   也可以先 `mpv-playkit-build.bat x` 只确认 cl 编得过，再 `d` 出包。
   注意 `build_dev.py` 的本地插件源码路径必须是 `vs-fg`（旧名 `vs-dlssg` 已在 54c4357 改名，
   留旧路径会让重编被静默跳过、包里混进旧 DLL）。
   插件必须显式 `LoadPlugin`，不要让 `VAPOURSYNTH_EXTRA_PLUGIN_PATH` autoload（会 AV）。

### 验证

- 命令行用 `dev\mpv\mpv.com`（有控制台输出）；真实播放验证需要可见窗口（不要只无头）。
- 运行期状态在 `dev\mpv\portable_config\_cache\`：`k7f_vpypar.json`（按引擎分桶）、`k7f_multi.json`、
  `<脚本名>.k7f.json` 报告。
- VS 脚本失败是静默降级（mpv 退出码仍 0）：查 `[k7sfunc] ✗ … 初始化失败` 错误块与 `<脚本>.k7f.json`
  的 `ok:false`，以及 `[vdlssg] error:` / `[vsaji] error:`；mpv 侧看 `Script evaluation failed` /
  `Disabling filter`。
- 测试期间不要抢焦点/占窗口：纯解码 `--vo=null`；需 VO 用 `--focus-on=never --geometry=4000:3000 --no-border`；
  不要对 Vulkan 测试加 `--window-minimized=yes`。

## 3. 更新 GPU 驻留实验包（`vk-interop\dev\mpv-playkit-resident`）

- `cd E:\code\dlssg-vfi\vk-interop; .\build.ps1 -Target list` 检查工具链；
  `.\build.ps1`（默认 mpv）→ 同步 mpv.exe/mpv.com/libmpv-2.dll；`-Target engines` 重建
  vs-fg 引擎并同步进 `vs-plugins\`；`-Target all` 全量（mpv+vsxexport+引擎）；`-NoSync` 只编译；
  跑之前先关掉正在播放的 mpv。
- **不打 zip**；`dist\` 保持空。GPU 路径测试不能用编码模式（`--o=xxx.mkv` 没 VO 滤镜不跑）——
  用 `--start=1.0 --pause` + `test\shot_pause.lua` 截图对比；严格模式 `vsgpu=zero-copy=2` 证明没回退。
- 硬约束（导出的 VkImage 用 OPTIMAL、独占内存、timeline semaphore、AVVkFrame 契约等）见
  `vk-interop\AGENTS.md` §3 与 `docs\GPU-SLOT-PIPELINE.md` 的 I1–I9 不变量。

## 4. 测试套件（通用）

- `.venv\Scripts\python.exe -m pytest test\suite`（全套约 30 秒，或 `-m "not slow"`）。
- 环境与坑见根 `AGENT.md`「测试环境」「测试套件」「mpv + VapourSynth 实测坑」与 `test\AGENT.md`。
