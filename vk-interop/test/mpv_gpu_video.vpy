# 真实视频的 GPU 输出测试：输入走 mpv 解码帧，处理仍在 VS 里，仅在末尾 GPUUpload
import vapoursynth as vs
core = vs.core

clip = video_in
# 只在最后让帧驻留 GPU，前面全部保持原来的 CPU 处理方式
clip = core.std.GPUUpload(clip)
clip.set_output()
