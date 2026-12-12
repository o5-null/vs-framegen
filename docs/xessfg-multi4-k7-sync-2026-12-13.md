# XeSS-FG 倍率放开到 4× — k7 与文档同步（2026-12-13）

## 结论

三条本地提交（均未 push）：

| 仓库 | commit | 内容 |
|---|---|---|
| 根（vs-framegen） | `fcd137e` | `vs-fg/src/ngx_engine.cpp` 补 0.4.3-bugfix2 INI 键位注释 |
| `k7sfunc` | `554a302` | XeSS-FG 倍率 2→4 | 
| `k7sfunc-wiki` | `682408c` | 文档倍率上限 2×→4× |

## 依据

- 引擎自身能力是上限的唯一来源：`vs-fg/src/fg_types.h:42 engineMaxMulti`，
  `Engine::Xess → return 4;  // MaxGeneratedFrames=3`；`vs-fg/src/fg_create.cpp:440`
  用 `maxMulti = engineMaxMulti(engine)` 钳制，越界报
  `"multi must be between 2 and 4 for the xess engine"`。
- 旧的 2× 限制来自 sm_86 上 3×/4× 的 `0xe0d55001` 引擎自杀，该崩溃已由
  vs-framegen 新桥修复（`fg_create.cpp validateMulti` 注释口径）。
- 顺带确认：AGENT.md 的「高级超分」改造在 vs-fg 已有 —— `cfa49a7` 引入
  `Config::srOrder = 1`（默认先补帧再超分）与 `Config::sharpness`（`fg_types.h:224` 附近），
  k7 侧对应 `d40a2da` / `4387dfc` / `e5cd00e` / `e238551`。

## k7sfunc（554a302）

按 AGENT.md「新增或改名引擎时的同步清单」对齐四处（只有倍率面变化，无改名）：

- `src/k7sfunc/mod_framegen.py`：`FRAMEGEN_ENGINES["vxessfg"]["multi"] = [2, 3, 4]`，
  `DLSSG_NV(multi: typing.Literal[2, 3, 4] = 2)` 字面量同步。
- `mpv/portable_config/scripts/k7f_multi.lua:92`：`ENGINE_MAX['MEMC_XESSFG_NV.vpy'] = 4`；
  `:257` `engineMax()` 里 `fg == 'vxessfg'` 返回 4（FSR4 仍是 2）。
- `mpv/portable_config/scripts/k7f_menu.lua`（仓库内文件名 `k7f_vpypar.lua`，显示名 k7f_menu）：
  `ENGINES.xessfg.multi = { 2, 3, 4 }`，`default_multi = '2'` 不变。
- `mpv/portable_config/vs/MEMC_XESSFG_NV.vpy`：头注释与 `multi` 说明改成 2..4。

## k7sfunc-wiki（682408c）

- `4_FrameGen.md`：引擎表 `vxessfg.dll` → `2×–4×（引擎上限 4×）`；脚本表 `MEMC_XESSFG_NV.vpy` 倍率 `2` → `2-4`。
- `3_K7sfunc.md`：XeSS-FG 段落「倍率被限制为 2×」→「上限为 4×」；`multi` 参数表说明同步。
- `4_FrameGen_基准与FAQ.md`：4× 数据注记、`max_generated_frames_unsupported`、
  `0xe0d55001` 三处的「只放行 2×」口径改为 4×，并注明旧崩溃已修。

## 验证

- `python -c ast.parse` 通过：`mod_framegen.py`、`MEMC_XESSFG_NV.vpy`。
- `vs-fg/bin/*.dll` 时间戳 2026-12-13 00:07–00:08，晚于 `fg_types.h`（00:04）与
  `ngx_engine.cpp`（00:06），即本批改动已编进；本次只动注释与下游脚本/文档，未重编。
- 交叉一致：`engineMaxMulti(Xess)=4` ↔ `mod_framegen [2,3,4]` ↔ `k7f_multi 4` ↔ wiki `2×–4×`。
- 残留自查（wiki）：`git grep -E "只放行 2×|倍率被限制为|更高倍率会崩"` 无命中。

## 未做 / 待办

- 根仓库 `mpv-playkit`（`manifests/config.yml:44` 的 `XeSS-FG 2× (DLC-vsFG)` 菜单 label）与
  `components.yml`/`config.yml` 的 shinchiro 官方 mpv 迁移改动**未触碰**，属于用户当前另一条在途工作线；
  label 需再生成菜单后才会变成 `XeSS-FG 2-4×`。
- 未 push（按既有约定只做本地 commit）。
