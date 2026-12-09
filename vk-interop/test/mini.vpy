import vapoursynth as vs
core = vs.core
clip = core.std.BlankClip(width=320, height=180, format=vs.YUV420P8, length=10)
clip = core.std.FlipVertical(clip)
clip.set_output()
