# 对照路径：GPU 处理完再显式下载回 CPU（等价于没有互操作时的行为）
import vapoursynth as vs
core = vs.core

clip = video_in
clip = core.std.GPUUpload(clip)
clip = core.std.GPUDownload(clip)   # 没有零拷贝时的额外回读
clip.set_output()
