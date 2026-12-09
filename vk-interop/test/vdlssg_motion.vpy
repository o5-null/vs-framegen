import vapoursynth as vs
core = vs.core
core.std.LoadPlugin(r"E:/code/dlssg-vfi/vs-dlssg/bin/vdlssg_r82.dll")

# 每帧亮度递增，模拟持续运动，让 DLSS-G 真正插帧
parts = []
for i in range(60):
    parts.append(core.std.BlankClip(width=1280, height=720, length=1, format=vs.YUV420P8,
                                    color=[(16 + i * 3) % 220, 128, 128]))
src = core.std.Splice(parts, mismatch=True)
out = core.vdlssg.FrameGen(src, multi=2, gpu=0, log=1)
out.set_output()
