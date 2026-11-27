# vsaji 1.0.0（发布记录）

发布：https://github.com/o5-null/vsaji/releases/tag/v1.0.0
tag / main：`f808eccdf5fcae6c2e54a107a4dc1f39f32d56d8`
仓库：https://github.com/o5-null/vsaji

## 附件

| 文件 | 大小 | sha256 |
| --- | --- | --- |
| `vsaji-1.0.0-windows-x64.zip` | 183,499,563 B（175.0 MB） | `54c2829d7e2cdc42adbc690b01074c2157a76e5bc3169b1392153deafdee491f` |

zip 根是 `aji\`（35 条目）：`vsaji.dll` 188,928 B、`aji.dll` / `aji_trt.dll` / `aji_trtrtx.dll` /
`aji_dml.dll` / `aji_vk.dll`、`cudart64_13.dll`、`trt\{nvinfer_11.dll}`、`trtrtx\{tensorrt_rtx_1_7.dll,
tensorrt_onnxparser_rtx_1_7.dll}`、`models\`（HD_V3.1 ×4、SD Compact、temporalfix s1/s2/s3）、
`rife\rife_v4.14.onnx`、`conf\` 三条示例、`licenses\`。

## 滤镜（权威签名取自 `src\plugin.cpp:797-819`）

- `Rife(clip, conf, rife_model_dir, factor=2, device=0, matrix=-1, range=-1, scene_prop=1, lib="", fps=25.0, backend="")`
- `Upscale(clip, conf, model_dir="", device=0, matrix=-1, range=-1, lib="", fps=25.0, backend="")`
- `TemporalFix(clip, conf, model_dir="", device=0, matrix=-1, range=-1, lib="", fps=25.0, backend="")`
- `Version(conf="")` → `path/api/backends/backend/missing`

模型与倍率由 `conf` 的 `chain_1_*` 决定；输入只收 4:2:0 8bit（NV12）/10bit（P010）。

## 本次发布的要点

- 钉 libaji `v0.33.0`（`5d2aa649`，`AJI_API_VERSION 9`），TensorRT 11.4.0.106 / TRT-RTX 1.7.1.116 / CUDA 13.x。
- 非时序链 3 槽预取流水线：720p→1440p 5.032→3.561 ms/帧（1.41×，中位 1.56×）、
  1080p→2160p 10.252→7.363（1.39×/1.64×）、720p 10bit 6.655→4.554（1.46×/1.83×）；
  时序链不开（顺序约束强）：720p 8.4→30.2、1080p 38.9→189.1 ms/帧。
- 修复：`rifeFree()` 漏放 `mapGetNode` 引用导致 mpv 销毁时 `vf_vapoursynth.c:582` 断言
  （换滤镜/换片/退出必崩）；播放中整链替换 0.08 s，真窗口播 303 帧干净退出。

## 安装

1. 解压到 `vs-plugins\aji\`（平铺，`aji-runtime.json` 与 `trt\`/`trtrtx\` 同层）。
2. `vsaji.dll` 复制或硬链接到 `Lib\site-packages\vapoursynth\plugins\`（VS 只从这里自动加载）。
3. `core.vsaji.*` 即可用；mpv 侧走 mpv-playkit 的 `vs-aji` 档 + `k7f_vpypar` 面板。

## 相关

- 打包命令：`E:\code\dlssg-vfi\work` 内 `tar.exe -a -c -f vsaji-1.0.0-windows-x64.zip aji`（cwd `vsaji\dist`）。
- 发布时 `vsrife` 已确认不再使用（grep `rife_native|vsrife` 在 k7sfunc / mpv-playkit / dev\mpv 零命中）。
