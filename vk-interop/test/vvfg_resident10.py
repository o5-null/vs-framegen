"""10-bit 静态背景 + 移动方块：CPU 路径(resident=1) 与 GPU 驻留路径(resident=2) 的逐像素对比。

目的：排除 mpv 截图/显示帧身份不确定的干扰，直接在 VapourSynth 里比对两条插件路径
对同一组输入帧的输出。背景静态，因此插值帧的背景应当与源帧一致；
若两条路径背景差异巨大，说明差异来自插件侧引擎路径，而不是 vsxexport 传输。

注意：必须用打过 GPU 帧补丁的核心（work/vk-interop/prefix/bin 下的 libvapoursynth.dll），
即 clang64 的 python（无 numpy，本脚本只用标准库 array/memoryview）。

用法：
    C:\\msys64\\clang64\\bin\\python.exe test\\vvfg_resident10.py
"""
import array
import math

import vapoursynth as vs

PLUGIN = "E:/code/dlssg-vfi/vs-dlssg/bin/vvfg.dll"
W, H = 640, 360
N = 8            # 源帧数
BOX = 48
STEP = 8         # 方块每帧右移像素

core = vs.core
core.std.LoadPlugin(path=PLUGIN)


def make_bg():
    """静态背景：带结构的渐变 + 细纹理，避免全屏平坦导致引擎走捷径。"""
    y = array.array("H", bytes(W * H * 2))
    for j in range(H):
        yy = j / (H - 1)
        row = j * W
        for i in range(W):
            xx = i / (W - 1)
            v = 0.25 + 0.5 * (0.6 * yy + 0.4 * xx) + 0.03 * math.sin(xx * 40.0) * math.cos(yy * 25.0)
            y[row + i] = int(max(0.0, min(1.0, v)) * 1023)
    u = array.array("H", [512]) * (W // 2 * H // 2)
    v = array.array("H", [512]) * (W // 2 * H // 2)
    return y, u, v


BG_Y, BG_U, BG_V = make_bg()


def frame_planes(i):
    """第 i 帧的三平面（方块为暗绿：Y 低、U/V 偏 200）。"""
    y = array.array("H", BG_Y)
    x0 = i * STEP
    for j in range(120, 120 + BOX):
        row = j * W
        for i2 in range(x0, x0 + BOX):
            y[row + i2] = 300
    u = array.array("H", BG_U)
    v = array.array("H", BG_V)
    cw = W // 2
    for j in range(60, 60 + BOX // 2):
        row = j * cw
        for i2 in range(x0 // 2, (x0 + BOX) // 2):
            u[row + i2] = 200
            v[row + i2] = 200
    return y, u, v


def build_clip():
    blank = core.std.BlankClip(width=W, height=H, format=vs.YUV420P10, length=N)
    cache = [frame_planes(i) for i in range(N)]

    def mod(n, f):
        planes = cache[n]
        out = f.copy()
        for p in range(3):
            mv = out[p]
            h = out.height >> (1 if p else 0)
            w = out.width >> (1 if p else 0)
            b = mv.cast("B")                     # 一维字节视图，stride 含填充
            stride_b = len(b) // h
            for j in range(h):
                b[j * stride_b:j * stride_b + w * 2] = array.array(
                    "H", planes[p][j * w:(j + 1) * w]).tobytes()
        return out

    return core.std.ModifyFrame(blank, blank, mod)


def plane_rows(f, p):
    """把某个平面读成 list[list[int]]（每行 w 个样本）。"""
    h = f.height >> (1 if p else 0)
    w = f.width >> (1 if p else 0)
    a = array.array("H")
    a.frombytes(bytes(f[p].cast("B")))
    stride = len(a) // h
    return [list(a[j * stride:j * stride + w]) for j in range(h)]


def grab(node, count):
    out = core.std.GPUDownload(node) if hasattr(core.std, "GPUDownload") else node
    frames = []
    for n in range(count):
        f = out.get_frame(n)
        frames.append([plane_rows(f, p) for p in range(3)])
    return frames


def diff_planes(a, b, plane):
    worst = 0
    tot = 0
    cnt = 0
    for fa, fb in zip(a, b):
        for ra, rb in zip(fa[plane], fb[plane]):
            for x, y in zip(ra, rb):
                d = abs(x - y)
                if d > worst:
                    worst = d
                tot += d
                cnt += 1
    return worst, tot / max(cnt, 1)


def bg_stats(frames, n, ref):
    mx = 0
    tot = 0
    for j in range(100):
        for x in range(100):
            d = abs(frames[n][0][j][x] - ref[j][x])
            mx = max(mx, d)
            tot += d
    return mx, tot / 10000


src = build_clip()
print("src frames:", src.num_frames, "format:", src.format.name)

print("1) CPU 路径 resident=1")
cpu = core.vvfg.FrameGen(src, multi=2, log=1, resident=1)
cpu_frames = grab(cpu, cpu.num_frames)
print("   out frames:", cpu.num_frames, "format:", cpu.format.name)

print("2) GPU 驻留路径 resident=2")
gpu_src = core.std.GPUUpload(src)
gpu = core.vvfg.FrameGen(gpu_src, multi=2, log=1, resident=2)
gpu_frames = grab(gpu, gpu.num_frames)
print("   out frames:", gpu.num_frames, "format:", gpu.format.name)

print("3) 对比")
if len(cpu_frames) != len(gpu_frames):
    print("  FAIL frame count", len(cpu_frames), len(gpu_frames))
else:
    for p in range(3):
        mx, mn = diff_planes(cpu_frames, gpu_frames, p)
        print("  plane%d cpu vs gpu: max=%d mean=%.3f" % (p, mx, mn))


print("3b) plane0 逐帧细节（差异>4 的像素分布）")
for n in range(min(len(cpu_frames), len(gpu_frames))):
    a = cpu_frames[n][0]; b = gpu_frames[n][0]
    mx = 0; cnt4 = 0; tot = 0
    minx = W; maxx = -1; miny = H; maxy = -1
    for j in range(H):
        ra, rb = a[j], b[j]
        for x in range(W):
            d = abs(ra[x] - rb[x])
            tot += d
            if d > mx: mx = d
            if d > 4:
                cnt4 += 1
                if x < minx: minx = x
                if x > maxx: maxx = x
                if j < miny: miny = j
                if j > maxy: maxy = j
    bbox = (minx, maxx, miny, maxy) if cnt4 else None
    print("  f%02d max=%3d mean=%.3f n>4=%5d bbox=%s" % (n, mx, tot / (W * H), cnt4, bbox))

print("4) 静态背景检查（左上角 100x100）")
ref = [row[:100] for row in cpu_frames[0][0][:100]]
for n in range(2, min(len(cpu_frames), 10), 2):
    mx, mn = bg_stats(cpu_frames, n, ref)
    print("  cpu frame %d vs 0 bg: max=%d mean=%.3f" % (n, mx, mn))
for n in range(1, min(len(cpu_frames), 10), 2):
    mx, mn = bg_stats(cpu_frames, n, ref)
    print("  cpu frame %d (interp) vs 0 bg: max=%d mean=%.3f" % (n, mx, mn))
for n in range(1, min(len(gpu_frames), 10), 2):
    mx, mn = bg_stats(gpu_frames, n, ref)
    print("  gpu frame %d (interp) vs cpu0 bg: max=%d mean=%.3f" % (n, mx, mn))
