# 非驻留节奏路径：CPU 内建检测应与 GPU 驻留路径给出同样的组插值。
import hashlib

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

cpu = core.vvfg.FrameGen(src, multi=2, scene_threshold=0.0, cadence_threshold=0.005)
gpu_src = core.std.GPUUpload(src)
gpu_src = core.vsgpucopy.Scene(gpu_src, scene_threshold=0.0)
gpu_src = core.vsgpucopy.Cadence(gpu_src, cadence_threshold=0.005)
gpu = core.vvfg.FrameGen(gpu_src, multi=2, resident=2, scene_threshold=0.0, duplicate_threshold=0.0)

print("frames cpu", cpu.num_frames, "gpu", gpu.num_frames)
for name, clip in (("cpu", cpu), ("gpu", gpu)):
    out = core.std.GPUDownload(clip) if name == "gpu" else clip
    print(name)
    for n in range(out.num_frames):
        f = out.get_frame(n)
        print(" ", n, f[0][0, 180], f[0][320, 0], hashlib.md5(bytes(f[0])).hexdigest()[:12])
