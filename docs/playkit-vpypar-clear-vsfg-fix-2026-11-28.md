# k7f_vpypar 清空无效 / VS 补帧静默失效 修复记录（2026-11-28）

用户反馈（原文）：「k7 出现许多问题，比如清空对 aji 系无效，vsfg 出现问题无法使用，但是 log 里面也没有报错」。
实测环境：`mpv-playkit/dist/stage/mpv-playkit-pre-2026.11.28-e2315c5-windows-x64-vs-aji`（k7sfunc 1.9.0+pre.13）。

## 一、根因（同一处：`k7f_vpypar.lua` 的 `vf` 观察器）

`mp.observe_property('vf', 'none', ...)` 在旧代码里做两件事：

1. 链上没有叠加脚本时调用 `refresh_present()`，按**落盘**的 `__stack` 状态回填 `present`；
2. 之后用 `local dirty = legacy > 0 or chain_stages ~= stages` 判断要不要
   `add_timeout(0.05, apply(true))`。

由此产生三个用户可见症状：

| 症状 | 机制 |
| --- | --- |
| 「VS 滤镜 > 清空」对 aji 无效 | `vf clr ""` 清掉链后，落盘叠加状态仍是 `stages=fu...`，观察器判定 `chain_stages('') ~= stages('f')` → 0.05s 后 `apply` 把 `MIX_AJI.vpy` 重新加回链上 |
| 先点 aji 预设、再点 Dlss/VFG/FSR4 等单层预设，被覆盖回叠加层 | 单层预设直接 `vf set` 上链，`legacy > 0` 触发 dirty，`apply` 按叠加状态整链重建 |
| VS 补帧（dlssg/xessfg/vfg/fsr4）「无法使用但日志没报错」 | 单层补帧脚本上链后同样触发 dirty，`apply` 重建时把整条链替换成空链，日志里只有一条 `Set property: vf=[{"name":"format",...}]`，没有 error，仍照常输出源帧 |

第三条是最隐蔽的：mpv 退出码 0、有输出帧、无 `Disabling filter`，只能靠「最后一条 `vf` 记录里还有没有 vapoursynth」才能发现。

另外 `apply()` 在没有叠加层时也会走整链重建，导致「播放中动一下面板参数（倍数/阈值）就把单层滤镜删掉」。

## 二、改动

### k7sfunc `c6b6d46`（版本 1.9.0+pre.14，amend 后为 `29d9bd0`）

`mpv/portable_config/scripts/k7f_vpypar.lua`：

- 新增 `present_from_chain(found)`：链上没有 `MIX_AJI` 时 `present` 以链上的单层脚本为准，不再用落盘叠加状态。
- 观察器 else 分支：`present_from_chain(found)`；仅当 `mp.get_time() - last_set_at > SET_SWITCH_WINDOW`（3s）时才把叠加桶归零并 `save_state()`。
  - 3 秒窗口的原因：aji 预设命令首句是 `vf set ""`，其属性回调可能晚于后续 `set stages ...` 消息到达，窗口内不能当成「用户清空了」。
- `dirty` 改为 `stack_entry ~= nil and chain_stages ~= stages`，framegen 比较也只在 dirty 时进行；链上只有单层脚本（或已空）时一律以链为准。
- `apply(silent)` 顶部先 `scan_chain()` 找叠加条目，`stages == '' and not stack_entry` 时只 `present_from_chain` + `save_state()` 并早退（提示「参数已保存（未启用叠加层，链保持原样）」）。
- 新增 `last_set_at`/`SET_SWITCH_WINDOW`，`set` 消息首行记时；新增 `reset` 脚本消息：叠加三层归零 + `present = {}` + `save_state()` + `refresh_stats()`。

### mpv-playkit `6c0570f`

- `portable_config/menu.conf`：`清空 (&C)\tvf clr ""; script-message-to k7f_vpypar reset`
- `portable_config/input_uosc.conf`：`vf clr ""; script-message-to k7f_vpypar reset   #! VS 滤镜 > 清空`

### 主仓库 `8a52845`

- `test/suite/cases/test_85_playkit_pack.py` 的 `_check_vs` 增加断言：最后一条 vf 记录必须仍含 `vapoursynth`（有运行时 `property: vf=` 取最后一条，否则退回 `Command line options:` 那条）。
  用未修复的旧 lua 复跑可稳定复现失败，是这条回归的守门断言。

### 主仓库（并入 `b9294b9`，用户的 baseline 提交）

- `test/suite/cases/test_70_vdlssg.py`：判定 vspipe 失败前剔除以 `Warning` 开头的 stderr 行。
  新版插件会打 `Warning: vdlssg: source frames carry no _SceneChangePrev/...`，其中的 `vdlssg:` 被 `_FG_ERROR` 当成真错误，导致「帧已输出、后端收尾崩溃」的容错分支失效。

## 三、验证

| 用例 | 结果 |
| --- | --- |
| `repro85.py <e2315c5 vs-aji stage> vs-aji` | 9 条预设 rc=0 frames=8 fatal=0 |
| `seq_test.py`（Dlss → RIFE(Aji) → Dlss → 清空） | `[DLSSG]` → `[MIX_AJI]` → `[DLSSG]` → `[]` |
| `pytest test\suite\cases\test_85_playkit_pack.py -q` | 2 passed |
| 新包 stage 复跑 `repro85` / `seq_test` / `clear_test` | 9/9 通过；清空后 3s `vf=[]`（这条走的是纯 `vf clr ""`，验证观察器自身） |
| `pytest test\suite -q` | 58 passed in 91.60s |

## 四、产物

`python -m build release`（在 `mpv-playkit/` 下，用主仓库 `.venv`），带本地覆盖：

- `PLAYKIT_LOCAL_K7SFUNC=%TEMP%\opencode\repack\K7sfunc-c6b6d46.tar.gz`（`git archive` 自 c6b6d46，内容与 amend 后的 29d9bd0 相同）
- `PLAYKIT_MPV_ARCHIVE=%TEMP%\opencode\repack\mpv-x86_64-playkit-nightly-local.zip`（nightly zip 内替换为用户 14:29 的新 `mpv.exe`，`mpv v0.42.0-dev-g6d51be4ac-dirty`）

产物：

- `repos/dist/mpv-playkit-pre-2026.11.28-6c0570f-windows-x64-vs-aji.7z`（453 MB）+ `.sha256`
- `repos/dist/mpv-playkit-pre-2026.11.28-6c0570f-windows-x64-vsdlssg.7z`（347 MB）+ `.sha256`
- stage：`mpv-playkit/dist/stage/mpv-playkit-pre-2026.11.28-6c0570f-windows-x64{,-vs-aji,-vsdlssg}`

两个包内 k7sfunc 为 `1.9.0+pre.14`，`k7f_vpypar.lua` 与 `menu.conf` 均为修复版。

## 五、遗留

1. **不可复现**：BUILD_INFO 里 k7sfunc/mpv 两项标了 `"overridden": true`（k7sfunc 还记了 `sha256_locked`）。
   要出可复现的正式包，需要 push k7sfunc 后
   `python -m build.pin --id k7sfunc --url https://codeload.github.com/o5-null/K7sfunc/tar.gz/<新 sha>`，
   并把新 mpv 传到 `playkit-nightly` release（当前远端仍是 04:16 的旧构建，含 `Close failed (HRESULT 0x80070057)`）。
2. BUILD_INFO 里 k7sfunc 的 `version` 仍显示 `1.9.0+pre.13`（该字段取自 lock），实际树内 `__version__` 已是 `1.9.0+pre.14`；重钉后自然一致。
3. `apply()` 的「参数已保存（未启用叠加层，链保持原样）」OSD 是新增行为，面板 UX 若觉得吵可去掉。
