# k7 vpy 脚本加载/重载日志（2026-12-03）

## 目标

原生滤镜（vs-dlssg / vs-framegen 系列）在 `create` 里无条件打印一行，例如
`vs-dlssg/src/fg_create.cpp:445`：

```
[%s] core API %d.%d, args: gpu err=%d index=%d auto=%d log=%d force8bit=%d
```

mpv 每次重建滤镜（首次挂载、seek、改参后移除重建）都会再打一次，用户因此能确认
滤镜到底加载了没有。k7 的 vpy 脚本此前没有对应输出：只有 `log=1` 时
`_vpy_debug` 才往 stderr 打阶段耗时，默认情况下控制台一片安静，无法判断脚本是否
被求值、是首次加载还是重载。

## 改动

文件：`k7sfunc/src/k7sfunc/mod_vpy.py`

1. 新增模块级 `_built_scripts`：记录本进程内已经构建过的 `(脚本绝对路径, 引擎)`。
   k7sfunc 在 mpv 的 Python 解释器里只 `import` 一次，模块状态能跨多次 vpy 求值
   保留，因此第二次出现同一键就是滤镜重载（seek、改参重建）。
2. 新增 `_announce_build(script_file, title, engine, values)`：
   - 首次 → `加载`，再次 → `重载`；
   - 一行格式：
     `[k7sfunc] 加载 MEMC_DLSSG_NV.vpy · DLSSG（vdlssg）：engine=vdlssg · multi=2 · …`
   - 参数摘要复用 `_format_values`（跳过 `None`/空串/`False`）；
   - 走 `_console_stream()`（stderr 优先）并 flush，与 `_vpy_debug` 同一条流，
     `2> 文件` 可以单独收集；没有控制台时静默跳过，写失败也不影响构图。
3. 调用点：
   - `FRAMEGEN_VPY()`：`_bind_values()` / `_stage_mark("resolve")` 之后；
   - `AJI_VPY()`：同一位置（`MIX_*` 脚本里每层引擎各打一行）。
4. 不受 `log` 开关控制：这是加载事实，不是调试埋点，对齐原生滤镜的 create 日志。

## 覆盖范围

| 入口 | 是否输出 | 说明 |
|---|---|---|
| `FRAMEGEN_VPY`（MEMC_DLSSG/XESSFG/VFG/FSR4/RIFE） | 是 | 每次 vpy 求值一行 |
| `AJI_VPY`（MIX 的超分/时序层） | 是 | 每层引擎各一行 |
| `PLAYKIT_RUN`（k7f_playkit.lua 生成的临时 vpy） | 否（新增） | 无 `script_file` 参数；原本每次都有 `[playkit] 预设 X 开始/完成` 两行，已能确认重建 |

## 验证

- `py_compile` 通过（系统 Python 3.12.10）。
- 直接调用验证（同一进程连续两次）：

```
[k7sfunc] 加载 MEMC_DLSSG_NV.vpy · DLSSG（vdlssg）：engine=vdlssg · multi=2 · stats=True
[k7sfunc] 重载 MEMC_DLSSG_NV.vpy · DLSSG（vdlssg）：engine=vdlssg · multi=2 · stats=True
[k7sfunc] 加载 vpy · 超分-AJI（vaji_upscale）：backend=auto · log=True
```

- 未做真实 mpv 播放验证；依赖 VSScript 在同一进程内复用 Python 解释器
  （`sys.modules` 常驻）这一前提。若实测每次 seek 都显示「加载」，说明该 mpv
  构建每次求值都换了新解释器，需要改成按进程标记文件判断。

## 备注

- mpv Lua 前端（`k7f_multi.lua` 等）未改动；`msg.info` 只在恢复设定时出现。
- `log=1` 的逐帧/阶段埋点保持原样，新日志与其互不影响。
