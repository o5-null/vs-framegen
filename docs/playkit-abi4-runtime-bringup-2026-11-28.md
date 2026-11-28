# PlayKit ABI 4 运行期打通记录（2026-11-28）

结论：**新滤镜（`mpv-src` ABI 4）+ 新引擎（`vs-dlssg` `vdlssg.dll`）已在这台机器上真正出生成帧**。
`--length=3` 实测：源 181 帧 → 输出 361 帧（181 源帧 + 180 生成帧，= 2N-1），引擎每对 `wall≈1.8–18.6 ms`（均值 4.95 ms），0 失败。

## 1. 根因（四层，逐层排除后确定）

| # | 症状 | 根因 | 位置 |
|---|------|------|------|
| 1 | 旧路径每帧 `vdlssg bridge unavailable` | `--no-config` 下 cwd 不在 exe 目录，默认 `dll=vdlssg.dll` 相对 cwd 解析，而包里 dll 在 `vs-plugins\` | 使用方式问题 |
| 2 | 新滤镜 `engine open failed: proxy version.dll not found` | `--vf` 只接受正斜杠，`pk_proxy_dir()` 只认 `'\\'` → proxy 目录被截成空串；且 `pk_bridge_open()` 把已是目录的 `proxy_dir` 又当 dll 路径截了一次，相对路径也没转绝对 | `pk_bridge.c` |
| 3 | `pair 2 failed (1): prev/cur/out handles must not be null`，pair 停住 | `pk_ring_submit()` 用 `pair % PK_MAX_DEPTH`(4) 选槽，而 `pk_device_slots_alloc()` 只建了 `d->depth`(=pipe, 默认 2) 个槽 → pair≥2 命中未分配槽位，句柄全 NULL | `pk_ring.c:74` |
| 4 | 上游报的 `CreateDlssgFeature failed (NGX 0xbad0000b)` | ① 只拷 `version.dll`，缺同级 `dlssg_sm86\runtime\nvngx_dlssg.dll`；② 给引擎**相对** proxy_dir 时同样复现（`work\probe\pk_probe.exe` 用相对路径 → 0xbad0000b，用绝对路径 → open 成功） | 使用方式 + 路径处理 |

另：旧 mpv.exe（ABI 3 兼容壳）配新引擎会报 `in: matrix is not a VapourSynth matrix id`，是新引擎对老壳传的 matrix 的合法值校验，**不是**新滤镜问题（新滤镜送的是 `matrix=1 prim=1 trc=1`）。

## 2. 最小修复（`mpv-src`，均未改设计）

1. `video/filter/pk_bridge.c:127 pk_resolve_path()` + `:172 pk_norm_seps()` + `:181 pk_ensure_trailing_sep()`：proxy_dir/dll 解析成绝对路径、`/`→`\`、补结尾分隔符；`pk_proxy_dir()` 同时认 `'/'` 与 `'\\'`。
2. `video/filter/pk_ring.c:74`：`slot = pair % d->depth`（在飞对数 ≤ depth，仍是单射）。
3. `video/filter/pk_diag.c:36`：`PLAYKIT_DEBUG` 支持 `0x1,0x4,0x40` 形式的位列表（原来 `strtoul` 在逗号处截断，只生效 0x1）。
4. `video/filter/vf_playkit.c:342/411/451`：补上 `PK_DBG_TRACE`/`PK_DBG_TIMING` 的每对 submit/result 日志与退出时的帧数统计（设计里有这两个位，但 ABI 4 重写里没人用，`pk_out.c` 无任何日志，导致无法核对帧数）。

## 3. 实测证据

环境：`work\abi4-mpv`（`robocopy dev\mpv` 的隔离副本，961 文件 / 1.304 GB），引擎换成 `vs-dlssg\bin\vdlssg.dll`（281,088 B），mpv 换成 `mpv-src\build-msys\mpv.exe`（静态构建，替换即可）。

```
PLAYKIT_DEBUG=0x1,0x4,0x40 PLAYKIT_TIMING=1
mpv.com --no-config --no-audio --vo=gpu --gpu-api=d3d11 --gpu-context=d3d11 --hwdec=d3d11va
        --vf=playkit:multi=2:dll=vs-plugins/vdlssg.dll:proxy_dir=vs-plugins/dlss45
        --length=3 --msg-level=all=info,playkit=trace
        测试数据\test_60fps.mp4
```

```
[playkit] playkit: D3D11 adapter LUID=00011f6200000000 name=NVIDIA GeForce RTX 3080
[playkit] playkit: shared fence ready
[playkit] playkit: open desc in=1920x1080 fmt=104 bits=10 sub=2/2 range=0 matrix=1 prim=1 trc=1 chroma=0 max_multi=2 luid=00011f62:00000000 adapter=4294967295
[playkit] playkit: bridge ABI 4 engine=1 max_multi=2 outstanding=2
[playkit] playkit: 2 slots x (1 out) 1920x1080 P010 shared textures
[vdlssg] openSharedOutput handle=0000000000003608 res=... flags=0x25 format=104
[vdlssg] yuv out 1920x1080 chroma 960x540 tenBit=1 maxValue=1023.0 luma=(64.0+876.0) chroma=(512.0+896.0)
[playkit] playkit: pair 180 submit slot=0 ticket=181 fence=181 inflight=2
[playkit] playkit: pair 179 result ok frames=1 cut=0 out=1 wall=6.06 gpu=0.00 eval=0.00
[playkit] playkit: frames out source=181 generated=180 total=361
```

- submit 181 / result 180 / 失败 0；每对 `frames_written=1`、`out=1`、`cut=0`。
- 帧数核对：181 源帧 + 180 生成帧 = 361 ≈ 2×，且严格等于 `N*multi-1` 生成帧 + N 源帧。
- 计时：180 对 `wall` 均值 4.95 ms（min 1.82 / max 18.58），`gpu_ms`/`evaluate_ms` 引擎未回填（0）。
- 参数对照（新滤镜发给新引擎）：`fmt=104(P010) bits=10 sub=2/2 range=0 matrix=1 prim=1 trc=1 chroma=0 max_multi=2 luid=00011f62:00000000 adapter=0xFFFFFFFF(auto)`。

## 4. 已知非本次引入的问题

- **退出时 teardown AV**：约 4/5 次运行在打印 `Exiting... (End of file)` 之后以 `-1073741819 (0xC0000005)` 退出，Windows 错误报告指出错模块是
  `vs-plugins\dlss45\dlssg_sm86\backend\sm86_backend.dll +0x2b027`（NVIDIA DLSS-G 后端）。
  用**未改动的 `dev\mpv` 老包**（老滤镜 + 老引擎）跑同一命令同样崩溃在同一模块同一偏移 → 属厂商运行时卸载期的既有问题，与 ABI 4 改造无关；`--frames=30` 等短跑多为 exit 0。
  `PLAYKIT_DEBUG=0x83` 打开引擎 `dispatch: abandoned` 诊断后未见 abandoned，说明 dispatch 线程是干净 join 后才释放会话。
- `vo=image` 无法用于出帧核对：mpv 在没有 hw 输出的 vo 下会在滤镜**之前**把帧下载成 sw（日志 `[vf] [in] 1920x1080 yuv420p10`），playkit 于是始终旁路（也是 0 提交）。核对改用滤镜自身的帧统计日志。

## 5. 复现命令

```powershell
# 一次性准备
robocopy dev\mpv work\abi4-mpv /MIR /NFL /NDL /NJH /NP
Copy-Item vs-dlssg\bin\vdlssg.dll work\abi4-mpv\vs-plugins\vdlssg.dll -Force
Copy-Item mpv-src\build-msys\mpv.exe work\abi4-mpv\mpv.exe -Force

# 跑
$env:PATH="C:\msys64\clang64\bin;"+$env:PATH
$env:PLAYKIT_DEBUG="0x1,0x4,0x40"; $env:PLAYKIT_TIMING="1"
Set-Location work\abi4-mpv
.\mpv.com --no-config --no-audio --vo=gpu --gpu-api=d3d11 --gpu-context=d3d11 --hwdec=d3d11va `
  "--vf=playkit:multi=2:dll=vs-plugins/vdlssg.dll:proxy_dir=vs-plugins/dlss45" `
  --length=3 --msg-level=all=info,playkit=trace ..\..\测试数据\test_60fps.mp4
```

注意：`--vf` 的 `dll=`/`proxy_dir=` 必须用正斜杠；`proxy_dir` 要与 `version.dll` 同级（即 `...\dlss45`），且那个目录下必须同时有 `dlssg_sm86\{runtime,backend,kernels}`。
