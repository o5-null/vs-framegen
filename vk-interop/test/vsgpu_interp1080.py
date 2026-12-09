"""1080p 插帧耗时（会话表面复用后的实测）。"""
import time
import vapoursynth as vs

core = vs.core
core.std.LoadPlugin(path="E:/code/dlssg-vfi/vs-dlssg/bin/vsgpucopy.dll")
W, H = 1920, 1080
src = core.std.BlankClip(width=W, height=H, format=vs.YUV420P8, length=32, color=[60, 128, 128])
big = core.vsgpucopy.Interp(src)
big.get_frame(1)
t0 = time.perf_counter()
n_odd = 0
for n in range(1, big.num_frames, 2):
    big.get_frame(n)
    n_odd += 1
dt = (time.perf_counter() - t0) * 1000.0
print("1080p: %d interpolated frames, %.2f ms each" % (n_odd, dt / n_odd))
