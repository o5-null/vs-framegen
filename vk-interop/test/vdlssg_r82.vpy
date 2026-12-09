import vapoursynth as vs
core = vs.core
core.std.LoadPlugin(r"E:/code/dlssg-vfi/vs-dlssg/bin/vdlssg_r82.dll")

src = core.std.BlankClip(width=1280, height=720, length=60, format=vs.YUV420P8, color=[80, 128, 128])
out = core.vdlssg.FrameGen(src, multi=2, gpu=0, log=1)
out.set_output()
