# vs-framegen 0.4.2 (7b8aa23)

2026-12-15

本版是 `v0.4.1` 之后的修复发行，源码提交范围 `v0.4.1..7b8aa23`，`vs-fg` 内 1 个提交
（其余为文档与探针）。安装与用法见 <https://github.com/o5-null/vs-framegen/blob/main/docs/install.md>。

## 本次更新

### 共用帧滤镜：每对源帧多持有一份引用，源帧永不回收（`7b8aa23`）

`fg_filter.cpp` 的 `getFrame` 在入口 `a = getFrameFilter(srcA)` 取了一份源帧，接着
`fetchPair` 又对同一个 `srcA` 取了一次（`pair.a`）。slot 0 与 cadence 分支提前释放了 `a`，
正常插值路径（sceneCut / duplicate / suppressed / sr / dlaa / 正常返回）却漏了
`freeFrame(a)`，于是**每个 pair 多持有一份源帧引用**，源帧永远无法回收：

- 实测（`vvfg` 非驻留，4K 3840x1632 YUV420P8，`max_cache_size=256`，`multi=2`，
  连续 200 次 `get_frame`）：修复前 `used_cache` 随帧数线性上涨，i=180 时 861.4 MB、
  结束 996.0 MB（工作集 1054 MB）；修复后 i=100 起稳定在 269.2 MB，结束不变
  （工作集 326 MB）。
- 每个 pair 以约 9.4 MB（4K YUV420）的速度泄漏；`vdlssg`、`vxessfg` 共用同一帧滤镜，
  非驻留路径同样受益。
- 新增 `VFG_FRAME_TRACE=1` 调试开关：每 50 次调用向 stderr 打印一行
  `[vfg-trace] call=N used_cache=..MB`（VS `getCoreInfo2` 的 `usedFramebufferSize`），
  用于现场观测帧缓存占用。

### DLSS-G / XeSS-FG 驻留路径：正常返回处漏归还导入借用（`7b8aa23`）

`dlssg_gpu_filter.cpp` 的 `getFrame` 里 `hold` lambda 在成功路径（`releaseImports()` 各分支
都还了 prev/cur/prevField/curField 的导入借用）却在 `return out` 前漏了一次
`releaseImports()`。hold 帧在 `copyFrame` 读完 prev 之后导入借用仍挂着，prev/cur 的映射被
钉在 VS 池块上，借用计数不归零，**每帧泄漏一份**，内存/显存随播放稳定增长。现在
`return out` 之前补上归还。

### 探针（不随发布包）

`vsgpu_pilot.cpp`（`vsgpucopy.dll`，发布 zip 不含）：`freeFilter` 归还 CUDA primary context
并同步 stream；`build_pilot.bat` 编译列表补 `vfg_row_pack.cpp` / `vfg_plugin_pin.cpp`。

## 附件

| 资产 | 体积 | sha256 |
|---|---|---|
| `vs-framegen-0.4.2.zip` | 373,615,968 B（356.3 MB） | `dbbdada509a3180d281959185ebadfc494de9a8e77db8221c8a04caad7ced8dc` |

附件布局与 0.4.1 相同：`vs-plugins\` 下六个 DLL（`vdlssg` / `xessfg` / `vvfg` / `vfsr4` /
`vanr` / `vanrvk`）与五个引擎包（`dlss45\`、`xessfg\`、`vfg\`、`fsr4\`、`anr\`）同级。
本版附件内 `dlss45\dlssg_sm86.ini` 为 `MaxGeneratedFrames=5`（0.4.1 附件里是 3，与说明不符）。

## 构建来源

`vs-fg\src\build.bat`（MSVC x64，`/DFG_RESIDENT_BUILD`），CUDA v13.2，sm_86 cubin；
`vdlssg` 配 `dlss45\dlssg_sm86.ini` 的 `MaxGeneratedFrames=5`（6× 上限），`xessfg` 为 3（4×）。

## 验证

- `vvfg` 源帧泄漏：`vs_cacheinfo.py` 200 帧对比（见上），修复后 `used_cache` 稳定 269.2 MB。
- `VFG_FRAME_TRACE=1` 120 帧对比：call=50 / call=100 的 `used_cache` 均为 269.2 MB。
- 四引擎冒烟（`mpv --vo=gpu`，150 帧，4K vp9 源；`pkg-zip` 换入 0.4.2 的
  `vdlssg.dll` / `vxessfg.dll` / `vvfg.dll`）：DLSS-G 2×、DLSS-G 6×、VFG 5×、XeSS-FG 4×
  均完成播放，无 `Disabling filter` / `ILLEGAL_ADDRESS` / `CreateDlssgFeature failed`。
- 未覆盖：FSR4、ANR 两后端本机未跑（无对应运行条件），未重编。

## 已知问题

- 无新增已知问题；0.4.1 的说明（`vs-fg/docs/release-notes-0.4.1.md`）仍然有效。
