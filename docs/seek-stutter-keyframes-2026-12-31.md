# 快进快退卡顿：VFI 链与 mpv hr-seek 的交互（2026-12-31）

## 现象

开着补帧预设（VFG 等 VapourSynth 滤镜链）时，快进快退/拖时间轴会卡 0.4–2 秒；
关掉滤镜时同一操作只要几十到一百多毫秒。

## 根因

mpv 的精确 seek（hr-seek）会从目标前的关键帧开始解码，并把**中间每一帧**都送过
`vo_c->filter`（含 `vf_vapoursynth`），到 `player/video.c:527` 才按 `img->pts < hrseek_pts`
丢弃：

- `player/playloop.c:334-337`：`exact` seek 与绝对 seek 在 `hr-seek=default` 下都会进 hr 路径；
  `--hr-seek=no` 也管不住带 `exact` 标志的 seek（uosc 发的就是 `absolute+exact`）。
- `filters/f_decoder_wrapper.c:958-971`：`hr-seek-framedrop` 只在 packet 层丢包，
  实测 `--hr-seek-framedrop=yes/no` 对 `hwdec=vulkan` 无差别。
- 中间帧数 = 「关键帧 → 目标」间距（这类 30fps 素材约 2–6 秒 ≈ 几十到两百多源帧），
  VFG 每源帧约 5ms × 2 倍输出 → 正好对上实测的 0.4–2 秒。

## 实测（dev\mpv + MEMC_VFG_NV.vpy + 1080p + gpu-next/vulkan，真实窗口播放）

| 情况 | seek 到画面首帧 |
|---|---|
| 无 VF（对照） | 44–186 ms |
| VFG + `absolute+exact`（uosc 拖时间轴、UP/DOWN ±1 exact） | 400–1900 ms |
| VFG + `absolute+keyframes` | 145–548 ms |
| VFG + 相对 `seek ±5`（LEFT/RIGHT，非精确） | 17–630 ms |

VFG 每帧日志（`user-data="log=true"`）显示每次 exact seek 后 VS 链要处理 100–250 个源帧，
确认了上面的路径。每次重建 VS 图不是主因：VFG 模板 3ms（引擎 session 跨滤镜保留），
新图首帧才 4–5ms；旧 aji 路径约 110ms（`AjiEngine::init` 每次重建）。

## 已做的缓解（方案 1：关键帧 seek）

- `mpv-playkit\portable_config\scripts\uosc\elements\Timeline.lua`
  - `Timeline:set_from_cursor()`：拖动/点击时间轴统一发 `absolute+keyframes`
    （原来只有移动速度 > 30s/s 才 keyframes，慢拖发 `absolute+exact`）。
  - 章节点跳转也改 `absolute+keyframes`。
- `mpv-playkit\portable_config\input_uosc.conf`：`UP`/`DOWN` 的 `seek ∓1 exact` 去掉 `exact`，
  变相对关键帧 seek（注释同步改）。
- 同步到 `dev\mpv` 与 `vk-interop\dev\mpv-playkit-resident` 的对应文件。
- 代价：落点只能到最近关键帧（±几帧~几秒），不再精确到目标时间；
  `exact` 之前的「精确跳 1 秒」语义也没了。

## 后续（根治，未做）

要既精确又快，需要在 mpv 里打 the-database/mpv 的 `skip-seek-pre-target` 类补丁：
让 seek 目标前的帧在进 filter 链之前就丢弃。`dev\mpv` 用的是 shinchiro 官方构建修不了，
只有自维护 mpv（`vk-interop\mpv-src` fork）能改；改完后 `Timeline.lua` / `input_uosc.conf`
的 keyframe 改动可以回退到 `absolute+exact`。

## 复现脚本

`.scratch\seek_lat\`：`seek_probe2.lua`（绝对 seek，`SEEK_FLAGS` 环境变量选 flags）、
`seek_probe3.lua`（相对 seek）、`run_probe.py`、`probe_vfg_log.py`。
