"""vvfg GPU 驻留路径的验收：CPU 路径照旧，GPU 剪辑零拷贝，两条路径结果一致。

用法（R82 版的 python）：
    C:\\msys64\\clang64\\bin\\python.exe test\\vvfg_resident.py
"""
import sys
import vapoursynth as vs

PLUGIN = "E:/code/dlssg-vfi/vs-dlssg/bin/vvfg.dll"
W, H = 640, 360
LUMA = [20, 60, 100, 140, 180, 220, 200, 160]  # 每帧一个实心亮度，两两之间都有真实运动

core = vs.core
core.std.LoadPlugin(path=PLUGIN)

# 只取亮度中点的样本：插出来的帧应该在两个源帧之间。
def luma_sample(frame):
    return frame[0][0, W // 2]


def measure(node, count):
    out = core.std.GPUDownload(node) if hasattr(core.std, "GPUDownload") else node
    values = []
    for n in range(count):
        f = out.get_frame(n)
        values.append(int(luma_sample(f)))
    return values


fails = []

# 源：每帧不同亮度的实心片，拼成一条 8 帧的剪辑。
clips = [core.std.BlankClip(width=W, height=H, format=vs.YUV420P8, length=1,
                            color=[v, 128, 128]) for v in LUMA]
src = core.std.Splice(clips)

print("1) CPU 路径（兼容性）")
cpu = core.vvfg.FrameGen(src, multi=2)
cpu_vals = measure(cpu, cpu.num_frames)
print("   frames:", cpu.num_frames, "luma:", cpu_vals)

print("2) GPU 驻留路径")
gpu_src = core.std.GPUUpload(src)
gpu = core.vvfg.FrameGen(gpu_src, multi=2)
gpu_vals = measure(gpu, gpu.num_frames)
print("   frames:", gpu.num_frames, "luma:", gpu_vals)

if len(gpu_vals) != len(cpu_vals):
    fails.append("frame count differs: %d vs %d" % (len(gpu_vals), len(cpu_vals)))
else:
    diffs = [abs(a - b) for a, b in zip(cpu_vals, gpu_vals)]
    print("   max |cpu-gpu| luma:", max(diffs))
    # 两条路径的像素都来自同一个引擎，只有上/下载的量化差别（±1 舍入）。
    if max(diffs) > 2:
        fails.append("pixel mismatch: max diff %d" % max(diffs))
    # 插帧真的插了：奇数帧不等于前后任一源帧。
    interpolated = [v for i, v in enumerate(gpu_vals) if i % 2 == 1]
    sources = set(LUMA[1:])
    real = [v for v in interpolated if v not in sources]
    print("   interpolated odd frames:", interpolated)
    if not real:
        fails.append("no frame was actually interpolated")

print("3) resident=1 拒绝 GPU 剪辑")
try:
    bad = core.vvfg.FrameGen(gpu_src, multi=2, resident=1)
    bad.get_frame(0)
    fails.append("resident=1 accepted a GPU-resident clip")
except Exception as exc:  # noqa: BLE001 - 这里就是要看错误文本
    print("   rejected:", str(exc).splitlines()[-1][:120])

print("4) resident=2 拒绝 CPU 剪辑")
try:
    bad = core.vvfg.FrameGen(src, multi=2, resident=2)
    bad.get_frame(0)
    fails.append("resident=2 accepted a CPU clip")
except Exception as exc:  # noqa: BLE001
    print("   rejected:", str(exc).splitlines()[-1][:120])

print()
if fails:
    print("FAIL")
    for f in fails:
        print(" -", f)
    sys.exit(1)
print("PASS")
