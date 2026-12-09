# GPU 驻留常量脚本：整帧都是常量，便于逐字节校验导出路径
# 输入恒定颜色 -> GPUUpload -> GPU BoxBlur（常量模糊仍是常量）-> 不下载，保持 GPU 驻留
import vapoursynth as vs

core = vs.core
src = core.std.BlankClip(width=640, height=360, length=6,
                         format=vs.YUV420P8, color=[100, 128, 128])
clip = core.std.BoxBlur(core.std.GPUUpload(src), hradius=8, hpasses=2)
clip.set_output()
