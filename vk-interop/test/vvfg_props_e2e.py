# vvfg props 通路验收：旧插件（内建测量）与新插件（读 GPU_SCENE 的属性）输出逐帧一致。
# 用法： python vvfg_props_e2e.py old|new
import hashlib
import sys

import vapoursynth as vs

mode = sys.argv[1] if len(sys.argv) > 1 else "new"
core = vs.core
core.std.LoadPlugin(r"E:/code/dlssg-vfi/vs-dlssg/bin/vvfg_old.dll" if mode == "old"
                    else r"E:/code/dlssg-vfi/vs-dlssg/bin/vvfg.dll")
if mode == "new":
    core.std.LoadPlugin(r"E:/code/dlssg-vfi/vs-dlssg/bin/vsgpucopy.dll")


def ramp(vertical):
    strips = [core.std.BlankClip(width=8, height=8, length=1, format=vs.YUV420P8,
                                 color=[v, 128, 128])
              for v in range(8, 256, 8)]
    stack = core.std.StackVertical(strips) if vertical else core.std.StackHorizontal(strips)
    return core.resize.Point(stack, width=640, height=360, format=vs.YUV420P8)


v, h = ramp(True), ramp(False)
# 重复对、朝向切镜、重复对：三种决策都覆盖
src = core.std.Splice([v, v, h, h, v])
gpu = core.std.GPUUpload(src)
feed = core.vsgpucopy.Scene(gpu) if mode == "new" else gpu
opts = dict(scene_threshold=0.0, duplicate_threshold=0.0) if mode == "new" else {}
fg = core.vvfg.FrameGen(feed, multi=2, **opts)
out = core.std.GPUDownload(fg)

print("mode", mode, "frames", out.num_frames)
for n in range(out.num_frames):
    f = out.get_frame(n)
    luma = bytes(f[0])
    print(n, sum(luma) // len(luma), luma[0], luma[-1], hashlib.md5(luma).hexdigest()[:12])
