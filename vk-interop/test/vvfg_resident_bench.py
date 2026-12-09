"""vvfg 两条路径的 1080p 吞吐（每输出帧毫秒）。一个进程只测一条，引擎是进程级单例。

用法：
    python test\\vvfg_resident_bench.py cpu
    python test\\vvfg_resident_bench.py gpu
"""
import sys
import time
import vapoursynth as vs

PLUGIN = "E:/code/dlssg-vfi/vs-dlssg/bin/vvfg.dll"
W, H = 1920, 1080
FRAMES = 16  # 源帧数；输出 32 帧

core = vs.core
core.std.LoadPlugin(path=PLUGIN)

# 每帧一个新亮度，保证每一对都真的插帧（不是重复帧）。
clips = [core.std.BlankClip(width=W, height=H, format=vs.YUV420P8, length=1,
                            color=[8 + (n * 7) % 200, 128, 128]) for n in range(FRAMES)]
src = core.std.Splice(clips)

mode = sys.argv[1] if len(sys.argv) > 1 else "gpu"
node = core.vvfg.FrameGen(core.std.GPUUpload(src) if mode == "gpu" else src, multi=2)
# 下游必须有读者，否则核心把 GPU 帧留在设备上也没人取；GPU 侧用下载代表 real consumer。
out = core.std.GPUDownload(node)

out.get_frame(1)  # 预热会话与核
t0 = time.perf_counter()
for n in range(1, node.num_frames, 2):
    out.get_frame(n)
dt = (time.perf_counter() - t0) * 1000.0
pairs = (node.num_frames - 1) // 2 + 1
print("%s 1080p: %d interpolated frames, %.2f ms each" % (mode.upper(), pairs, dt / pairs))
