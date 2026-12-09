"""10 bit 取值域与 1080p 性能：确认 16 bit 容器里的数值范围，并量 Copy/ToRGB 的耗时。"""
import time
import vapoursynth as vs

core = vs.core
core.std.LoadPlugin(path="E:/code/dlssg-vfi/vs-dlssg/bin/vsgpucopy.dll")

# ---- 10 bit：受限范围黑/白应映射到 0 和 1
W, H = 64, 32
steps = [(64, 512, 512), (940, 512, 512), (502, 400, 600)]
blocks = [core.std.BlankClip(width=8, height=H, format=vs.YUV420P10, color=[y, u, v])
          for y, u, v in steps]
c10 = core.std.StackHorizontal(blocks)
f = core.std.GPUDownload(core.vsgpucopy.ToRGB(c10, matrix=1)).get_frame(0)
for x, tag in ((4, "black"), (12, "white"), (20, "mid")):
    vals = [f[0][0, x], f[1][0, x >> 1], f[2][0, x >> 1]]
    print(tag, "G,B,R =", ["%.4f" % v for v in vals])

# ---- 1080p 性能：30 帧，Copy 与 ToRGB 都只跑 GPU 侧
W2, H2, N = 1920, 1080, 30
src = core.std.BlankClip(width=W2, height=H2, format=vs.YUV420P8, length=N)
for name, clip in (("pass", src), ("Copy", core.vsgpucopy.Copy(src)),
                   ("ToRGB", core.vsgpucopy.ToRGB(src, matrix=1))):
    t0 = time.perf_counter()
    for n in range(N):
        clip.get_frame(n)
    dt = time.perf_counter() - t0
    print("%-6s %.2f ms/frame" % (name, dt * 1000.0 / N))
