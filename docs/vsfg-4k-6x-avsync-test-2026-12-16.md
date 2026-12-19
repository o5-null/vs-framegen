# 4K 6× 实际播放 A-V 同步测试（2026-12-16）

## 环境
- 播放器包：`E:\code\dlssg-vfi\dev\mpv`（mpv v0.42.0-269-gafd386480），真实窗口（vo=gpu-next）。
- mpv.conf：`hwdec=auto`（日志实际走 d3d11va）、`video-sync=display-resample`、`interpolation=yes`、`ao=wasapi`、`keep-open=yes`。
- 显示：RTX 3080，2560x1440 @ 180Hz。
- 素材：`E:\code\dlssg-vfi\测试数据\阿哈角色PV 4k.mkv`（vp9 3840x1632 30fps + aac 2ch 44100Hz），`--start=10 --length=10`。

## 倍数控制
- `k7f_multi.lua` 启动时从 `portable_config/_cache/k7f_multi.json` 恢复倍数并写入 vf 的 `user-data`（`multi=N`），优先级 user_data > 环境变量，所以 `VDLSSG_MULTI=6` / `VVFG_MULTI=6` 会被缓存值 3 覆盖。
- 测试时临时把 `_cache/k7f_multi.json` 改为 `{"multi":6}`，测完恢复 `{"multi":3}`（备份 `work/k7f_multi.json.bak`）。vpy 摘要确认生效：`multi=6 · … · 就绪 out=3840x1632 @ 180 fps · ×6`。

## 方法
- 脚本 `work/play_avsync.js`：spawn `mpv.com`，参数 `--vf=vapoursynth=~~/vs/<vpy>`，`--term-status-msg=T=${=time-pos};AV=${=avsync};VFPS=${=estimated-vf-fps};DROP=${=frame-drop-count}`，检测到播到 `start+length` 后 1.2s 用 `taskkill /T /F` 结束进程。
- 注意：mpv 每次播完后退出阶段挂起（auto_profiles 恢复 profile 后无 uninit 日志），必须强杀；与 A-V 无关，但会影响自动化测试。
- `avsync` 定义（mpv `player/video.c:658`）：`a_pos - video_pts`，正值 = 视频落后音频。

## 结果（10 秒播放窗口）

| 场景 | AV（video 落后音频） | DROP 累计 | 结论 |
|---|---|---|---|
| vdlssg multi=6（180fps） | 0 → 0.674s，约 +0.10s/s 持续增长 | 1598 | 不同步，视频持续落后 |
| vvfg multi=6（180fps） | 0 → 2.886s（16s 处），约 +0.38s/s；16s 后 mpv 跳帧追回 0 | 1635 | 严重不同步 |
| vdlssg multi=3（90fps） | 全程 ≈0（max 7.5e-5） | 1 | 正常同步 |
| vvfg multi=3（90fps） | 前 7s ≈0；17s 起落后，19.5s 达 0.24s | 130 | 后段出现落后 |

逐秒 AV（vvfg6）：t=10s 0.38，11s 0.71，12s 1.29，13s 1.71，14s 2.09，15s 2.52，16s 2.89 → 之后 0。
逐秒 AV（vdlssg6）：t=11s 0.06，13s 0.17，15s 0.31，17s 0.53，18s 0.67，19s 0.66。

## 结论
1. 4K 6× 实际播放确实出现 A-V 不同步（视频落后音频）：vdlssg 10 秒落后 0.67s，vvfg 落后 2.89s。
2. 根因是引擎输出帧率低于目标 180fps：此前实测 4K 6× vdlssg 约 160fps、vvfg 约 112fps（均低于 180fps 预算 5.56ms/输出帧），视频时钟慢于音频时钟，mpv 丢帧（DROP 每秒约 160）也追不平。漂移速率与引擎能力吻合：vdlssg (1-160/180)≈0.11 s/s，vvfg (1-112/180)≈0.38 s/s。
3. 4K 3×（90fps）vdlssg 全程同步；vvfg 后段（17s 起）也可能掉到 90fps 以下。
4. 若要 4K 6× 正常同步，需要把单输出帧耗时压到 5.56ms 以内（vvfg 主要瓶颈是 unpack `YuvRowWriter::writeBlock`，vdlssg 主要是 eval/upload/gpu/copy）。

## 补充：可行倍数边界与 `--video-sync=audio`
- vdlssg multi=4（120fps）：AV 全程 ≈0（max 0.0053），DROP 1，**可用**。
- vvfg multi=4（120fps）：AV 持续增长（约 +0.035s/s），19s 达 0.32s，DROP 990，**仍落后**。
- `--video-sync=audio` 对 6× 无效：vdlssg AV 仍涨到 1.07s（18s 后跳回 0），vvfg 涨到 2.91s（16s 后跳回 0）。瓶颈在滤镜出帧速率，mpv 无法靠丢帧追平。
- 因此 4K 下当前可用上限：vdlssg ≤4×（120fps，引擎 160fps 有 33% 余量），vvfg ≤3×（90fps，局部片段仍会掉到 0.24s 落后；2× 应稳）。

## 文件
- `work/play_avsync.js`（测试脚本）
- `work/play-vdlssg6.log`、`work/play-vvfg6.log`、`work/play-vdlssg3.log`、`work/play-vvfg3.log`、`work/play-vdlssg4.log`、`work/play-vvfg4.log`、`work/play-vdlssg6-audio.log`、`work/play-vvfg6-audio.log`
- `work/k7f_multi.json.bak`（原 `{"multi":3}`，已恢复）
