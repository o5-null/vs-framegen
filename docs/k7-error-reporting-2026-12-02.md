# 错误处理与控制台回报：k7sfunc + vs-dlssg + vsaji

日期：2026-12-02
状态：完成，已在 dev 播放器实测；三个仓库均为本地提交，**未 push**。

## 1. 问题

`[vf=vapoursynth]` 构图失败时 mpv 退出码仍是 0，错误只在日志里留
`Script evaluation failed` / `Filter error at frame N` / `Disabling filter`，
用户控制台与 OSD 都看不到原因；上游插件（vs-dlssg、vsaji）自身也只把错误交给
`mapSetError` / `setFilterError`，mpv 在默认日志级别不显示。结论：异常本身能到
VS，但埋在 `[vapoursynth]` 的 traceback 里，且**从不写上行报告**，前端完全静默。

## 2. k7sfunc（`E:\code\dlssg-vfi\k7sfunc`）

`src\k7sfunc\mod_vpy.py`：

- 新增 `VPY_FAIL()`：失败时向 stderr 打一段错误块（`[k7sfunc] ✗ 标题（engine）初始化失败：原因`
  + `阶段` + `参数` + traceback 末 8 行），并强制写 `ok:false` 的 `<脚本>.k7f.json`
  （`error` / `stage` / `config` / `traceback`，即使调用方 `publish=False`）。同一异常
  只打一次控制台（`exc._k7f_reported`）。
- 新增 `@_report_errors` 装饰器与 `contextvars` 阶段上下文，包住 `FRAMEGEN_VPY` / `AJI_VPY`：
  阶段为 `resolve` → `load` → `prep` → `framegen`（或 `aji`）→ `publish` → `probe`，
  异常原样再抛给 VapourSynth。
- `_framegen_call` 遇到老插件不认 `duplicate_threshold` 的重试，现在会提示一条
  `[vpy] … 已去掉该参数重建`。
- `mpv\portable_config\vs\MIX_AJI.vpy` 的 stages 校验错误走同一上报。

前端：

- `k7f_vpypar.lua`：看到新的失败报告时 `mp.msg.error` 一行 + `mp.osd_message` 弹 8 秒
  （按 `ts`+原因去重），不开菜单也能知道补帧为什么没起来。
- `k7f_bridge.lua`：菜单「实际：…」在 `⚠ 初始化失败` 后直接显示 `error`。

文档：`doc\Windows.md` 新增「1.2 出错时看哪里」，`FORK.md` 参数桥一节补「失败上报」，
`k7sfunc-wiki/4_FrameGen_基准与FAQ.md` 加一条排查入口。

## 3. vs-dlssg（`E:\code\dlssg-vfi\vs-dlssg`）

- `src\fg_filter.h`：新增 `fgError()` / `fgFrameError()`（stderr `[<FG_NS>] error: …`
  + `fflush` + 原 `mapSetError` / `setFilterError`），一份源码对 7 个 profile 通用。
- `src\fg_create.cpp` 9 处、`src\fg_filter.cpp` 13 处改为走这两个 helper，错误文本与控制流不变。
- `src\bridge_pipeline.cpp` / `src\vfg_bridge.cpp` 的 `set_error()` 无条件打印
  `[vdlssg]` / `[vvfg]` 前缀行（bridge 层没有 VS 错误通道，这行是唯一出口）；
  `set_last_error()` 改为只写缓冲，避免同一次失败打两遍。

## 4. vsaji（`E:\code\dlssg-vfi\vsaji`）

`src\plugin.cpp`：新增 `aji_fail()` / `aji_fail_frame()`（stderr `[vsaji] error: …`
+ `fflush` + 原 VS 调用），21 处错误出口全部替换，文本与成功路径不变。

## 5. 实测证据（dev\mpv\mpv.com，`测试数据\ah_1080p10.mkv`）

失败（`FRAMEGEN_VPY(engine="vaji", model="9.99")`）：

```
[k7sfunc] ✗ RIFE-AJI（vaji）初始化失败：模块 RIFE_AJI 所请求的模型缺失: …\rife_v9.99.onnx
[k7sfunc]   阶段：framegen
[k7sfunc]   参数：multi=2 · mode=1 · scene=0.12 · duplicate=0.005 · model=9.99 · backend=auto
[k7sfunc]   Traceback (most recent call last):
…
```

sidecar 同目录 `probe_fail.vpy.k7f.json`：
`"ok":false,"stage":"framegen","error":"模块 RIFE_AJI 所请求的模型缺失: …","config":{…}`。

成功路径（模型 4.14）：`ok:true`，输出 1920x816 60 fps，无错误块。

插件层（新构建的 DLL，故意传错参数）：

- `[vsaji] error: vsaji: no libaji backend in …` （红色 stderr 行，紧跟在 VS traceback 后）
- `[vdlssg] error: vdlssg: clip must be RGBS (float32 RGB) or planar 8..16-bit YUV`

## 6. 注意

- `vfg_bridge.cpp` 的两处改动被同时段的提交 `c8ca561`（另一会话）一并带走，已含在 HEAD；
  其余 4 个 vs-dlssg 文件单独本地提交。
- dev 播放器的 `vsaji.dll` 已从 `vsaji\bin` 拷入 `dev\mpv\Lib\site-packages\vapoursynth\plugins\`
  做实测；`vs-dlssg\bin` 的 DLL 是 18:45–18:5x 的新构建。
- 复现调用：工作目录必须是 vpy 所在目录，`--vf=vapoursynth=<相对文件名>`；
  绝对路径里的 `C:` 会被 vf 参数解析器按分隔符拆开。
