import vapoursynth as vs
core = vs.core
src = core.std.BlankClip(width=1920, height=816, length=30, format=vs.YUV420P8, color=[100, 128, 128])
clip = core.std.GPUUpload(src)
clip = core.std.BoxBlur(clip, hradius=64, hpasses=3, vradius=64, vpasses=3)
clip.set_output()
