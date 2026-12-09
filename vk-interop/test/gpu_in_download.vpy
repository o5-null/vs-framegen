# 定向实验：VS 读导入帧，但输出显式下载回 CPU（不走 vsxexport 到 VO 的通道）
import vapoursynth as vs
core = vs.core

clip = core.std.Invert(video_in)
clip = core.std.GPUDownload(clip)
clip.set_output()
