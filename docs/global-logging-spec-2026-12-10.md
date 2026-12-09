# 全局日志规范写入 AGENT.md（2026-12-10）

## 需求

- 在 `AGENT.md` 里写一份全局日志信息规范：信息输出简洁、能有效反映信息、**全英文**。
- 回答：之前是不是已经有一份全局日志规范文档。
- 在文档里说明：需要创建一个词表文件，规范全局项目用词。

## 核查结论：之前没有全局日志规范文档

- `git log --all --name-only` / `--diff-filter=D` 过滤 `log|gloss|term|术语|词表|日志` 类文件名，
  **历史与现状都没有**独立的全局日志规范或词表文件（从未被删除或改名）。
- 此前只有**局部**日志规则，都挂在 playkit 上：
  - `docs\playkit-packaging-2026-11-28.md` 的「日志契约（打包冒烟按此断言）」；
  - `docs\playkit-rewrite-design-2026-11-28.md` §5.7「pk_diag_contract 的日志口径（保持测试兼容）」、§8.3「日志字符串稳定性」。
- 术语侧只有根 `AGENT.md` 的 `## 文案与术语（全局）`（用户可见文本的单一来源），没有日志用词表。
- 代理指令文件清单（均无日志规范章节）：根 `AGENT.md`、`mpv-playkit\AGENTS.md`、`test\AGENT.md`、
  `vsaji\AGENTS.md`、`vk-interop\AGENTS.md`、`vk-interop\agent.md`、`mpv-playkit\docs\agent.md`。
  根目录 `agent.md` 与 `AGENT.md` 是同一文件（`os.path.samefile` 为真，git 只跟踪 `AGENT.md`）。

## 落地：`AGENT.md` 的 `## Logging (global)`（第 71-182 行，整节纯 ASCII）

| 小节 | 内容 |
| --- | --- |
| 开头 | 一行日志只回答读者真正会问的一个问题；范围覆盖 `vs-dlssg\src`、`vsaji\src`、`mpv-src\video\filter`、k7sfunc Python、全部 bench/test/tool 脚本 |
| 历史说明 | 明写"此前不存在全局日志规范"，指向上述两份 playkit 局部契约；两者不冲突时以本节为准 |
| Language | 日志输出默认全英文、纯 ASCII（无中文/emoji/ANSI 颜色/装饰标点）；OSD、菜单、通知、对话框、给用户看的 `vs.Error` 文本不算日志，走术语节；存量非英文日志行是遗留债，碰到再改、不得模仿 |
| Line shape | `[<tag>] <subject>: <key>=<value> ...`；标签 = 读者会归咎的组件；`error:` / `warn:` 关键字，info/debug 无关键字；键小写、`=` 两侧无空格；单位固定（`ms` 两位小数、≥100 ms 的粗总量可整数、`MiB`、`WxH`）；状态码一码一键（`hr=` / `ngx=` / `win32=`），失败行必须带阶段名与码；`"failed"` 单独不构成日志行 |
| Levels | 四级表：`error:`（阶段+码+对象标识，只走 stderr，永不限速）/ `warn:`（降级继续）/ info（生命周期转换，每转换一次）/ debug（逐帧，必须开关+聚合+文件 sink） |
| Frequency | 禁止无开关的逐帧日志；聚合预算参照 `k7sfunc\src\k7sfunc\_vpy_debug.py`（突发 90 帧、之后每 30 帧、每 240 帧一次汇总）；状态变化只记一次；只在故障源头记一次 |
| Sinks | stderr 默认且是 `error:` 唯一 sink；高频诊断走 `fglog::debug_stream()`（`VDLSSG_LOG_FILE`，1 MiB 缓冲）；线程时间线走 `vtrace`（`VDLSSG_TRACE`，JSONL，命名管道 `\\.\pipe\mpv_threadwatch`），trace 不重复成日志行；playkit 过滤器走 mpv（`mp_err`/`mp_warn`/`mp_info`/`mp_verbose` + `playkit: ` 前缀），不要改成 stderr |
| Frozen lines | `test\suite\lib\playkit.py` 的 `SKIP_MARKERS`、`_LUMA_RE`、`_CHROMA_RE`、`_CS_RE`、`_COLOURS_RE`、`_PAIR_RE`、`_NEWSTREAM_RE`、`_HASH_RE` 匹配 `playkit: ` 行，不得改格式、改标签或翻译 |
| Vocabulary file (required) | 要求创建 `docs\glossary.md`（**目前不存在**）作为全工作区唯一词表：每词条含唯一写法、禁用写法、出现位置（日志标签 / 日志键 / 显示名 / 菜单标签 / 文档）；日志标签与键必须先入词表再用；显示名仍以术语节为准、词表只做登记；文件建成前，以术语节 + 本节标签表为准 |
| 自检 | 4 条 `git grep` 命令（见下） |

## 登记的标签与依据（实测频次）

`[vdlssg]`48、`[vvfg]`29、`[vfsr4]`13、`[spike]`12、`[k7sfunc]`12、`[vdlssg sr]`7、`[vanrvk]`3、
`[vsgpu]`3、`[vsaji]`3、`[vanr]`1、`[aji-profile/plugin]`1、`[vpy]`2、`[playkit]`3、`[vpy-debug]`。
`[aji-profile/trt]` 源码内 0 命中（仅见于 `vsaji\.deps\engine\src\aji_trt.cpp` 与 `docs\k7-aji-rife-1080p.md`），
按"新组件一个标签"预留登记。

禁止新增的歧义遗留标签共 7 行：`vs-dlssg\src\dlssg_gpu.cpp:268,278`（`[dlssg]`）、
`vs-dlssg\src\frame_gen.cpp:173`（`[fg]`）、`vs-dlssg\src\fg_filter.cpp:453,455,458,460`（`[free]`，由
`VDLSSG_TRACE_FREE` 控制）。`[spike]` 只属于 `spike_nvof.cpp`（`build_spike.bat` 单独编成
`nvof_spike.exe`，不进发布 DLL）。

环境开关按前缀归类登记（`VDLSSG_*` / `VFG_*` / `VSGPU_*` / `PLAYKIT_*` / `AJI_*` 等），新增开关要在本节登记。

## 自检命令与实测

```bash
git grep -n -E "\[(dlssg|fg|free)\]" -- vs-dlssg/src     # 遗留标签 7 行，不得新增
git grep -n -E "fprintf\(stderr" -- vs-dlssg/src        # 131 处，每处须为 error/warn 或有开关的一次性行
git grep -n -P "(fprintf|snprintf|vsnprintf|printf)\(.*[^\x00-\x7F]" -- "vs-dlssg/src/*.cpp" "vs-dlssg/src/*.h" "vsaji/src/*.cpp" "vsaji/src/*.h"   # 期望 0
git grep -n -P "(print\(|mp\.msg\.[a-z]+\().*[^\x00-\x7F]" -- "*.py" "*.lua"   # 遗留非英文日志行 90 处，碰到再改
```

实测结果与预期一致：7 / 131 / 0 / 90。注意这四条要在 PowerShell 或 bash 里跑，**cmd.exe 的引号处理会让
前两条静默返回 0 命中**（已实测：`cmd /c` 下四条全部 rc=1、hits=0）。

## 未完成 / 待决

- `docs\glossary.md` **尚未创建**：本次只按需求在 `AGENT.md` 里说明"需要创建词表文件规范全局用词"，
  没有自作主张建文件。
- 存量 90 处 Python/Lua 非英文日志行按"碰到再改"处理，不做批量清洗。
