# 只验证输入侧导入：用一个 CPU 滤镜把 GPU 帧拉回内存，输出节点因此在 CPU
import vapoursynth as vs
core = vs.core

clip = core.std.Invert(video_in)
clip.set_output()
