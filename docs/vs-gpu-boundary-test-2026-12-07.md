# VapourSynth 在 vk-interop fork 中的 GPU 边界实测（2026-12-07）

## 结论

> 版本更正：本机 MSYS2 只有 `mingw-w64-clang-x86_64-vapoursynth 65-8`（R65），而 VS 最新为 **R82**。R82 已支持 GPU 驻留帧（`ffGPUOutput`、`getNodeResidency`、`VSVULKANAPI`、VSScript `sgfAllowGPUResident`），R65 没有。因此下列"VS 没有 GPU 帧"只适用于 R65 实测环境；对 R82 的正确表述见本节第 2 条。

1. **VS 可以在该 fork 里跑起来**（实测为 VapourSynth R65，脚本 API 0x30002；与最新 R82 有差距），`--vf=vapoursynth=...` 可与 `--hwdec=nvdec`、`--vo=gpu-next --gpu-api=vulkan` 并存。
2. **mpv 侧仍是 CPU 边界**：mpv 的 `vf_vapoursynth.c`（本 fork 与 mpv master 均如此，883 行）用 `getOutputNode()`；R82 头文件明确写它"automatically inserted GPUDownload, so the frames these nodes produce are always CPU readable"。要保留 GPU 帧必须改用 `getOutputNodeEx(index, sgfAllowGPUResident)`，且 mpv 得能消费 Vulkan 帧——当前只映射 `mp_regular_imgfmt`（124-166、614、779-784 行）。所以 R65 下是 `HW-downloading`，R82 下默认行为也是下载。
3. 即使插件内部在 GPU 上算（`vdlssg.FrameGen` 走 D3D12 + NGX），每帧数据仍要 CPU 往返：
   - `[autoconvert] HW-downloading from cuda` → `Converting nv12 -> yuv420p`
   - 插件自报 `GPU YUV readback: 8-bit packed, 2350080 bytes/frame`（1920×816×1.5）
4. 真正的零拷贝通道在本仓库里是 `vs-dlssg/src/bridge.cpp` 的 ABI 4/5（D3D11 共享 NT handle + 共享 fence，供 playkit mpv filter 使用），以及 d3d11vpp/libplacebo 的 `d3d11→vulkan` 转换；都不经过 VS。

## 实测数据（1080p HEVC 1920×816 30fps，multi=2，24 帧请求）

命令（在 `work/vk-interop/test` 下，`.vpy` 必须用无盘符的相对路径，mpv 的 vf 参数按冒号切分）：

```
../mpv-src/build-interop/mpv.exe --no-config --no-audio --frames=24 \
  --vo=gpu-next --gpu-api=vulkan --hwdec=nvdec \
  --vf=vapoursynth=fg_test.vpy --msg-level=all=v \
  --log-file=../mpv-vs-fg.log "E:/code/dlssg-vfi/测试数据/阿哈角色PV 1080p.mkv"
```

`fg_test.vpy` 用 `core.std.LoadPlugin("E:/code/dlssg-vfi/vs-dlssg/bin/vdlssg.dll")` + `core.vdlssg.FrameGen(clip, multi=2, gpu=0, log=1)`。

逐帧统计（14 次 FrameGen）：

| 阶段 | 范围 (ms) | 说明 |
|---|---|---|
| up | 2.90 – 11.19 | 每帧上传到 GPU |
| gpu | 1.61 – 5.50 | NGX/DLSS-G 计算 |
| rb | 0.53 – 2.55 | 每帧回读 |
| cp | 0.12 – 0.35 | 拷贝 |
| wall | 7.58 – 48.40 | 端到端（含首帧初始化） |

60fps 输出预算 16.7ms，稳态 wall 约 8–18ms，勉强可用；但 up+gpu 已占大半，属 CPU 边界代价。

边界对照（`vs_boundary.vpy`，只做 `std.FlipVertical`）：

```
[vf] [vapoursynth] 1920x816 cuda[nv12] ...
[autoconvert] HW-downloading from cuda
[vf] [vapoursynth] initialized.
VO: [gpu-next] 1920x816 yuv420p
```

## 已修的加载问题（MSYS2 特有）

mpv 在 Windows 只 dlopen `VSScript.dll`，MSYS2 只提供 `libvapoursynth-script-0.dll`；且 pyd 依赖位于 `/clang64/bin`，而 Windows 扩展模块按 pyd 目录解析依赖，导致 fork 里 `getVSScriptAPI()` 返回 NULL（mpv 报 "Last error unknown"）。

修复（实验环境，落在 MSYS2 安装目录，非仓库）：

- `cp /clang64/bin/libvapoursynth-script-0.dll /clang64/bin/VSScript.dll`
- `cp libvapoursynth.dll libzimg-2.dll libz-1.dll libc++.dll → /clang64/lib/python3.14/site-packages/`
- `cp libz-1.dll libffi-8.dll → /clang64/lib/python3.14/lib-dynload/`

## 待跟进

- 退出时必现 segfault（`Exiting... (End of file)` 之后），仅 vdlssg 路径出现，疑似插件 pin 与 VSScript FreeLibrary 的时序问题，不影响播放结果。
- 若要 GPU 内端到端，需走 playkit/bridge（ABI 4/5）或新写 mpv filter，而不是 VS。

## 产物

- `work/vk-interop/test/{vs_boundary.vpy,fg_test.vpy,vs_probe.c,py_import.c,vs_load.c}`
- `work/vk-interop/{09-vs-boundary.sh,10-vs-probe.sh,15-deps.sh,16-fix-vs-deps.sh,17-vs-plugins.sh}`
- 日志：`work/vk-interop/{mpv-vs-boundary5.log,mpv-vs-fg.log,vs-fg.out}`
