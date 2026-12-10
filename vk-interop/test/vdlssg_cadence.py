# 一拍二：vdlssg 是否和 vvfg 一样按组插值（组 [V,V] 的 4 个输出应为 V,V,mid,mid）。
import vapoursynth as vs

core = vs.core
core.std.LoadPlugin(r"E:/code/dlssg-vfi/vs-dlssg/bin/vdlssg.dll")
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
gpu = core.vsgpucopy.Scene(gpu, scene_threshold=0.12)
gpu = core.vsgpucopy.Cadence(gpu, cadence_threshold=0.005)
fg = core.vdlssg.FrameGen(gpu, multi=2, resident=2, scene_threshold=0.0, duplicate_threshold=0.0)
out = core.std.GPUDownload(fg)
print("frames", out.num_frames)
for n in range(out.num_frames):
    f = out.get_frame(n)
    print(n, f[0][0, 180], f[0][320, 0])
