# 真实视频的 CPU 参考路径：不做 GPUUpload，输出节点驻留 CPU
import vapoursynth as vs
core = vs.core

clip = video_in
clip.set_output()
