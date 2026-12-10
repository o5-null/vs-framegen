# Cadence 自检：一拍二 / 一拍三的重复组是否按预期标出。
import vapoursynth as vs

core = vs.core
core.std.LoadPlugin(r"E:/code/dlssg-vfi/vs-dlssg/bin/vsgpucopy.dll")


def ramp(vertical):
    strips = [core.std.BlankClip(width=8, height=8, length=1, format=vs.YUV420P8,
                                 color=[v, 128, 128])
              for v in range(8, 256, 8)]
    stack = core.std.StackVertical(strips) if vertical else core.std.StackHorizontal(strips)
    return core.resize.Point(stack, width=640, height=360, format=vs.YUV420P8)


v, h = ramp(True), ramp(False)
# 一拍二：A A | B B | C C
src = core.std.Splice([v, v, h, h, v, v])
s = core.vsgpucopy.Cadence(core.std.GPUUpload(src), cadence_threshold=0.005)
d = core.std.GPUDownload(s)
for n in range(d.num_frames):
    f = d.get_frame(n)
    print(n, f.props.get("_CadenceStart"), f.props.get("_CadenceRun"))
print("expect: (0,2) (0,2) (2,2) (2,2) (4,2) (4,2)")

# 一拍三：A A A | B B B
src3 = core.std.Splice([v, v, v, h, h, h])
d3 = core.std.GPUDownload(core.vsgpucopy.Cadence(core.std.GPUUpload(src3)))
flags = [(d3.get_frame(n).props.get("_CadenceStart"), d3.get_frame(n).props.get("_CadenceRun"))
         for n in range(d3.num_frames)]
print("on-three:", flags)
assert flags == [(0, 3)] * 3 + [(3, 3)] * 3, flags
print("OK")
