# 空链：不碰 GPU，只让 vapoursynth 过滤器挂着（CPU 路径）。
# 用来分离「VS 核心重建」本身 与 「VS Vulkan 显存/导出」两件事。
import vapoursynth as vs
core = vs.core
clip = video_in
clip.set_output()
