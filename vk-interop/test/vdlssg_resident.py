"""vdlssg GPU 驻留路径的验收。

一个进程只能有一种 back buffer（CPU 路径 RGBA16F / 驻留路径 R10G10B10A2），所以两条路径
不能同时出现在同一个脚本里：本脚本默认只跑驻留路径，并与 CPU 路径的基线逐帧比对。

用法（R82 版的 python）：
    C:\\msys64\\clang64\\bin\\python.exe test\\vdlssg_resident.py          # 驻留路径
    C:\\msys64\\clang64\\bin\\python.exe test\\vdlssg_resident.py cpu       # 重新生成基线
"""
import sys

import vapoursynth as vs

PLUGIN = "E:/code/dlssg-vfi/vs-dlssg/bin/vdlssg.dll"
W, H = 640, 360
LUMA = [20, 60, 100, 140, 180, 220, 200, 160]
# 2026-12-09, R82: the CPU path's luma at (0,0) for this clip, 16 frames (8 pairs x 2).
CPU_BASELINE = [20, 27, 60, 73, 100, 118, 140, 158, 180, 199, 220, 211, 200, 181, 160, 160]

core = vs.core
core.std.LoadPlugin(path=PLUGIN)


def luma_sample(frame):
    return frame[0][0, W // 2]


def measure(node, count):
    out = core.std.GPUDownload(node) if hasattr(core.std, "GPUDownload") else node
    return [int(luma_sample(out.get_frame(n))) for n in range(count)]


clips = [core.std.BlankClip(width=W, height=H, format=vs.YUV420P8, length=1,
                            color=[v, 128, 128]) for v in LUMA]
src = core.std.Splice(clips)

if len(sys.argv) > 1 and sys.argv[1] == "cpu":
    out = core.vdlssg.FrameGen(src, multi=2, gpu=0)
    print("frames:", out.num_frames, "luma:", measure(out, out.num_frames))
    sys.exit(0)

fails = []

print("1) resident=2 拒绝 host 剪辑")
try:
    bad = core.vdlssg.FrameGen(src, multi=2, gpu=0, resident=2)
    bad.get_frame(0)
    fails.append("resident=2 accepted a host clip")
except Exception as exc:  # noqa: BLE001
    text = str(exc)
    print("   rejected:", text.splitlines()[-1][:140])
    if "needs a GPU resident clip" not in text:
        fails.append("resident=2 text: %s" % text.splitlines()[-1][:200])

print("2) GPU 驻留路径")
gpu_src = core.std.GPUUpload(src)
gpu = core.vdlssg.FrameGen(gpu_src, multi=2, gpu=0)
gpu_vals = measure(gpu, gpu.num_frames)
print("   frames:", gpu.num_frames, "luma:", gpu_vals)

if gpu.num_frames != len(CPU_BASELINE):
    fails.append("frame count %d, baseline %d" % (gpu.num_frames, len(CPU_BASELINE)))
else:
    diffs = [abs(a - b) for a, b in zip(gpu_vals, CPU_BASELINE)]
    print("   max |cpu-gpu| luma:", max(diffs))
    # 同一条链路、同一张引擎纹理，差别只来自 10-bit 打包与读回的舍入。
    if max(diffs) > 3:
        fails.append("pixel mismatch: max diff %d" % max(diffs))
    interpolated = [v for i, v in enumerate(gpu_vals) if i % 2 == 1]
    real = [v for v in interpolated if v not in set(LUMA[1:])]
    print("   interpolated odd frames:", interpolated)
    if not real:
        fails.append("no frame was actually interpolated")

print("3) resident=1 拒绝 GPU 剪辑")
try:
    bad = core.vdlssg.FrameGen(gpu_src, multi=2, gpu=0, resident=1)
    bad.get_frame(0)
    fails.append("resident=1 accepted a GPU-resident clip")
except Exception as exc:  # noqa: BLE001
    text = str(exc)
    print("   rejected:", text.splitlines()[-1][:140])
    if "CPU path" not in text:
        fails.append("resident=1 text: %s" % text.splitlines()[-1][:200])




print("4) 驻留路径耗时（16 帧，含首次建 stage）")
import time as _t
t0 = _t.perf_counter()
timed = core.vdlssg.FrameGen(gpu_src, multi=2, gpu=0, log=1)
_ = measure(timed, timed.num_frames)
dt = (_t.perf_counter() - t0) * 1000.0
print("   %.2f ms/frame (%.1f ms total)" % (dt / timed.num_frames, dt))


mv = core.std.BlankClip(width=W, height=H, format=vs.RGBS, color=[0.0, 0.0, 0.0],
                        length=src.num_frames, fpsnum=src.fps_num, fpsden=src.fps_den)
print("5) host 运动场被拒绝（驻留路径要求 mv 也在 GPU 上）")
try:
    bad = core.vdlssg.FrameGen(gpu_src, multi=2, gpu=0, mv=mv)
    _ = measure(bad, 2)
    fails.append("a host motion clip was accepted by the resident path")
except Exception as exc:  # noqa: BLE001 - 这里就是要看错误文本
    text = str(exc)
    print("   rejected:", text.splitlines()[-1][:140])
    if "needs the motion clip on the GPU" not in text:
        fails.append("motion rejection text: %s" % text.splitlines()[-1][:200])

if fails:
    print("FAIL")
    for f in fails:
        print(" -", f)
    sys.exit(1)
# 进程退出前先释放节点：vdlssg 的会话在 clear_cache 之后销毁时正常，若留到解释器退出
# 才释放，freeFilter 里销毁 D3D12 设备会踩到已卸载的运行时（access violation，退出码 -1073741819）。
del gpu, timed
core.clear_cache()
print("PASS")
