# agent 文档与 release/dev-mpv skill（2026-12-15）

## 目标

用一份清晰的入口文档让代理立刻分清工作区里的子项目、构建入口、以及 **CPU 驻留（playkit-pre 主线）**
与 **GPU 驻留（VK 互操作）** 各自的路径；并为每个子项目补 `AGENTS.md`，再加一个 skill 覆盖
"发 release" 与 "更新 dev/mpv" 两套高频流程。

## 改动清单

### 根 `AGENT.md`

- 新增「工作目录与子项目」：目录总览表（子项目 + 对应 `AGENTS.md` 指针）、构建入口速查、
  **两份本地播放器**对照表、**CPU 驻留 vs GPU 驻留 —— 具体路径对照**（插件/脚本路径、产物路径、
  测试包路径、关键入口）。
- 重写「开发用播放器（`dev\mpv`）」为「`dev\mpv` 与 `vk-interop\dev\mpv-playkit-resident`」，
  明确前者是 playkit-pre 主线 CPU 包（`PACK_INFO.json name=vsdlssg`、`Resident=0`），
  后者是实验性 GPU 驻留包（`name=mpv-playkit-resident`、`Resident=2`、只两个 vpy、不打 zip）。
- 修正 `mpv-src` 的旧描述：**已舍弃**，playkit-pre 主线改用官方 shinchiro mpv 构建
  （`sources.lock.json` 的 `mpv` 组件 `track: true`），`manifests/config.yml` 的 `native.entries: []`。

### 子项目 `AGENTS.md`

| 文件 | 状态 | 要点 |
| --- | --- | --- |
| `vs-fg\AGENTS.md` | 新建 | 布局、`src\build.bat` 默认路径与 GPU 分支判定、两条帧路径、同步到两份测试包 |
| `vsaji\AGENTS.md` | 保留原内容 + 追加「目录与两条帧路径」 | 原 7143 字节约束未改；补产物/构建入口/GPU 驻留文件 |
| `k7sfunc\AGENTS.md` | 新建 | 模板路径、`dev\sync.cmd` 同步、CPU/GPU 模板区别、同步清单、测试 |
| `mpv-src\AGENTS.md` | 新建（已改为"已舍弃"说明） | 不再作为构建来源；与 `vk-interop\mpv-src` 是两棵树 |
| `mpv-playkit\AGENTS.md` | 保留原内容 + 追加「mpv 来源与原生滤镜」 | mpv=官方 shinchiro 构建；原生滤镜关闭；`dev\mpv` 的更新归属 |
| `mpv-playkit\docs\BUILD.md` | 修正 | "为什么 fork" 段与「换版本/本地构建」段改为官方构建，`fork` 仅退路 |
| `vk-interop\AGENTS.md` | 保留原内容 + 顶部追加「路径速查」 | resident 包路径、`build.ps1`、以及"不要与 `dev\mpv` 混用" |

### skill

`E:\code\dlssg-vfi\SKILL\playkit-release-devmpv\SKILL.md`

- 触发词：发 release / 更新 dev/mpv / 更新测试包 等。
- §0 先分清两份本地包；§1 release 发布七步（按根 AGENT「发布流程（跨仓库）」）；
  §2 更新 `dev\mpv`（按改动来源分 4 种：k7sfunc `dev\sync.cmd`、config 清单、重新装配 `mpv-playkit-build.bat d`、
  手拷 DLL）；§3 GPU 驻留包（`vk-interop\build.ps1`）；§4 测试套件。

## 事实依据

- `dev\mpv\PACK_INFO.json`：`name=vsdlssg`、`version=2026.11.28-dev-…`。
- `vk-interop\dev\mpv-playkit-resident\PACK_INFO.json`：`name=mpv-playkit-resident`、`version=2026.12.09-dev`、
  `Resident=2` 默认、仅 DLSS-G/VFG 两个 vpy。
- `mpv-playkit\sources.lock.json`：`mpv` 组件 URL 指向 `shinchiro/mpv-winbuild-cmake` 的 release，
  `track: true`；`mpv-playkit\manifests\config.yml` 的 `native.entries: []`（附注释：切回自维护 mpv 才恢复）。
- `mpv-playkit\build_dev.py`：mpv 默认官方构建（cache/official），`--mpv-source fork` 仅退路。

## 未做/待确认

- 未提交任何 git（按用户约定，只做本地修改；未 push）。根仓库与各子仓库的改动均为工作区修改。
- `mpv-playkit\docs\BUILD.md` 深处仍有零星旧"自维护 mpv"措辞（如 `mpv-src` 扫描字符串），
  已不影响主线判断；如要彻底清理可后续再全量核对。
