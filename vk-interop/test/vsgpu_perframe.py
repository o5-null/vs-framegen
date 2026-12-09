"""1080p ToRGB 逐帧耗时：看是否前几帧慢（新分配）随后回落到核成本。"""
import time
import vapoursynth as vs

core = vs.core
core.std.LoadPlugin(path="E:/code/dlssg-vfi/vs-dlssg/bin/vsgpucopy.dll")
src = core.std.BlankClip(width=1920, height=1080, format=vs.YUV420P8, length=64)
rgb = core.vsgpucopy.ToRGB(src, matrix=1)
copy = core.vsgpucopy.Copy(src)
for name, clip in (("Copy", copy), ("ToRGB", rgb)):
    times = []
    for n in range(32):
        t0 = time.perf_counter()
        clip.get_frame(n)
        times.append((time.perf_counter() - t0) * 1000.0)
    print(name, "first=%.2f" % times[0], "second=%.2f" % times[1],
          "avg(8:32)=%.2f" % (sum(times[8:]) / 24.0), "max=%.2f" % max(times))
