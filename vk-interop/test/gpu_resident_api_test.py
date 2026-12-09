import time
import vapoursynth as vs

core = vs.core
print("version", core.version)

names = [n for n in dir(core) if any(k in n.lower() for k in ("gpu", "resident", "vulkan", "frame_resid", "export"))]
print("core gpu-ish attrs:", names)

# 构建 GPU 驻留图：条纹源 -> GPUUpload -> GPU BoxBlur
def build(upload=True):
    src = core.std.BlankClip(width=1920, height=816, length=30, format=vs.YUV420P8, color=[100, 128, 128])
    src = core.std.AddBorders(src, left=0, right=0, top=0, bottom=0)  # no-op 保持节点简单
    if upload:
        clip = core.std.GPUUpload(src)
        clip = core.std.BoxBlur(clip, hradius=8, hpasses=2, vradius=8, vpasses=2)
        return clip
    return core.std.BoxBlur(src, hradius=8, hpasses=2, vradius=8, vpasses=2)

# 1) GPU 驻留输出：get_output_node(index, sgfAllowGPUResident)
print("has get_output_node:", hasattr(core, "get_output_node"))
print("has get_output_node_ex:", hasattr(core, "get_output_node_ex"))
for const in ("sgfAllowGPUResident", "sgfAllowCache", "sgfAllowUncache"):
    print(const, getattr(vs, const, "MISSING"))

gpu = build(True)
core.set_output(0, gpu, [(vs, "gpu")])
t0 = time.perf_counter()
n = 0
node = core.get_output_node(0, getattr(vs, "sgfAllowGPUResident", 1))
for f in node.frames():
    n += 1
dt = time.perf_counter() - t0
print(f"gpu-resident frames={n} time={dt*1000:.1f}ms avg={dt/n*1000:.2f}ms/frame")

# 2) CPU 版本对比
cpu = build(False)
core.set_output(0, cpu, [(vs, "cpu")])
t0 = time.perf_counter()
n = 0
node = core.get_output_node(0, 0)
for f in node.frames():
    n += 1
dt = time.perf_counter() - t0
print(f"cpu frames={n} time={dt*1000:.1f}ms avg={dt/n*1000:.2f}ms/frame")

# 3) 尝试加载真实插件（R65 时代的 vdlssg.dll）看是否兼容
try:
    core.std.LoadPlugin("E:/code/dlssg-vfi/vs-dlssg/bin/vdlssg.dll")
    print("vdlssg loaded")
    print("vdlssg api:", core.vdlssg)
except Exception as e:
    print("vdlssg load failed:", type(e).__name__, e)
