"""缩放测试：ToRGB 耗时是否随像素线性增长（显存分配主导）还是常数（每帧固定开销）。"""
import time
import vapoursynth as vs

core = vs.core
core.std.LoadPlugin(path="E:/code/dlssg-vfi/vs-dlssg/bin/vsgpucopy.dll")

for W, H in ((640, 360), (1280, 720), (1920, 1080)):
    src = core.std.BlankClip(width=W, height=H, format=vs.YUV420P8, length=16)
    for name, clip in (("Copy", core.vsgpucopy.Copy(src)),
                       ("ToRGB", core.vsgpucopy.ToRGB(src, matrix=1))):
        clip.get_frame(0)  # 预热：初始化 CUDA、加载 cubin
        t0 = time.perf_counter()
        for n in range(16):
            clip.get_frame(n)
        dt = (time.perf_counter() - t0) * 1000.0 / 16
        print("%4dx%-5d %-6s %6.2f ms/frame" % (W, H, name, dt))
