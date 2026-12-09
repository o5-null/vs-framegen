"""gpu-in 定向实验：只让 VS 在自己的 GPU 上读导入的平面并写出自有帧。

std.Lut 的恒等表在 GPU 路径上要采样输入的平面缓冲，用来复现
「GPU 滤镜读导入平面就 DEVICE_LOST」。
"""
import vapoursynth as vs

core = vs.core
clip = core.std.Lut(video_in, planes=[0], lut=list(range(256)))
clip.set_output()
