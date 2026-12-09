# GPU 驻留输出脚本：输入 video_in，上传后在 GPU 上模糊，故意不 GPUDownload，
# 由 vspipe / mpv 的 VSScript 决定是否自动下载。
import vapoursynth as vs

core = vs.core
try:
    clip = video_in
except NameError:
    clip = core.std.BlankClip(width=1920, height=816, format=vs.YUV420P8, length=5)

gpu = core.std.BoxBlur(core.std.GPUUpload(clip), hradius=8, hpasses=2)
gpu.set_output()
