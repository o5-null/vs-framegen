"""接入 VFG 的插帧验证：两帧亮度台阶应插出中间值，顺便量一下 720p 的耗时。"""
import time
import vapoursynth as vs

core = vs.core
core.std.LoadPlugin(path="E:/code/dlssg-vfi/vs-dlssg/bin/vsgpucopy.dll")

W, H = 1280, 720
a = core.std.BlankClip(width=W, height=H, format=vs.YUV420P8, length=1, color=[40, 128, 128])
b = core.std.BlankClip(width=W, height=H, format=vs.YUV420P8, length=1, color=[100, 128, 128])
pair = core.std.Splice([a, b])
interp = core.vsgpucopy.Interp(pair)

out = core.std.GPUDownload(interp)
vals = []
for n in range(interp.num_frames):
    f = out.get_frame(n)
    vals.append(f[0][0, W // 2])
print("frames:", interp.num_frames, "luma:", vals)

# 性能：32 帧源 -> 63 帧输出
src = core.std.BlankClip(width=W, height=H, format=vs.YUV420P8, length=32, color=[60, 128, 128])
big = core.vsgpucopy.Interp(src)
big.get_frame(1)  # 预热会话
t0 = time.perf_counter()
for n in range(1, big.num_frames, 2):
    big.get_frame(n)
dt = (time.perf_counter() - t0) * 1000.0
print("interp pairs: %d, %.2f ms per output frame" % (big.num_frames // 2, dt / (big.num_frames // 2)))
