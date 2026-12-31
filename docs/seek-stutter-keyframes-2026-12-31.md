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

## 根治：interop mpv 补丁（已在 `vk-interop\mpv-src` 打完，2026-12-31）

在自维护的 interop mpv（`vk-interop\mpv-src`，本包 `vk-interop\dev\mpv-playkit-resident`）
里实现了「seek 目标前的帧在进 filter 链之前丢弃」，不再依赖关键帧 seek：

- `filters/f_decoder_wrapper.c` / `.h`：新增 `mp_decoder_wrapper_set_skip_prefilter_pts()`。
  `read_frame()` 输出到 `process_output_frame()` 之后、`mp_pin_in_write()` 之前，若
  `mpframe.pts < skip_prefilter_pts - 0.005` 则丢弃（只保留最新一帧作为 EOF 回退，
  防止解码到文件尾仍未到目标时 `video.c` 拿不到 saved_frame）。
- `player/playloop.c`：`mp_seek()` 的 hr-seek 分支在原有
  `mp_decoder_wrapper_set_start_pts()` 旁一并设置 skip 阈值（`hrseek_backstep` 时禁用），
  非 hr-seek 分支清掉阈值；`reset_decoder()` 也会复位。
- 效果：VFG 链再也不会处理关键帧→目标之间的中间帧；patch 前每次 exact seek 喂给
  VS 链 ~3096 个输入帧，patch 后 soft reset → target reached 之间 0 输入帧。

### 实测（`vk-interop\dev\mpv-playkit-resident`，`--hwdec=vulkan --vo=gpu-next`,
### `MEMC_VFG_NV.vpy` Resident=2，`SEEK_FLAGS=absolute+exact`，seek_probe2.lua）

| 目标 | 补丁前 seek→首帧推进 | 补丁后 seek→首帧推进 |
|---|---|---|
| 5s | 5706 ms | 1306 ms |
| 8s | 4910 ms | 939 ms |
| 3s | 3918 ms | 950 ms |
| 10s | 3829 ms | 855 ms |

补丁后剩余约 0.3–0.4s 是 hr-seek 起步 + 解码到目标（`skip_prefilter: target reached`
距离 seek 约 30–170 ms），另有约 300ms 首帧进 VO / 显示同步开销。
日志见 `.scratch\seek_lat\interop_unpatched.log` 与 `interop_patched.log`。

### 配置回退

因为 interop 包里的 mpv 已带补丁，`vk-interop\dev\mpv-playkit-resident\portable_config\`
的 `Timeline.lua`（时间轴/章节点）与 `input_uosc.conf`（UP/DOWN ±1s）已回退为
`absolute+exact` / 精确 ±1 秒。`mpv-playkit` 模板和 `dev\mpv`（shinchiro 官方构建，
无补丁）仍保留关键帧 seek 缓解。

## CPU 版（`dev\mpv`，Resident=0）各引擎 seek 实测（2027-01-01）

条件：`1920x816 30fps 阿哈角色PV`，`--hwdec=vulkan --vo=gpu-next --gpu-api=vulkan`，
probe2 目标 5/8/3/10 秒各一次，去掉首次（冷启动套着 VapourSynth 懒初始化，FSR4 初始化约 16 s、
LSFG 4.0 约 6.8 s、ANR 约 4.8 s、XESS 约 3.6 s、FLYHIGH 约 2 s）后的稳态 `SEEK_FRAME` 延迟：

| 引擎（vpy 默认参数） | `absolute+keyframes`（当前 uosc 行为） | `absolute+exact`（uosc 原行为） |
|---|---|---|
| LSFG 3.1 | 127–151 ms | 181–477 ms |
| LSFG 4.0 | 131–157 ms | 232–716 ms |
| MVT_LQ | 155–205 ms | 332–865 ms |
| RIFE AJI | 243–270 ms | 634–2212 ms |
| VFG NV | 134–159 ms | 385–1463 ms |
| ANR | 150–166 ms | 1108–4998 ms |
| FLYHIGH | 165–274 ms | 2196–10058 ms |
| FSR4 | 132–150 ms | 642–2677 ms |
| XESSFG NV（sm86 代理） | 137–150 ms | 268–874 ms |
| DLSSG NV（默认 mfg） | 当前包里无法初始化：`provider mfg: no candidate under dlss45 passed identity/version inspection` | 同左 |
| DLSSG NV（`VDLSSG_PROVIDER=sm86`，Multi=3） | 139–157 ms | 327–1234 ms |

原始日志：`.scratch\seek_lat\cpu_seek\*`；批跑脚本：`.scratch\seek_lat\run_cpu_engines.ps1`。

## 复现脚本

`.scratch\seek_lat\`：`seek_probe2.lua`（绝对 seek，`SEEK_FLAGS` 环境变量选 flags）、
`seek_probe3.lua`（相对 seek）、`run_probe.py`、`probe_vfg_log.py`、`run_cpu_engines.ps1`。
