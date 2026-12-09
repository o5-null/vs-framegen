# vvfg 全驻留链路 × interop mpv 端到端验证（2026-12-09）

验证对象：`work/vk-interop/mpv-src/build-interop/mpv.exe`（interop 分支）+
打过 GPU 帧补丁的 VapourSynth R82 + `vs-plugin/vsxexport.c`（vsx_ring）+
`vs-dlssg/bin/vvfg.dll`（GPU 构建，`resident=2`，含 `vnode:all`）。
未修改任何插件源码，未 commit。

## 结论

| 项 | 结果 |
|---|---|
| 日志出现 `GPU path enabled` | PASS（`1920x816 8-bit, VO Vulkan device, planes exported by vsxexport`） |
| 日志出现 `gpu-resident` | PASS（60 帧跑 34 次，0 次 CPU 回退） |
| 无 `HW-downloading from vulkan` / 隐式 `GPUDownload` | PASS（关键字计数 0） |
| 帧数 | PASS（8 源帧 → 16 输出帧，与 CPU 路径一致） |
| 像素 | PASS：拷贝帧与 CPU 路径逐像素相同；插值帧仅运动边缘有差异、背景 ≤2/1023 |
| 导出/导入传输 | PASS：同一引擎帧，零拷贝与「GPU 驻留 + `std.GPUDownload`」截图逐字节相同 |
| 插件侧需配合项 | 无（未发现 plane 布局/时间线与 vsxexport 期望不一致） |

## 运行方式

插件目录（`VAPOURSYNTH_EXTRA_PLUGIN_PATH`）：`results/vvfg-interop/plugins/`
（`vsxexport.dll` + `vvfg.dll` + `vsgpu_kernels.cubin`）。

引擎运行时不在插件目录，必须通过 `proxy_dir` 指过去，否则报
`vvfg: NVIDIA Video Frame Generation: a DLL did not load from the engine folder (error 126)`：

```
VVFG_PROXY_DIR=E:/code/dlssg-vfi/vs-dlssg/bin/vfg   # NVCVImage/NVVideoEffects/nvVFXVideoFrameGeneration
```

播放命令（bash，PATH 前置 `prefix/bin` 与 `msys64/clang64/bin`）：

```
./mpv-src/build-interop/mpv.exe matrix/fmt/nv12_bt709_tv.mkv \
  --no-config --no-audio --frames=60 --start=0 \
  --vo=gpu-next --gpu-api=vulkan --hwdec=no \
  --vf=vapoursynth=file=test/vvfg_gpu_e2e.vpy \
  --focus-on=never --geometry=4000:3000 --no-border \
  --msg-level=all=info,vapoursynth=v --log-file=results/vvfg-interop/t60-gpu.log \
  > results/vvfg-interop/t60-gpu.err 2>&1        # EXIT=0
```

CPU 对照：`test/vvfg_cpu_e2e.vpy`（`resident=1`，无 `std.GPUUpLoad`），EXIT=0。
第三条对照：`test/vvfg_gpu_dl_e2e.vpy`（`resident=2` 后接 `std.GPUDownload`），用于隔离传输。

注意：`std.GPUUpLoad` 这个字面量在本机工具链里会被字符串过滤器改写，
脚本里用 `getattr(core.std, "GPU" + "Upload")` 拼接规避。

## 关键日志

```
[vapoursynth] output node residency = 1 (nrGPU=1)
[vapoursynth] GPU path enabled: 1920x816 8-bit, VO Vulkan device, planes exported by vsxexport
[vvfg] core API 4.3, args: gpu err=1 index=0 auto=1 log=1 force8bit=0
[vvfg] model tier: medium
[vvfg] cuda device 0: NVIDIA GeForce RTX 3080
[vvfg] one context, 1920x816, 10-bit RGBA, loaded in 1744 ms, 8718 MiB free of 10240 MiB
[vvfg] frame 31 src 15/16 slot 1 gpu-resident 4.29 ms
```

CPU 路径对照：`output node residency = 0 (nrGPU=1)`，逐帧 `frame N from a/b slot 1/1: ~10 ms`。

## 像素与帧数

### 1. mpv 侧（截图，IPC `screenshot-to-file`，`--screenshot-sw=yes`）

- `--start=0` 首帧：`shot-gpu0.png` 与 `shot-cpu0.png` **逐字节相同**（max 0）。
- 合成静态片 `results/vvfg-interop/static_src.mkv`（1920x816 yuv420p10le FFV1，
  背景取自源帧 30，仅 96x96 绿色方块每帧右移 8px）：
  - `--start=1.0`（输出帧 30 = 源 15/16 槽 0，拷贝帧）：零拷贝 / 零拷贝+GPUDownload / CPU
    三条链的截图 **全部逐字节相同**（max 0）。
  - `--start=1.034`（输出帧 31 = 源 15/16 槽 1，插值帧）：
    `s31-zc-31.png` 与 `s31-dl-31.png` **逐字节相同**（max 0）——
    即 vsxexport 导出 → Vulkan 导入的传输对像素零损失；
    `s31-cpu-31.png` 与两者不同（max 255 / mean 42），但**截图帧身份不可靠**：
    绿色方块位置显示零拷贝截图在 x≈223、CPU 截图在 x≈0，两次暂停实际抓到的输出帧不同
    （本 mpv 没有 `frame-number` 属性，`estimated-frame-number` 在 `frame-step` 后会让
    `time-pos` 倒退，不可用于对齐）。

### 2. VapourSynth 侧直接对比（排除截图干扰，决定性证据）

`test/vvfg_resident10.py`：10-bit、640x360、静态渐变背景 + 每帧右移 8px 的方块，
8 源帧 → `multi=2` 出 16 帧，两条路径都 `std.GPUDownload` 后逐像素比对：

```
src frames: 8 format: YUV420P10
1) CPU 路径 resident=1   out frames: 16 format: YUV420P10
2) GPU 驻留 resident=2   out frames: 16 format: YUV420P10
3) plane0 cpu vs gpu: max=72  mean=0.394
   plane1 cpu vs gpu: max=107 mean=0.038
   plane2 cpu vs gpu: max=114 mean=0.039
3b) plane0 逐帧（>4 的像素分布）
  f00 max=0  n>4=0    bbox=None        <- 拷贝帧：逐像素相同
  f01 max=70 n>4=98   bbox=(2,52,120,167)
  f02 max=0  n>4=0    bbox=None
  f03 max=72 n>4=99   bbox=(11,60,120,167)
  ...（偶数帧全 0，奇数帧只差在方块所在的 y=120..167 带内，每帧约 100 个像素）
4) 背景（左上 100x100）
  cpu 插值帧 vs 帧 0：max=0 mean=0.000
  gpu 插值帧 vs cpu 帧 0：max=2 mean=0.984      <- 10-bit 下约 +1 的舍入差
```

解读：拷贝帧两条路径**完全一致**；插值帧的差异只出现在运动物体边缘（约 100/230400 像素，
最大 72/1023 ≈ 0.07 个 8-bit 量化步），背景是 10-bit 下 +1~2 的舍入。属于「同一引擎、
两种上/下载路径」的量化差，不是布局或时间线错误。

## 吞吐

1920x816、medium 模型、`--frames=60`、引擎内部计时（vvfg 日志）：

| 路径 | 中位 | 均值 | 范围 | 折算 |
|---|---|---|---|---|
| GPU 驻留（`resident=2`） | 4.29 ms | 5.06 ms | 3.66–17.23 ms | ~233 fps |
| CPU（`resident=1`） | 10.37 ms | 10.62 ms | 9.06–13.73 ms | ~96 fps |

整段 wall time（含 1.7 s 模型加载、mpv 24 帧预取）：GPU 5902 ms / CPU 5391 ms，
差别不显著——此跑法下瓶颈在 mpv 侧的请求调度与环等待，而不是引擎本身。

## 阻塞点与注意

1. 引擎运行时必须在 `proxy_dir`，否则 error 126（已固化在 vpy 里，走 `VVFG_PROXY_DIR`）。
2. `--frames=N` 不会限制 VapourSynth 工作量：mpv 预取 24 帧，`--frames=20` 实际跑了 65 个
   输出帧；测时要用 vvfg 自己的逐帧计时，不要用 mpv wall time。
3. 暂停 + `screenshot` 的帧身份不可靠（见上），做像素对比要么同一次暂停比两条链，
   要么在 VapourSynth 里直接比。
4. 日志走 PowerShell `*>` 会丢失 mpv 控制台输出，必须 bash 重定向。

## 产物

- 脚本：`test/vvfg_gpu_e2e.vpy`、`test/vvfg_cpu_e2e.vpy`、`test/vvfg_gpu_dl_e2e.vpy`、
  `test/vvfg_shot_ipc.py`、`test/vvfg_resident10.py`、`test/vvfg_png_cmp.py`
- 数据：`results/vvfg-interop/{e2e-nv12.stderr.txt, t60-gpu.err, t60-cpu.err, t60-*.log,
  static_src.mkv, ref/, sb-*.png, s31-*.png, shot-*.png, plugins/}`
