import vapoursynth as vs
core = vs.core
core.std.LoadPlugin(r"E:/code/dlssg-vfi/vs-dlssg/bin/vdlssg_r82.dll")
parts = []
for i in range(8):
    parts.append(core.std.BlankClip(width=320, height=180, length=1, format=vs.YUV420P8,
                                    color=[(16 + i * 3) % 220, 128, 128]))
src = core.std.Splice(parts, mismatch=True)
out = core.vdlssg.FrameGen(src, multi=2, gpu=0, log=0)
vals = []
for n in range(6):
    f = out.get_frame(n)
    vals.append(f[0][0, 0])
print("input frames: 16,19,22,25 ...; out luma samples:", vals)
print("num frames:", out.num_frames)
