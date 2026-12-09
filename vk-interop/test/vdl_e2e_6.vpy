import vapoursynth as vs
core = vs.core
src = core.std.BlankClip(width=320, height=240, format=vs.YUV420P8, length=8, fpsnum=25, fpsden=1, color=[128,128,128])
out = core.vxessfg.FrameGen(src, multi=2, gpu=0)
out.set_output()
