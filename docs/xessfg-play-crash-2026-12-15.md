# XeSS-FG 播放闪退（`dev\mpv`，2026-12-15）

## 结论（先看）

崩溃不是随机闪退，是 **XeSS-FG 引擎在 `multi` > 2 时自己终止进程**：
`dev\mpv\vs-plugins\xessfg\dlssg_sm86\logs\dlssg_sm86.log` 在 11:37:10 记：

```
{"event":"fg_gate_crash","code":"0xe0d55001","name":"dlssg_kernel_fatal",
 "module":"...\\xessfg\\dlssg_sm86\\backend\\sm86_backend.dll", ...}
{"event":"xefg_kernel_fatal","code":"0xe0d55001","kind":"index",
 "reason":"DLSSG.MultiFrameIndex 2 of 3 arrived without index 1 of the same feature and count before it", ...}
{"event":"xefg_context", "multi_frame_count":1, ...}   # 实际传 2× (index 1 of 1)
{"event":"mfg_capability","original_max":5,"reported_max":3}  # INI MultiFrameCountMax=3 被报告
```

`dlssg_sm86.ini` 的 `MaxGeneratedFrames` 是「每个真实帧**生成几帧**」的**要求**（ini 原文
「A requirement, not a hint: it is advertised to the game exactly」；1=2×、3=4×、5=6×），
不是「倍率上限」开关；它同时就是 NGX 上报的 `MultiFrameCountMax`（日志 `mfg_capability`：
`original_max:5 → reported_max:3`）。游戏/插件可以请求更低的 `MultiFrameCount`（本次
`xefg_context multi_frame_count:1`，即 2×），但引擎内部的 `MultiFrameIndex` 配对按上报的
count（3）记。11:37 这次引擎收到「index 2 of 3」却没有「index 1 of 3」，于是
`dlssg_kernel_fatal` 直接退出。
这与 `docs\mpv-playkit-vs-engine-check.md`、`docs\xessfg-multi4-k7-sync-2026-12-13.md`
里记录的旧 `0xe0d55001`（「已由新桥修复」「3×/4× 已放开」）**相矛盾**：
本机这包（0.4.3-bugfix2 + `vxessfg.dll` 437248 B）的 3× 仍会自杀，且 2× 在 `reported_max=3`
的报告下也可能撞上索引记录错误。修复前先把 XeSS-FG 当 2× 不稳定，需要现场复现确认。

## 现场

- 崩溃时间：2026-12-15 11:37:10，`pid 23188`，`dev\mpv\mpv.exe`。
- 输入：`3840x1632`（4K 宽屏），非 `test.mp4`；`xefg_reset` 连续 28 次后 crash。
- `xefg_context` 重建（`dlssg_reset` 每帧触发，`no_history` 偶发）到 evaluate=107 后致命。
- 转储：`%LOCALAPPDATA%\CrashDumps\mpv.exe.40736.dmp`（11:36:34，**早于** 11:37 那次日志，
  是前一次退出的二次崩：`Access violation c0000005` @ `sm86_backend+0x30367` ←
  `nvngx_dlssg!NVSDK_NGX_VULKAN_Shutdown1+...` ← `ExitProcess`，DLL 卸载阶段的访问冲突）。
  用 cdb 看栈：见 `docs\windbg-debug-tools-2026-12-15.md`。

## 复现（本地手动）

```powershell
cd E:\code\dlssg-vfi\dev\mpv
.\mpv.exe --log-file=E:\code\dlssg-vfi\work\xess-crash\mpv-xess.log `
  --hwdec=auto-copy --vf="vapoursynth=~~/vs/MEMC_XESSFG_NV.vpy" `
  "E:\code\dlssg-vfi\测试数据\test.mp4"
```

- 脚本路径必须写成 `~~/vs/MEMC_XESSFG_NV.vpy`；写相对路径 `vs/...` 时 VapourSynth
  报 `No such file or directory`（`dev\mpv` 的 `--vf` 从工作目录解析，不是 portable_config）。
- `--vapoursynth-script` 是旧版选项，当前 mpv 无此选项（`option not found`）。
- 引擎自己的日志始终追加到 `vs-plugins\xessfg\dlssg_sm86\logs\dlssg_sm86.log`
  （带 `pid`），比 mpv log 更直接，优先看它。
- 1080p `test.mp4` 实测跑 2×/3× 约 20 s 未当场退出（`dlssg_sm86.log` 里 `multi_frame_count:1`），
  4K 输入下 11:37 那次立即 fatal；取决于 `reported_max=3` 与请求 `multi`（3×→index 2 of 3）的碰撞。

## 根因要点（待确认）

1. `MaxGeneratedFrames=3` 让引擎在 `GetCapability` 上报 `MultiFrameCountMax=3`；
   2× 请求出 1 个生成帧（`multi_frame_count=1`），与上报的 max 3 不自洽。
2. vs-framegen 的 XeSS 桥（`vs-fg/src` 的 xess 路径）按新桥修复「3×/4× 自杀」，
   但**运行时 DLL 是否是含该修复的构建**、`dlssg_sm86` 包是否应为 `MaxGeneratedFrames=1`（或
   引擎被允许 `multi_frame_count=3` 时必须真出 3 个 index），要看 `vs-fg\src` 与
   `vs-plugins\xessfg\dlssg_sm86.ini` 的当前内容再定。
3. 11:36 那次 exit 的 `sm86_backend` 访问冲突是二次崩（退出时 DLL 已卸载/已析构），
   不单独修也能被主因消除。

## 未决

- 4K 真实影片复测：确认 2× 是否也崩；若只 3× 崩，先把 `MEMC_XESSFG_NV.vpy` 的 `Multi` 钳到 2
  或改 `dlssg_sm86.ini` 的 `MaxGeneratedFrames`。
- 是否上一轮的「3×/4× 已修」结论只验证了 1080p 小图，4K 下 `reported_max=3` 路径没覆盖。

## 2026-12-15 18:21 复测：MaxGeneratedFrames=1 + 4K 2×

- 配置：`vs-plugins\xessfg\dlssg_sm86.ini` 临时改为 `MaxGeneratedFrames=1`（已还原为 3），
  `_cache\k7f_multi.json` 临时 `{"multi":2}`（已还原为 3）。
- 命令（4K 源 = `测试数据\阿哈角色PV 4k.mkv`，vp9 3840x1632 30fps，与 11:37 崩溃输入一致）：
  `dev\mpv\mpv.exe --config-dir=...\portable_config --vf=vapoursynth=~~/vs/MEMC_XESSFG_NV.vpy
  --frames=150 --keep-open=no --log-file=<tmp>\xessfg-ini1-2x-4k.log 测试数据\阿哈角色PV 4k.mkv`
- 结果（引擎日志 pid 50632）：
  - `xefg_requested max_generated_frames:1`；`xefg_model graph:2x model:18 multipliers:2X max_generated_frames:1`
  - `mfg_capability original_max:1 reported_max:1`
  - 全程 **无 xefg_kernel_fatal / 无 fg_gate_crash**；mpv 在 6.72s EOF（`dropping frame due to pin disconnect` 后 uninit），无崩溃。
  - `xefg_reset` 每次 evaluate 都有（dlssg_reset，属正常行为），未见 `index 2 of 3` 错配。
- 结论：`MultiFrameCountMax` 上报值必须与本次请求的生成帧数匹配（XeSS port 把上报 max 当序列长度）。
  崩溃只在 `reported_max=3` 而实际请求 `multi_frame_count=1/3`（2× 或 3× 的 send）出现。
  也就是说 XeSS-FG 的 ini `MaxGeneratedFrames` 应设为与 vpy 使用的 Multi-1 一致；
  若需固定 2×，应 `MaxGeneratedFrames=1`，固定 4× 应 `=3`，混合倍数则需每次会话重建。
  （`dlssg_sm86.ini` 仍保持 3 未改仓库；此为诊断结论。）

## 2026-12-15 18:45 k7 临时方案：FRAMEGEN_VPY 自动对齐 MaxGeneratedFrames

- 改 `k7sfunc/src/k7sfunc/mod_vpy.py`：
  - 新增 `_xessfg_ini_path` / `_xessfg_ini_set_max_generated` / `_xessfg_ini_restore_all` / `_xessfg_apply_ini`，
    在 `FRAMEGEN_VPY` 的 `_stage_mark("framegen")` 之前（插件 `FrameGen` 建节点前）对 `vxessfg`
    把引擎包 `dlssg_sm86.ini` 的 `[FrameGeneration] MaxGeneratedFrames` 改为 `multi - 1`。
  - 原始字节存 `dlssg_sm86.ini.k7f-orig`（只写一次，强杀脏值不会污染）；atexit 从它还原并删掉。
    这样切换 2×/3×/4×（OSD user-data）时每次会话都重新对齐。
  - 修 `_framegen_proxy_dir`：原来只认 `VDLSSG_PLUGIN_DIR`，在 `dev\mpv` 包布局下返回空串，
    `_xessfg_apply_ini` 找不到 ini；现按 `_pack_root()/vs-plugins/<engine>` + 开发树路径查找，
    并把 `xessfg`/`dlss45` 的历史目录名也试上。
  - 同步到 `dev\mpv\Lib\site-packages\k7sfunc\mod_vpy.py`（两处哈希一致）。
- 验证（4K 3840×1632，multi=3，pid 38312）：运行中 ini 变 `MaxGeneratedFrames=2`，
  引擎日志 `xefg_requested max_generated_frames:2` / `mfg_capability reported_max:2`，
  无 `xefg_kernel_fatal` / `fg_gate_crash`，EOF 正常；强杀会留 ini=2 + `.k7f-orig`，已还原现场。
- 说明：atexit 只在正常退出时恢复；被强杀时 ini 停留在上次值 + `.k7f-orig` 仍在，下次启动按
  multi 重新对齐不影响，正常退出会用 `.k7f-orig` 还原到真正的原始值。
