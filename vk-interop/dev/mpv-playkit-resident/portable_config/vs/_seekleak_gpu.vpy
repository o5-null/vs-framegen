# seekleak 压测用：最简 GPU 驻留链（无引擎、无 Python 依赖），
# 用来把「VS core 每次 seek 重建 + mpv 零拷贝导入」这一层的显存开销
# 与帧生成引擎（VFG/DLSS-G）本身的开销分开。
import vapoursynth as vs

core = vs.core
clip = core.std.GPUUpload(video_in)
clip = core.std.BoxBlur(clip, hradius=8, hpasses=2)
clip.set_output()
