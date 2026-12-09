"""1080p 下的正确性与行跨度检查。"""
import time
import vapoursynth as vs

core = vs.core
core.std.LoadPlugin(path="E:/code/dlssg-vfi/vs-dlssg/bin/vsgpucopy.dll")
W, H = 1920, 1080

for color, tag in (([16, 128, 128], "black"), ([235, 128, 128], "white")):
    src = core.std.BlankClip(width=W, height=H, format=vs.YUV420P8, length=1, color=color)
    f = core.std.GPUDownload(core.vsgpucopy.ToRGB(src, matrix=1)).get_frame(0)
    vals = []
    for x, y in ((0, 0), (960, 540), (1919, 1079), (100, 1000)):
        vals.append("%.3f/%.3f/%.3f" % (f[0][y, x], f[1][y, x], f[2][y, x]))
    print(tag, vals)
