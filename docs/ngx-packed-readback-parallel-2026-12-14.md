# vdlssg 4:2:0 packed 回读解包并行化 — 2026-12-14

驻地/CPU 路径共用 `ReadbackColorImpl`（`vs-fg/src/ngx_color_io.cpp:161`）。当 `!sr && gpu.yuv420Enabled() && format.isYuv()` 时走 packed 分支：引擎在 GPU 上把 RGBA16F（或 RGB10）打包成 Y+UV 交错词（4K 8bit = 9,400,320 B/帧），主机端只需解包写平面。这段原来是纯串行：luma 逐行 `memcpy`/`expand8RowTo16`，chroma 逐 uint 解 U0/V0/U1/V1 写两行，10bit 同样逐行。

## 改动（只改 `ngx_color_io.cpp`）

`vdlssg::parallelRows`（`vs-fg/src/row_pool.h:136`）已有：≤16 线程常驻池、半开区间 `[y0,y1)`、`band<16` 回退串行、`job_` 互斥保证同一时刻只有一个图像在排布。同文件浮点/RGB10 分支本来就在用。

- 8bit luma：`memcpy` 版与 `expand8RowTo16` 版各自包进 `parallelRows(height, ...)`，行体一行未改。
- 8bit chroma：包进 `parallelRows(chromaHeight, ...)`；`lut8[256]` 在并行区**外**构建一次（只读共享），`bytes==1` 时不建（保持原来"8bit 不用表"的写法）。
- 10bit luma（整行 `memcpy` / 逐样本 `expand10To`）与 chroma 同样包进两处 `parallelRows`。
- 索引/边界全部原样：`yWords`、`uvs` 偏移、`chromaWidth/2`、`width/2`、奇数宽度的既有整除假设都没动；逐字节输出不变。
- `mapYuvReadback`/`unmapYuvReadback` 的配对与时机不变，无新增同步（`parallelRows` 返回即全部行写完）。

线程安全：`fn` 里只读 `ysrc/uvs/lut8/format/out`，写各自目的行；`lut8` 是调用线程栈上的数组，`run()` 在返回前等所有 band 结束（`job_` 持到返回），生命周期安全。异常路径无（memcpy/查表不抛）。

## 验证

- 编译：`cmd /c .scratch\perf\scene\build_vdlssg.bat` **RC=0**；唯一 warning 是既有的 `dlssg_gpu_filter.cpp(87) C4267`（未触碰该文件）；`ngx_color_io.cpp` 无 warning。
- 产物：`.scratch\perf\build\vdlssg.dll` md5 `B73073B5B8DF60D8C1E8097979E743C1`；投 `.scratch\perf\pkg040\vs-plugins\vdlssg.dll`；旧文件备份 `vdlssg.dll.bak-before-rbpar`（md5 `15040F4D091F991125CFCA37F98C676D`）。
- 分支确认：`_perf_dlssg_m2_log.vpy` 的 stderr 有 `[vdlssg] GPU YUV readback: 8-bit packed, 9400320 bytes/frame` → 走的正是这次改的 8bit packed 分支。
- 像素：4K `_perf_dlssg_m2.vpy` 60 帧，A/B 各 `--ovc=ffv1` + `ffmpeg -f framemd5`，**A=B=`C591CAA6B4EF1E4B15CDAC2DA42AA695`**，`filterDisabled=False`。
- 回读计时（`rb_ms`，就是 `readbackColor` 外层计时；120 帧 ×2 轮，跳前 4 帧预热）：

| 臂 | 轮 | n | 中位 ms | 均值 | p90 |
|---|---|---|---|---|---|
| A 串行 | 1 | 58 | 1.78 | 2.08 | 2.57 |
| A | 2 | 62 | 1.99 | 2.08 | 2.61 |
| B 并行 | 1 | 54 | **1.04** | 1.22 | 1.91 |
| B | 2 | 62 | **0.86** | 0.94 | 1.10 |

每对一次生成帧回读，**省约 0.9–1.1 ms/对**，落在预估 1–2 ms 的下沿：8bit 分支的大头是 6.3 MB luma `memcpy`（受内存带宽限制）+ 3.1 MB chroma 解交错（并行后约 0.3 ms）。

- 端到端（vo=null，240 帧）：A `14.69 / 14.67` ms → B `13.44 / 13.22` ms；差值 ≈ 1.3 ms/输出帧，与回读省下的量一致（e2e 含 held 帧，只作参照）。
- 环境：GPU util 采到 14–26%（比前几项轻），未杀用户进程，无 TDR。

## 注意

- 只验证了 8bit packed（`yuvBits()==8`）。10bit packed 分支按同一结构改的，未在 10bit 素材上跑像素比对，后续若测 HDR 回读要补。
- 解析踩坑：PowerShell `Select-String | ForEach-Object { $Matches[1] }` 在这个环境拿不到捕获组，会把数值全算成 0；用 `[regex]::Matches` 才准（第一次的 `rb_ms` 中位 0 就是这么来的假数）。
- 进一步收益要减少拷贝本身（例如 luma 段直接把映射区交给平面拷贝/别处消费），并行化已到带宽附近。
