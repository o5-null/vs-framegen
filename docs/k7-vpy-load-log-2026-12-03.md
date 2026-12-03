# k7 vpy 脚本加载/重载日志（2026-12-03）

## 目标

原生滤镜（vs-dlssg / vs-framegen 系列）在 `create` 里无条件打印几行，例如
`mpv-src/video/filter/pk_device.c:162`、`pk_bridge.c:229/244/333/359`：

```
[playkit] playkit: D3D11 adapter LUID=00011ff900000000 name=NVIDIA GeForce RTX 3080
[playkit] playkit: dll E:\…\vs-plugins\vdlssg.dll (option)
[playkit] playkit: proxy E:\…\dlss45 (option)
[playkit] playkit: open desc in=1920x816 fmt=103 bits=8 sub=2/2 range=0 matrix=1 prim=1 trc=1 chroma=…
[playkit] playkit: bridge ABI 5 engine=1 max_multi=5 outstanding=2
```

mpv 每次重建滤镜（首次挂载、seek、改参后移除重建）都会再打一次，用户因此能确认
滤镜到底加载了没有、用的是哪个 dll、输入格式是什么。k7 的 vpy 脚本此前没有对应
输出：只有 `log=1` 时 `_vpy_debug` 才往 stderr 打阶段耗时，默认情况下控制台一片
安静，无法判断脚本是否被求值、是首次加载还是重载。

两个渠道的字段名与顺序保持对齐：`dll`/`proxy`/`in=`/`range=`/`matrix=`/`prim=`/
`trc=`/`chroma=` 用与原生 `open desc` 相同的键名，插件收不到的参数不列。

## 改动

文件：`k7sfunc/src/k7sfunc/mod_vpy.py`

1. 模块级 `_built_scripts`：记录本进程内已经构建过的 `(脚本绝对路径, 引擎)`。
   k7sfunc 在 mpv 的 Python 解释器里只 `import` 一次，模块状态能跨多次 vpy 求值
   保留，因此第二次出现同一键就是滤镜重载（seek、改参重建）。
2. 模块级 `_last_script`：记住上一次构图的脚本路径。换脚本（前端切引擎/预设）
   时标「切换」，对应后端 `k7f_multi.lua` 改 `user_data` 后重建滤镜。
3. 新增 `_announce_build(script_file, title, engine)`：只打一行头部，
   `切换` > `重载` > `加载` 三选一：

   ```
   [k7sfunc] 加载 MEMC_DLSSG_NV.vpy · DLSSG（vdlssg）
   [k7sfunc] 重载 MEMC_DLSSG_NV.vpy · DLSSG（vdlssg）
   [k7sfunc] 切换 MEMC_VFG_NV.vpy · VFG（vvfg）
   ```

4. 新增 `_announce_engine(engine, plugin_path, plugin_info, clip, source, values)`：
   在插件定位之后补明细，逐行对齐原生滤镜的 dll/proxy/desc：

   ```
   [k7sfunc]   dll      E:\…\vs-plugins\vdlssg.dll (vs plugin)
   [k7sfunc]   版本     插件 0.1 · 文件 0.2.0.0
   [k7sfunc]   代理     插件默认（未指定 proxy_dir）
   [k7sfunc]   输入     in=3840x2160 fmt=YUV420P10 bits=10 sub=1/1
   [k7sfunc]   缩放     pre_h=1080 · 3840x2160 → 1920x1080
   [k7sfunc]   适配器   gpu=1（序号）
   [k7sfunc]   参数     multi=3 · scene=0.12 · duplicate=0.005 · preset=a
   ```

   - `dll`：`VPY_LOAD_PLUGIN` 的返回值，后缀 `(vs plugin)`；插件由宿主预加载时写
     「已由宿主预加载」。vsaji 三个入口统一指向 `vsaji.dll`。
   - `版本`：`VPY_PLUGIN_INFO` 的插件版本 + `_dll_version()` 的文件版本。
   - `代理`：只有脚本显式给了 `proxy_dir` 才写路径，否则写插件默认目录
     （插件侧 `fg_create.cpp:44-70` 的 `resolveProxyDir`：`<dll 目录>\<包名>`）。
   - `输入`：`_clip_desc()` 只读构图期就能拿到的静态信息——宽高、格式名、位深、
     子采样，写成 `in=WxH fmt=… bits=… sub=a/b`，与 `open desc` 同序。
   - `缩放`：`pre_h` 改变了尺寸才出现。
   - `适配器`：VS 插件不向 Python 暴露实际 LUID/名称，这里只写 `gpu=` 序号；
     `auto` 写「跟随插件默认」。要真实卡名仍需 `log=1` 看插件自己的 stderr
     日志（`ngx_session.cpp:503/516`）。
   - `参数`：只列 `FRAMEGEN_VPY_OPTIONS[engine]` / `AJI_VPY_OPTIONS[engine]`
     允许的键（`values` 里带着全部入口的默认值），并丢掉 `proxy_dir`（已单列）。
     `_format_values` 跳过 `None`/空串/`False`，但保留数值 `0`——`scene=0`、
     `duplicate=0` 是用户真的关了检测，必须看得见。`pre_h`/`sr_order`/`camera`
     的 `0` 表示「不做」，属于默认态，列进 `_FRAMEGEN_NEUTRAL` 后不出现在参数行。
5. 新增 `_color_probe(clip)` + `色彩` 行：颜色属性是逐帧属性，构图期
   `clip.get_frame(0)` 会触发 `[vapoursynth] Frame requested during init!
   This is unsupported.`，因此改成 `core.std.ModifyFrame` 在**第一帧真正流过时**
   读一次 `f.props`：

   ```
   [k7sfunc]   色彩     range=limited matrix=bt2020nc prim=bt2020 trc=smpte2084 chroma=left
   ```

   `_color_desc()` 把 `_ColorRange` / `_Matrix`（回退 `_ColorSpace`）/
   `_Primaries` / `_Transfer` / `_ChromaLocation` 翻译成 H.273 名称
   （`_FRAME_*_LABELS`），与原生 `open desc` 同一组字段。

   > 坑：VapourSynth 调用 `ModifyFrame` 的 selector 时用的是关键字实参
   > `selector(n=…, f=…)`。写成 `def _select(n, frame)` 会得到
   > `TypeError: _select() got an unexpected keyword argument 'f'`，
   > 表现为 `[vapoursynth] Filter error at frame 0`、mpv 报
   > `finished playback, no audio or video data played`。必须写 `def _select(n, f)`。
6. 新增 `_announce_ready(clip, multi)`：构图完成后一行输出结果：

   ```
   [k7sfunc]   就绪     out=3840x1632 @ 23.976 fps · ×3
   ```

   尺寸/帧率取 `VPY_CLIP_INFO`，`fps` 由 `container_fps` 或帧率兜底算出，
   与 OSD 上报的数值同源。
7. 调用点：
   - `FRAMEGEN_VPY()`：头部在 `_bind_values()` / `_stage_mark("resolve")` 之后；
     明细在插件加载、参数过滤之后、`_stage_mark("framegen")` 之前；「就绪」
     在帧率兜底之后。顺序对应「解析 → 加载 → 构图 → 结果」。
   - `AJI_VPY()`：头部在相同位置，明细紧跟在 `VPY_PLUGIN_INFO()` 之后
     （`MIX_*` 脚本里每层引擎各一组）。
8. 不受 `log` 开关控制：这是加载事实，不是调试埋点，对齐原生滤镜的 create 日志。
   每行写入都包在 `try/except` 里，日志失败不得打断构图。

## 覆盖范围

| 入口 | 是否输出 | 说明 |
|---|---|---|
| `FRAMEGEN_VPY`（MEMC_DLSSG/XESSFG/VFG/FSR4/ANR/RIFE） | 是 | 每次 vpy 求值一组 |
| `AJI_VPY`（MIX 的超分/时序层） | 是 | 每层引擎各一组 |
| `PLAYKIT_RUN`（k7f_playkit.lua 生成的临时 vpy） | 否（新增） | 无 `script_file` 参数；原生滤镜自己有 playkit 日志 |

## 验证

- `.venv\Scripts\python.exe -m py_compile k7sfunc\src\k7sfunc\mod_vpy.py` 通过。
- 同一进程连续求值，`切换`/`重载` 判定正确：

  ```
  [k7sfunc] 加载 MEMC_DLSSG_NV.vpy · DLSSG（vdlssg）
  [k7sfunc] 切换 MEMC_VFG_NV.vpy · VFG（vvfg）
  [k7sfunc] 重载 MEMC_VFG_NV.vpy · VFG（vvfg）
  ```

- 真实 mpv 播放（`dev\mpv\mpv.com`，`dev\sync.cmd` 同步后用
  `--vf=vapoursynth=file=…\_logsmoke.vpy` 喂 y4m），完整块且 `EXIT=0`：

  ```
  [k7sfunc] 加载 _logsmoke.vpy · DLSSG（vdlssg）
  [k7sfunc]   dll      e:\code\dlssg-vfi\dev\mpv\vs-plugins\vdlssg.dll (vs plugin)
  [k7sfunc]   版本     插件 0.1
  [k7sfunc]   代理     插件默认（未指定 proxy_dir）
  [k7sfunc]   输入     in=640x360 fmt=YUV420P8 bits=8 sub=1/1
  [k7sfunc]   适配器   gpu=auto（跟随插件默认）
  [k7sfunc]   参数     multi=2 · scene=0 · duplicate=0 · preset=a
  [k7sfunc]   就绪     out=640x360 @ 47.952 fps · ×2
  [k7sfunc]   色彩     range=limited matrix=smpte170m prim=? trc=? chroma=center
  VO: [null] 640x360 yuv420p
  Exiting... (End of file)
  ```

  `prim/trc=?` 是测试片源（y4m）没有色度标签；换 4K HDR10 片源时
  `matrix=bt2020nc`，`_Primaries/_Transfer` 是否出现取决于 mpv 二进制是否包含
  `mpv-src/video/filter/vf_vapoursynth.c:218-221` 的补丁（本机 `dev/mpv` 当前
  构建早于该补丁，所以还是 `?`；重编 mpv 后即为 `prim=bt2020 trc=smpte2084`）。

## 备注

- 这几行走 stderr（`_console_stream()`），和 mpv 自己的日志（stdout）分开；
  mpv 的 `--log-file` 不会收录，控制台窗口（mpv.com）或 `2> 文件` 能看到。
- VS 插件不向脚本暴露适配器 LUID/名称；要卡名请 `log=1`，插件会在选卡时
  打 `[vdlssg] adapter N …`。
- 色彩探针只多一个 `ModifyFrame` 节点，selector 直接返回原帧，不拷贝像素；
  异常时 `_color_probe` 原样返回输入 clip，不影响构图。
- mpv Lua 前端（`k7f_multi.lua` 等）未改动；`msg.info` 只在恢复设定时出现。
- `log=1` 的逐帧/阶段埋点保持原样，新日志与其互不影响。
