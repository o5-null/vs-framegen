### 探针：真实 SR 路径的第一帧构图（不要求真显存，能把矩阵/颜色问题挡在 VO 之前）
### 用法：cd portable_config && ..\mpv.com --no-config --vf=vapoursynth=vs/MEMC_DLSSG_SR_PROBE.vpy <clip>
### 判定：出现 `[k7sfunc]` 的明细块（含"矩阵"一行）且没有 1014/1026 = 矩阵取值与
### RGB 往返都成立；若引擎初始化失败，日志会明确写出是引擎还是色彩的问题。

import vapoursynth as vs
import k7sfunc as k7f

core = vs.core

# 与 MEMC_DLSSG_NV.vpy 相同的取色与钉色顺序（CPU 帧上取，GPU 链之前）
_SrcColor = k7f.VPY_CLIP_COLOR(video_in)
video_in = k7f.color_carrier(video_in, values = _SrcColor)

# 只超分不插帧：multi=1 必须配 sr
out = k7f.FRAMEGEN_VPY(
	video_in, __file__, engine="vdlssg", fps_in=container_fps,
	user_data=None,
	multi=1, resident=0, scene=0.12, duplicate=0.0, cadence=0.0,
	preset="a", pre_h=0, gpu=None, log=True,
	sr="2x", sr_order=0, stats=False,
	stack=False,
	color=_SrcColor,
)
out.set_output()
