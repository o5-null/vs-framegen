# 一拍二：vvfg 跨组插值验证（组 [V,V] 的 4 个输出帧应逐步过渡到下一张 H）。
import vapoursynth as vs

core = vs.core
core.std.LoadPlugin(r"E:/code/dlssg-vfi/vs-dlssg/bin/vvfg.dll")
core.std.LoadPlugin(r"E:/code/dlssg-vfi/vs-dlssg/bin/vsgpucopy.dll")


def ramp(vertical):
    strips = [core.std.BlankClip(width=8, height=8, length=1, format=vs.YUV420P8,
                                 color=[v, 128, 128])
              for v in range(8, 256, 8)]
    stack = core.std.StackVertical(strips) if vertical else core.std.StackHorizontal(strips)
    return core.resize.Point(stack, width=640, height=360, format=vs.YUV420P8)


v, h = ramp(True), ramp(False)
src = core.std.Splice([v, v, h, h])
gpu = core.std.GPUUpload(src)
gpu = core.vsgpucopy.Cadence(gpu, cadence_threshold=0.005)
fg = core.vvfg.FrameGen(gpu, multi=2, resident=2, scene_threshold=0.0, duplicate_threshold=0.0)
out = core.std.GPUDownload(fg)
print("frames", out.num_frames)
vals = []
for n in range(out.num_frames):
    f = out.get_frame(n)
    # V 沿 y 变、H 沿 x 变：取竖线上的两个点与横线上的一个点
    vals.append((f[0][0, 180], f[0][320, 0], f[0][320, 180]))
print("samples (x=320,y=0 / x=320,y=200 / x=600,y=300):")
for n, t in enumerate(vals):
    print(n, t)
