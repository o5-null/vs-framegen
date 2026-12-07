# Vulkan ↔ D3D11 互操作 PR 构建与实测（2026-12-07）

## 结论摘要

- FFmpeg PR **#24316** 的 D3D11 ↔ Vulkan / CUDA 直传在本机（RTX 3080 10GB，单 GPU）**功能与字节正确性均通过**：bgra / x2bgr10（10bit RGB）/ nv12 / p010 四种格式、两个方向、`PASSED: 0 failure(s)`。
- MPV PR **#18300 + #18301** 在 `--vo=gpu-next --gpu-api=vulkan --hwdec=nvdec --vf=d3d11vpp=format=nv12` 下端到端跑通，链路为
  `nvdec(cuda) → [GPU 直传] → d3d11 → d3d11vpp → [GPU 直传] → cuda → Vulkan VO`，
  全程无 CPU 回拷，日志无 `Cannot keep … on the GPU` / `failed to upload frame` / `Could not create the texture`。
- `vf_d3d11vpp` 的新逻辑 “从 VO 的 Vulkan 设备派生 D3D11 设备” **实测生效**（临时加日志确认，见下文证据）。
- **Vulkan Video 解码在本机不可用**：FFmpeg 报 `Cannot initialize Vulkan decoding session, buggy driver: VK_VIDEO_DECODE_CAPABILITY_DPB_AND_OUTPUT_COINCIDE_BIT_KHR set but VK_VIDEO_CAPABILITY_SEPARATE_REFERENCE_IMAGES_BIT_KHR is unset!`，退化为软解+上传。PR 里的 `hwdec_vulkan` 队列标志提交在本机无用武之地。
- **D3D12 不在这些 PR 的覆盖范围内**：PR 只做 D3D11 ↔ Vulkan/CUDA；若目标管线需要 D3D12（例如 DLSS-G 在 D3D12 上），还缺对应的 transfer/derive 实现。

## PR 清单（作者 flowreen，GitHub 账号已停用，API/网页 404，但 refs 可 fetch）

| 仓库 | PR / ref | tip | 关键提交 |
|---|---|---|---|
| FFmpeg | code.ffmpeg.org PR #24316 | `022320ebd3` | `d515cc357c` d3d11va 设备派生；`01a237e971` Vulkan D3D11→Vulkan 传输（+新 `hwcontext_d3d11va_internal.h`）；`40b67f32b6` 两平面 D3D11 传输；`022320ebd3` D3D11→CUDA 传输 |
| nv-codec-headers | code.ffmpeg.org PR #6 | `466b82c4` | CUDA D3D11 interop 枚举 |
| mpv | `refs/pull/18300/head` | `ce87c2ffa` | `e823f837b` 可共享 D3D11 纹理（`MiscFlags |= SHARED`）；`7b8915bc1` ra_pl x2bgr10/x2rgb10；`ce87c2ffa` f_autoconvert 保持 hw 帧在 GPU（`mp_hwupload_probe_hw_to_hw()`） |
| mpv | `refs/pull/18301/head` | `4d171211a` | `390ebe2ea` hwdec_vulkan 队列标志透传；`72d912de0` vf_d3d11vpp 自建设备；`4d171211a` vf_d3d11vpp 从 VO 派生设备 |

## 构建

脚本在 `work/vk-interop/`（gitignored）：

- `env.sh`：`PREFIX=/e/code/dlssg-vfi/work/vk-interop/prefix`，`PATH`/`PKG_CONFIG_PATH`。
- `01-prep.sh`：Vulkan-Headers v1.4.363 的 `include/vulkan` + `include/vk_video` 装进 prefix；nv-codec-headers pr6 `make install PREFIX=$PREFIX`。
- `02-ffmpeg.sh`：checkout pr24316，MSYS2 clang64 工具链，`--cc=clang`（默认 gcc 不存在），开 vulkan/ffnvcodec/d3d11va/dxva2/d3d12va/cuda，`make -j8 && make install`。
- `03-mpv.sh`：mpv 分支 `interop` = `reset --hard pr18301` 后 cherry-pick `e823f837b 7b8915bc1 ce87c2ffa`（直接 merge pr18300 会拖入约 400 行基于旧基线的无关上游改动），meson `-Dd3d11=enabled -Dvulkan=enabled -Dshaderc=enabled -Dlibmpv=true`。
- 产物：`mpv-src/build-interop/mpv.exe`，`v0.41.0-912-g229947492-dirty`；`prefix/bin` 下 FFmpeg `N-126537-g022320ebd3`。

## 证据一：libavutil 直传自检（`work/vk-interop/test/hw_xfer_check.c`）

只用公开 API：建 Vulkan/CUDA 设备 → `av_hwdevice_ctx_create_derived()` 派生 D3D11 → 软件帧上传一侧 → `av_hwframe_transfer_data()` hw→hw → 下载另一侧 → 逐字节比较；D3D11 帧池带 `MISC_SHARED + BIND_RENDER_TARGET|BIND_SHADER_RESOURCE`。

```
=== vulkan <-> D3D11 ===
[ ok ] derived D3D11 from vulkan
[ ok ] d3d11 -> vulkan bgra / x2bgr10 / nv12 / p010
[ ok ] vulkan -> d3d11 bgra / x2bgr10 / nv12 / p010
=== cuda <-> D3D11 ===
[ ok ] derived D3D11 from cuda
[ ok ] d3d11 <-> cuda bgra / x2bgr10 / nv12 / p010
PASSED: 0 failure(s)
```

耗时（`bench_hw_xfer.c`，1920x1080 nv12，200 帧平均）：d3d11→vulkan **0.554 ms**，vulkan→d3d11 **0.309 ms**，d3d11→cuda **0.318 ms**，cuda→d3d11 **0.271 ms**。亚毫秒量级 → 确认走 GPU 共享资源/外部内存，而非 CPU staging（1080p nv12 的 CPU 往返通常是毫秒到十几毫秒）。

## 证据二：mpv 端到端（`05-e2e-nvdec.sh` → `mpv-interop-nvdec.log`）

```
[1.305][i][d3d11vpp] Derived a D3D11 device from the VO Vulkan device   ← 临时诊断日志
[1.305][w][d3d11vpp] No D3D11 video output, using a separate device. …  ← PR 的 warning 无条件打印（见坑 2）
[1.358][i][vd] Using hardware decoding (nvdec).
[1.358][v][vf] [d3d11vpp] 1920x816 cuda[nv12] …
[1.358][i][autoconvert] HW-uploading to d3d11
[1.359][i][hwupload] upload cuda -> d3d11[nv12]
[1.367][i][autoconvert] HW-uploading to cuda
[1.367][i][hwupload] upload d3d11 -> cuda[nv12]
[1.370][i][cplayer] VO: [gpu-next] 1920x816 cuda[nv12]
```

120 帧播放完成，无上传/纹理错误。结构上每帧两次 GPU 直传：解码 cuda→d3d11 供 d3d11vpp，vpp 输出再 d3d11→cuda 交给 Vulkan VO（libplacebo 的 cuda interop）。理论可改为直接 d3d11→vulkan 进 VO，但当前 autoconvert 候选顺序先命中 cuda。

## 证据三：Vulkan Video 解码不可用（`mpv-vulkandec.log`）

`--hwdec=vulkan --vf=d3d11vpp=format=nv12` 播放成功，但解码实际退化：

```
[2.101][d][ffmpeg] Vulkan: Using device: NVIDIA GeForce RTX 3080
[2.693][e][ffmpeg/video] hevc: Cannot initialize Vulkan decoding session, buggy driver:
      VK_VIDEO_DECODE_CAPABILITY_DPB_AND_OUTPUT_COINCIDE_BIT_KHR set but
      VK_VIDEO_CAPABILITY_SEPARATE_REFERENCE_IMAGES_BIT_KHR is unset!
[2.693][w][ffmpeg/video] hevc: Error parsing NAL unit #1.
```

之后软解 yuv420p 被上传 d3d11 → 再上传 vulkan，`Derived … ./ separate device` 分支因无 Vulkan ctx 走 standalone 设备。PR #18301 的 hwdec_vulkan 队列标志改动在本机无法验证收益。

## 踩坑与发现

1. **`D3D11_BIND_SHADER_RESOURCE = 0x8`**，初版探针误用 `0x40`（那是 `DEPTH_STENCIL`），在 NV12 上稳定 `0x80070057`；修正后全部通过。裸 D3D11 探测（`probe3_d3d11_raw.c`）确认 `RT|SR|SHARED` 在 NV12/P010/R10G10B10A2/BGRA 上都合法。
2. **PR 的 warning 误报**：`vf_d3d11vpp` 在成功从 VO 派生设备后仍无条件打印 “No D3D11 video output … copied through system memory”，会误导排查；上游应收紧到真正的 fallback 分支。
3. **`hwdec_devices` 共享关系**：滤波器拿到的 `info->hwdec_devs` 来自 `f_output_chain.c:393` 的 `vo->hwdec_devs`，所以 VO 的 hwdec 驱动注册的 ctx 滤波器可见；`hwdec_devices_request_for_img_fmt` 只是触发 VO 的 loader（`VOCTRL_LOAD_HWDEC_API`）。pr18301 的派生路径正是依赖这一点，实测成立。
4. **github API/网页 404** 不代表 refs 不可用；用 `git fetch origin refs/pull/NNNN/head` 可行。mpv 仓库是 partial clone（promisor），离线时 `git log -S` 会触发 fetch 并因 TLS 失败，避免在这类仓库做历史检索。
5. pr18300 基线较旧，直接 merge 会带入大量无关上游改动；cherry-pick 三个提交更干净。

## 建议下一步

1. 以 nvdec → d3d11vpp → Vulkan VO 作为可用基座；把“派生成功后的误导 warning”作为本地补丁修掉，便于后续 CI/日志判定。
2. 评估是否让输出侧优先走 **d3d11→vulkan 直传进 VO**（省掉 d3d11→cuda→libplacebo 的第二次转换），需要改 autoconvert 候选顺序或给 Vulkan VO 增加 IMGFMT_D3D11 的 hwdec 映射。
3. 若管线需要 **D3D12**（DLSS-G），这些 PR 不够：需要在 FFmpeg 侧补 D3D12 ↔ Vulkan 的 transfer/derive（D3D12 资源是 placed resource，不能直接共享句柄给 Vulkan，需经 D3D11on12 或堆共享 + 适配转换）。这是当前方案最大的未知。
4. 上游状态：作者账号停用、评审停滞；长期应把这套改动维护成自己的 patch series 并锁定 FFmpeg/MPV 版本，而不是等上游合并。

## 后续验证（同日）：warning 修正与 d3d11→vulkan 直达 VO

本地在 mpv 分支上追加补丁（commit `2e72ab7ab`，patch 存于 `work/vk-interop/patches/0001-vf_d3d11vpp-warn-only-on-fallback.patch`）：把 “No D3D11 video output … copied through system memory” 的 warning 移入真正的 standalone fallback 分支，派生成功时不再误报。复跑 `mpv-fix-nvdec.log`：派生成功且 warning 消失，链路仍为 nvdec → d3d11vpp → cuda → VO。

**直连 d3d11→vulkan 进 VO 的验证**（`06-e2e-swdc.sh`，软解 + d3d11vpp）：

```
[1.254][i][d3d11vpp] Derived a D3D11 device from the VO Vulkan device
[1.272][i][autoconvert] HW-uploading to d3d11
[1.278][i][hwupload] upload nv12 -> d3d11[nv12]
[1.310][i][autoconvert] HW-uploading to vulkan
[1.310][i][hwupload] upload d3d11 -> vulkan[nv12]
[1.314][v][vf] [out] 1920x816 vulkan[nv12]
[1.319][i][cplayer] VO: [gpu-next] 1920x816 vulkan[nv12]
```

结论：**转移产生的 IMGFMT_VULKAN 帧可以被 Vulkan VO 正常接收和渲染**，PR 的 d3d11→vulkan transfer 在 VO 消费端成立。

**但“d3d11va 解码 → vpp → VO”单体链路仍不通**：`--hwdec=d3d11va --gpu-api=vulkan` 时 ra_hwdec 的 d3d11va 驱动在 Vulkan RA 上下文里加载失败（`Loading failed.`），`vd_lavc.c:584 hwdec_create_dev()` 在非 copying 路径下只查 `hwdec_devs`，查不到就直接放弃 → `[vd] Could not create device.` → 退化为软解。要打通该链路需要两处新改动（PR 未包含）：

1. `vd_lavc`：非 copying 的 hwdec 在 `hwdec_devs` 查不到 ctx 时，允许从 VO 的 Vulkan ctx 派生 D3D11 设备（复用 vf_d3d11vpp 的派生逻辑抽成公共 helper），或在显式指定 hwdec 时退回 `create_dev`。
2. `vo_gpu_next query_format()`：对 `IMGFMT_D3D11` 返回支持（当存在可派生的 Vulkan ctx），否则解码器选择阶段就拒绝 d3d11va。
3. 还要保证解码器设备与 vf_d3d11vpp/VO 使用同一 D3D11 设备（同源派生），否则 d3d11 帧跨设备无法直接处理；解码器目前不向 `hwdec_devs` 注册自己的设备，可能需要新增注册。

收益：可省掉 nvdec 链里 cuda→d3d11 与 d3d11→cuda 两次直传中的一次（实测每次 0.27–0.55ms），并让 d3d11vpp 直接吃解码帧。

## 最终判定（决策：接受现状）

用户决定（2026-12-07）：**接受现状链路**，不再投入解码侧一段式直连。基线定为 `nvdec → cuda→d3d11 → d3d11vpp → d3d11→cuda（或 d3d11→vulkan）→ Vulkan VO`，全 GPU、字节正确、无需额外 mpv 内部改动；解码侧补丁（vd_lavc 派生/创建设备、VO query_format 接受 D3D11、设备同源）作为**备选方案仅记录**，不实施。

## 判定细节

- 现状可用基座：`nvdec → cuda→d3d11 → d3d11vpp → d3d11→cuda → Vulkan VO`（或 d3d11→vulkan，当 cuda interop 未加载时），全程 GPU 直传、字节正确。
- 一次性直传链路需要额外 mpv 侧改动（见上），PR 本身不提供。
- Vulkan Video 解码在本机不可用；D3D12 未覆盖。
