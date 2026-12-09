"""vvfg GPU 驻留路径的格式矩阵：10 bit、4:4:4、奇数宽度，逐个与 CPU 路径对比。

用法（R82 版的 python）：
    C:\\msys64\\clang64\\bin\\python.exe test\\vvfg_resident_formats.py
"""
import sys
import vapoursynth as vs

PLUGIN = "E:/code/dlssg-vfi/vs-dlssg/bin/vvfg.dll"
core = vs.core
core.std.LoadPlugin(path=PLUGIN)

CASES = [
    # (format, width, height, 每帧亮度, 色度中性值, 标签)
    (vs.YUV420P8, 640, 360, [20, 60, 100, 140], 128, "420 8bit"),
    (vs.YUV420P10, 640, 360, [80, 240, 400, 560], 512, "420 10bit"),
    (vs.YUV444P8, 322, 182, [20, 60, 100, 140], 128, "444 8bit odd size"),
    (vs.YUV422P10, 320, 180, [80, 240, 400, 560], 512, "422 10bit"),
]

fails = []


def build(fmt, w, h, lumas, mid):
    clips = [core.std.BlankClip(width=w, height=h, format=fmt, length=1, color=[l, mid, mid])
             for l in lumas]
    return core.std.Splice(clips)


def sample(frames, w, h):
    """逐帧取亮度、色度中点的原始样本值。"""
    out = []
    for f in frames:
        out.append((int(f[0][0, w // 2]), int(f[1][0, 0]), int(f[2][0, 0])))
    return out


# The engine is a process-wide singleton: one size and pixel layout per process, so a case is
# selected on the command line and the caller runs one process per case.
index = int(sys.argv[1]) if len(sys.argv) > 1 else 0
fmt, w, h, lumas, mid, label = CASES[index]
if True:
    src = build(fmt, w, h, lumas, mid)
    cpu = core.vvfg.FrameGen(src, multi=2)
    gpu = core.std.GPUDownload(core.vvfg.FrameGen(core.std.GPUUpload(src), multi=2))
    cpu_frames = [cpu.get_frame(n) for n in range(cpu.num_frames)]
    gpu_frames = [gpu.get_frame(n) for n in range(gpu.num_frames)]
    a, b = sample(cpu_frames, w, h), sample(gpu_frames, w, h)
    if len(a) != len(b):
        fails.append("%s: frame count %d vs %d" % (label, len(a), len(b)))
        print("FAIL", fails[-1])
        sys.exit(1)
    worst = 0
    for fa, fb in zip(a, b):
        worst = max(worst, max(abs(x - y) for x, y in zip(fa, fb)))
    print("%-18s frames %2d  max|cpu-gpu| %d  gpu luma %s" %
          (label, len(b), worst, [v[0] for v in b]))
    if worst > 2:
        fails.append("%s: sample mismatch %d" % (label, worst))

print()
if fails:
    print("FAIL")
    for f in fails:
        print(" -", f)
    sys.exit(1)
print("PASS")
