# mpv / FFmpeg 解码能力清单与本机逐编码实测（2026-12-08）

本文分两部分：

1. **静态清单**：本机自建 FFmpeg（PR #24316 分支，tip `022320ebd3`）编译进去的解码器/编码器，
   以及 mpv v0.41.0-939-g1e7eb39f8-dirty 在解码侧的实际选择逻辑（hwdec、杜比视界属性）。
2. **实测**：用同一份 mpv 快照（`results/codecs/mpv-snap/mpv.exe`）对每个可自产/可下载的编码逐个播放，
   并专门测 Dolby Vision Profile 5 / 7 / 8.1。

> 环境：Windows 10/11 + MSYS2 CLANG64，NVIDIA GeForce RTX 3080（驱动 617.42），
> FFmpeg `N-126537-g022320ebd3`（libavcodec 63.12.100），mpv `v0.41.0-939-g1e7eb39f8-dirty`，
> libplacebo `v7.387.0`。数据源：`results/codecs/decoders.txt`（520 行）、`encoders.txt`（210 行）、
> `hwaccels.txt`；归纳脚本 `results/codecs/_classify.py`。

---

## 1. 视频解码器（按类别）

`ffmpeg -decoders` 共 **513** 个条目：视频 **278**、音频 **212**、字幕 **23**。
按编码族归类（脚本 `_classify.py` 输出）：

| 类别 | 数量 | 条目 |
|---|---:|---|
| H.264/AVC | 2 | `h264`、`h264_cuvid` |
| HEVC/H.265（含 H.266） | 3 | `hevc`、`hevc_cuvid`、`vvc`（H.266 解码器） |
| AV1 | 2 | `av1`、`av1_cuvid` |
| VP9 | 2 | `vp9`、`vp9_cuvid` |
| ProRes | 2 | `prores`、`prores_raw` |
| FFV1 / 无损 | 11 | `ffv1`、`ffvhuff`、`huffyuv`、`lagarith`、`magicyuv`、`qtrle`、`rawvideo`、`utvideo`、`v210`、`v210x`、`zlib` |
| 图像 / 静帧 | 36 | `apng`、`bmp`、`dpx`、`exr`、`gif`、`jpeg2000`、`png`、`qoi`、`tiff`、`webp`、`webp_anim`、`psd`、`targa`、`pgm`… |
| MPEG-1/2/4、RealVideo、WMV、VP8、MJPEG 等老式 | 43 | `mpeg1video`、`mpeg2video`、`mpeg4`、`msmpeg4*`、`rv10/20/30/40/60`、`wmv1/2/3`、`vc1*`、`vp8`、`mjpeg`、`theora`、`dnxhd`、`dvvideo`… |
| 其它/未归类（专业与游戏容器） | 177 | `cfhd`、`hap`、`cinepak`、`snow`、`dirac`、`avs2/avs3`、`prosumer`、`smpte` 系等 |
| **合计** | **278** | |

`_cuvid` 系列共 10 个（`av1_cuvid`、`h264_cuvid`、`hevc_cuvid`、`mjpeg_cuvid`、`mpeg1_cuvid`、
`mpeg2_cuvid`、`mpeg4_cuvid`、`vc1_cuvid`、`vp8_cuvid`、`vp9_cuvid`），
它们只在 `--hwdec=cuda/nvdec` 且显式指定时才会被选中；mpv 默认走 `nvdec`（libavcodec 的 `*_cuvid` 不再默认启用）。

### mpv 实际会走的硬解（hwdec）

mpv 自身不维护 codec 列表，解码交给 libavcodec；硬解由 `--hwdec` + `--hwdec-codecs` 白名单决定。
本机编译的 `-hwaccels`：`cuda`、`vaapi`、`dxva2`、`d3d11va`、`vulkan`、`d3d12va`。

| 编码 | nvdec (CUDA) | vulkan | d3d11va | 结论（实测） |
|---|---|---|---|---|
| h264 | ✅ | ✅ | ✅ | 三种都能起；`h264_vulkan` 编码的文件同样走硬解 |
| hevc（8bit/10bit/PQ） | ✅ | ✅ | ✅ | p010 全程硬解，PQ 标签保留 |
| av1 | ✅ | ✅ | ✅ | 本机 **能解不能编**（见 §4） |
| vp9（8/10bit、2160p） | ✅ | ✅ | 未测 | 2160p10bit 软/硬解均 48 帧走完 |
| vp8 / vc1 | 未测 | 未测 | 未测 | 在白名单内，预期同 h264 路径 |
| prores / prores_raw | ❌（软件） | ✅ | ❌ | Vulkan Video 能解 ProRes；nvdec 无此编码 |
| ffv1（bgr0 / yuv444p10） | ❌（软件） | ✅ | ❌ | Vulkan FFV1 解码可用 |
| dpx / apv | 未测 | 预期 ✅ | ❌ | 白名单内，Vulkan 侧才有解码器 |
| mpeg2video / mpeg4 / mjpeg | ❌ | ❌ | 未测 | **不在默认白名单**，即使 `--hwdec=vulkan` 也走软件 |
| 其余一切 | ❌ | ❌ | ❌ | 只能软件解码 |

`--hwdec-codecs` 默认值（`DOCS/man/options.rst`）：

> By default, this is set to `h264,vc1,hevc,vp8,vp9,av1,prores,prores_raw,ffv1,dpx,apv`.

`--hwdec` 可用方法（同文件 `Actively supported hwdecs`）：

> `d3d11va`: requires `--vo=gpu` or `--vo=gpu-next` with `--gpu-context=d3d11` or `--gpu-context=angle` (Windows 8+ only)
> `nvdec`: requires `--vo=gpu` or `--vo=gpu-next` (Any platform CUDA is available)
> `vulkan`: requires `--vo=gpu-next` (Any platform with Vulkan Video Decoding)

补充实测（`results/codecs/play/*.d3d11va.log`）：

- `--hwdec=nvdec` 只认 OpenGL/Vulkan 后端；配 `--gpu-api=d3d11` 会打印
  `CUDA hwdec only works with OpenGL or Vulkan backends.` 并退回软件 —— 所以 nvdec 与 d3d11 不能组合。
- `--hwdec=d3d11va --gpu-api=d3d11 --gpu-context=d3d11` 对 h264/hevc/av1 均 `Using hardware decoding (d3d11va)`，rc=0。

---

## 2. 音频解码器（常用族）

音频解码器共 **212** 个，常用族统计：

| 族 | 数量 | 条目 |
|---|---:|---|
| AAC | 3 | `aac`、`aac_fixed`、`aac_latm` |
| AC-3 / E-AC-3 | 3 | `ac3`、`ac3_fixed`、`eac3` |
| DTS（dca） | 1 | `dca` |
| TrueHD / MLP | 1 + 1 | `truehd`、`mlp` |
| FLAC | 1 | `flac` |
| Opus | 1 | `opus` |
| Vorbis | 1 | `vorbis` |
| MP3 | 6 | `mp3`、`mp3float`、`mp3adu`、`mp3adufloat`、`mp3on4`、`mp3on4float` |
| PCM | 36 | `pcm_s16le`、`pcm_s24le`、`pcm_f32le`、`pcm_bluray`、`pcm_dvd`… |
| ADPCM | 51 | 游戏/老式容器用 |
| ALAC / APE / WavPack / TTA | 1+1+1+1 | |
| WMA | 5 | `wmav1/2/3`、`wmapro`、`wmalossless`、`wmavoice` |
| ATRAC | 6 | `atrac1/3/3al/3plus/3plusal/9` |
| AMR / Speex / Nellymoser / Cook / TwinVQ / SBC / aptX | 2/1/1/1/1/1/2 | |

字幕解码器 23 个（`ass`、`ssa`、`srt`、`subrip`、`webvtt`、`dvdsub`、`dvbsub`、`pgssub` 等）。

---

## 3. 编码器现状（为什么有损样本只能下载）

`ffmpeg -encoders` 共 **112 个视频 + 79 个音频 + 12 个字幕**。

**本机 ffmpeg 没有编译任何外部有损编码库**：`libx264`、`libx265`、`libvpx`、`libaom`、`libsvtav1`、
`librav1e` 全部不存在（`ffmpeg -encoders | grep -E 'libx264|...'` 为空）。
因此：

- **H.264/HEVC/AV1/VP9 的有损样本无法自产**，必须从外部下载（本机只能产 NVENC/Vulkan 硬件编码样本）；
- 能自产的有损编码只有硬件编码器：`h264_nvenc`、`hevc_nvenc`、`av1_nvenc`（本机不可用）、
  `h264_vulkan`、`hevc_vulkan`、`av1_vulkan`（本机不可用）。

实测可用的编码器（`results/codecs/gen.log`）：

| 编码器 | 结果 | 输出 |
|---|---|---|
| `h264_nvenc`（nv12） | ✅ | `media/h264_nvenc_nv12.mp4` |
| `hevc_nvenc`（nv12 / p010） | ✅ | `media/hevc_nvenc_nv12.mp4`、`media/hevc_nvenc_p010.mp4` |
| `h264_vulkan`（hwupload nv12） | ✅ | `media/h264_vulkan.mp4` |
| `hevc_vulkan`（hwupload nv12） | ✅ | `media/hevc_vulkan.mp4` |
| `av1_nvenc`（nv12 / p010） | ❌ | `Codec not supported` / `No capable devices found`（RTX 3080 是 Ampere，无 AV1 编码器） |
| `av1_vulkan` | ❌ | `Device does not support encoding av1!`（需 Ada+ 的 VK AV1 编码扩展） |
| `ffv1`（gbrp / yuv444p10） | ✅ | `media/ffv1_gbrp.mkv`、`media/ffv1_yuv444p10.mkv` |
| `ffv1_vulkan` | ✅ | `media/ffv1_vulkan.mkv` |
| `prores_ks`（yuv422p10） | ✅ | `media/prores_ks_yuv422p10.mov` |
| `mpeg2video`（yuv420p） | ✅ | `media/mpeg2video_yuv420p.mpg` |
| `hevc_nvenc` p010 + bt2020/PQ | ✅ | `media/hevc_nvenc_p010_hdr10.mp4`（VUI 用 `hevc_metadata` bsf 补齐 primaries/transfer） |

---

## 4. mpv 的 HDR / Dolby Vision 能力（手册原文摘录）

- `track-list/N/dolby-vision-profile`、`track-list/N/dolby-vision-level`
  （`DOCS/man/input.rst`）：

  > Dolby Vision profile and level. May not be available if the container does not provide this information.

- `vf format` 的 `dolbyvision=yes|no` 与 `enhancement-layer=yes|no`（`DOCS/man/vf.rst`）：

  > `dolbyvision=yes|no` — Whether or not to include Dolby Vision metadata (default: yes). If disabled, any Dolby Vision metadata will be stripped from frames.
  >
  > `enhancement-layer=yes|no` — Whether or not to apply the image enhancement layer (default: yes). … Currently this controls Dolby Vision Profile 7 FEL application.

- `--target-colorspace-hint-mode=source-dynamic`（`DOCS/man/options.rst`）：

  > The same as `source`, but uses dynamic per-scene metadata instead of static HDR10. This is experimental … uses that information to produce HDR10 with per-scene luminance values.

- `format` 滤镜另有 `colormatrix=dolbyvision`、`primaries`、`light`、`max-luma` 等色彩选项。

**本机没有任何 DV 编码器**（x265 的 `--dolby-vision-rpu` 需要 libx265，本机未编译），
因此 DV 样本全部来自 FFmpeg FATE 测试集（见 §6），不是自产。

---

## 5. 自产样本（`results/codecs/media/`）

720p、2 秒、30fps（60 帧），源为 `testsrc2` + `smptebars` 以 `blend=average` 混合（有运动、颜色多）。
每条都是独立 ffmpeg 调用，`ffprobe` 记录实际格式（`media/*.probe.txt`）：

| 文件 | 大小 | codec / profile | pix_fmt | 帧数 |
|---|---:|---|---|---:|
| h264_nvenc_nv12.mp4 | 994 KB | h264 / High | yuv420p | 60 |
| hevc_nvenc_nv12.mp4 | 722 KB | hevc / Main | yuv420p | 60 |
| hevc_nvenc_p010.mp4 | 698 KB | hevc / Main 10 | yuv420p10le | 60 |
| h264_vulkan.mp4 | 1.26 MB | h264 / High | yuv420p | 60 |
| hevc_vulkan.mp4 | 707 KB | hevc / Main | yuv420p | 60 |
| ffv1_gbrp.mkv | 3.80 MB | ffv1 | bgr0（RGB） | N/A（mkv 无 nb_frames） |
| ffv1_yuv444p10.mkv | 8.52 MB | ffv1 | yuv444p10le | N/A |
| ffv1_vulkan.mkv | 6.46 MB | ffv1 | bgr0 | N/A |
| prores_ks_yuv422p10.mov | 10.9 MB | prores / HQ | yuv422p10le | 60 |
| mpeg2video_yuv420p.mpg | 1.18 MB | mpeg2video / Main | yuv420p | N/A |
| hevc_nvenc_p010_hdr10.mp4 | 708 KB | hevc / Main 10 | yuv420p10le，bt2020 / **smpte2084** / bt2020nc | 60 |

生成失败 3 条（AV1 编码，硬件能力不足）：

```
[av1_nvenc] Codec not supported
[av1_nvenc] No capable devices found
[av1_vulkan] Device does not support encoding av1!
```

---

## 6. Dolby Vision 样本与实测

### 6.1 样本（FFmpeg FATE，`https://fate-suite.ffmpeg.org/mov/`）

| 文件 | 大小 | 分辨率 | 帧 | `DOVI configuration record` |
|---|---:|---|---:|---|
| dovi-p5.mp4 | 4.1 KB | 1920x1080 | 10 | profile **5**、level 4、rpu=1、el=0、bl_compat=0、**full range** |
| dovi-p7.mp4 | 9.0 KB | 1920x1080 | 10 | **无 side_data**（mp4 容器未暴露 DOVI 记录；mpv 属性为 unavailable） |
| dovi-p81.mp4 | 3.9 KB | 1920x1080 | 10 | profile **8**、level 4、rpu=1、el=0、bl_compat=1（=8.1） |
| dovi-p7-hvce.mp4 | 668 KB | 3840x2160 | 1 | profile **7**、level 6、rpu=1、**el=1**、bl_compat=6 |

> 注意：这些是测试用极短片段（p5/p7/p81 只有 10 帧，p7-hvce 只有 1 帧），用于验证解码/元数据路径，
> 不用于画质评估。`dovi-p7.mp4` 在 mp4 里没有 DOVI box，故 mpv 读不到 profile——这不是 mpv 的问题。

### 6.2 mpv 属性读取（`97-dv-prop.sh`，`--vo=null`）

| 样本 | `track-list/0/dolby-vision-profile` | level |
|---|---|---|
| dovi-p5.mp4 | **5** | 4 |
| dovi-p7.mp4 | (unavailable) | (unavailable) |
| dovi-p81.mp4 | **8** | 4 |
| dovi-p7-hvce.mp4 | **7** | 6 |

### 6.3 播放矩阵（`97-dv-play.sh`，48→6 帧，gpu-next/Vulkan，离屏窗口）

12 种组合（4 样本 × hwdec no/nvdec/vulkan）**全部 rc=0**，`dv_lines` 为日志中 DV 相关行数：

| 样本 | no | nvdec | vulkan |
|---|---|---|---|
| p5 | rc0 / software / 14 行 | rc0 / nvdec / 14 | rc0 / vulkan / 14 |
| p7 | rc0 / software / 6 | rc0 / nvdec / 6 | rc0 / vulkan / 6 |
| p81 | rc0 / software / 14 | rc0 / nvdec / 14 | rc0 / vulkan / 14 |
| p7-hvce | rc0 / software / 16 | rc0 / nvdec / 16 | rc0 / vulkan / 16 |

关键日志（软件与 nvdec 都保留 DV 元数据）：

```
[lavf] Found Dolby Vision config record: profile 8 level 4
[lavf] Dolby Vision Profile 7 splitter: BL stream 0, virtual EL stream 1 (dependent_track).
[vd] Decoder format: 1920x1080 [0:1] yuv420p10 dolbyvision/bt.2020/pq/limited/auto ...
[vd] Decoder format: 1920x1080 [0:1] cuda[p010]   dolbyvision/bt.2020/pq/limited/auto ...
[vd] Decoder format: 1920x1080 [0:1] vulkan[p010] dolbyvision/bt.2020/pq/limited/auto ...
```

即：**软件、nvdec、vulkan 三条解码路径都把 `dolbyvision` 作为色彩空间标记传给 gpu-next**，
P7 的双层结构由 lavf 拆成 BL + 虚拟 EL（dependent track）。

### 6.4 输出是否随 DV 元数据变化（截图 md5）

用 `--pause` + `shot_pause.lua` 截取 VO 输出（gpu-next/Vulkan，`--screenshot-sw=no`）：

| 样本 | `dolbyvision=yes` | `dolbyvision=no` | 结论 |
|---|---|---|---|
| p5 | `6f665d16…` | `867c31e7…` | **不同** → DV 元数据参与渲染 |
| p81 | `56a86f97…` | `e92c1182…` | **不同** |
| p7-hvce | `7f7f72d9…` | `592c1f18…` | **不同** |
| p7-hvce（`enhancement-layer` yes/no） | `7f7f72d9…` | `7190fea7…` | **不同** → P7 FEL 实际被应用 |

同一样本的 `yes` 截图在不同批次跑出相同 md5，说明取帧确定；`no` 的差异来自元数据被剥离后的 tone-mapping 分支。

---

## 7. 逐编码播放（`97-codec-play.sh` → `results/codecs/play.tsv`）

15 个文件（11 个自产 + 4 个矩阵样本）× hwdec `no|nvdec|vulkan` = 45 条，
`--vo=gpu-next --gpu-api=vulkan --frames=48`，**全部 rc=0，实际播放 45–48/48 帧**。

| 文件 | codec / pix_fmt | no | nvdec | vulkan |
|---|---|---|---|---|
| h264_nvenc_nv12.mp4 | h264 / yuv420p | software | nvdec | vulkan |
| h264_vulkan.mp4 | h264 / yuv420p | software | nvdec | vulkan |
| hevc_nvenc_nv12.mp4 | hevc / yuv420p | software | nvdec | vulkan |
| hevc_nvenc_p010.mp4 | hevc / yuv420p10le | software | nvdec | vulkan |
| hevc_nvenc_p010_hdr10.mp4 | hevc PQ / yuv420p10le | software | nvdec | vulkan |
| hevc_vulkan.mp4 | hevc / yuv420p | software | nvdec | vulkan |
| ffv1_gbrp.mkv | ffv1 / bgr0 | software | software | vulkan |
| ffv1_vulkan.mkv | ffv1 / bgr0 | software | software | vulkan |
| ffv1_yuv444p10.mkv | ffv1 / yuv444p10le | software | software | vulkan |
| prores_ks_yuv422p10.mov | prores / yuv422p10le | software | software | vulkan |
| mpeg2video_yuv420p.mpg | mpeg2video / yuv420p | software | software | software |
| av1_1080p.webm（matrix） | av1 / yuv420p | software | nvdec | vulkan |
| vp9_2160p.mkv（matrix） | vp9 / yuv420p | software | nvdec | vulkan |
| vp9_2160p10bit.mkv（matrix） | vp9 / yuv420p10le | software | nvdec | vulkan |
| hevc_1080p10bit.mkv（matrix） | hevc / yuv420p10le | software | nvdec | vulkan |

**没有 rc≠0 的行**；`decoder=software` 的行都是“该 hwdec 本来就不支持此编码”或“不在白名单”：

- `prores` / `ffv1` 在 `nvdec` 下只能是软件（nvdec 无对应解码器），`vulkan` 下成功硬解；
- `mpeg2video` 三种 hwdec 都是软件——`mpeg2video` 不在默认 `--hwdec-codecs` 列表；
- `hwdec=no` 全部软件，符合预期。

日志中没有出现 `[autoconvert]`、`Filter error`、`Could not import`、`Could not initialize video chain`、`device lost`。

---

## 8. 窗口策略（测试基建）

`--window-minimized=yes` + `--gpu-api=vulkan` 在本机会 **`Could not initialize video chain.`**（VO 建不出来，
rc=2、无渲染），因此所有 Vulkan 测试统一改为：

```
--focus-on=never --geometry=4000:3000 --no-border
```

窗口放到屏幕外，不抢焦点、不挡视线，渲染/截图/日志正常；`--vo=null` 的纯解码探针无需窗口。
D3D11 路径（`--hwdec=d3d11va --gpu-api=d3d11`）可以正常使用 `--window-minimized=yes`。

---

## 9. 附：文件索引

| 路径 | 内容 |
|---|---|
| `results/codecs/decoders.txt` / `encoders.txt` / `hwaccels.txt` | ffmpeg 原始清单 |
| `results/codecs/_classify.py` | 分类统计脚本 |
| `results/codecs/media/` | 自产样本 + 每条 `*.probe.txt` / `*.log` |
| `results/codecs/dv/` | DV 样本、`dv-play.tsv`、逐组合日志与截图 |
| `results/codecs/play.tsv`、`play/` | 逐编码播放结果与日志 |
| `97-gen-media.sh`、`97-codec-play.sh`、`97-probe-dv.sh`、`97-dv-prop.sh`、`97-dv-play.sh`、`97-dv-extra.sh`、`97-d3d11va.sh` | 可复现脚本 |
