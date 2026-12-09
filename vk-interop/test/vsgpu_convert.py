"""验证 vsgpucopy.ToRGB / FromRGB 的 GPU 转换：对照 CPU 公式，并做往返误差统计。"""
import vapoursynth as vs

core = vs.core
core.std.LoadPlugin(path="E:/code/dlssg-vfi/vs-dlssg/bin/vsgpucopy.dll")

W, H = 640, 360
# 七块不同亮度/色度的竖条，再 Point 放大成阶梯，保证 Y/U/V 都覆盖到 limited 范围两端。
steps = [(16, 128, 128), (40, 120, 150), (80, 150, 100), (120, 100, 180),
         (160, 90, 90), (200, 110, 140), (235, 130, 128)]
blocks = [core.std.BlankClip(width=8, height=H, format=vs.YUV420P8, color=[y, u, v])
          for y, u, v in steps]
clip = core.resize.Point(core.std.StackHorizontal(blocks), width=W, height=H)

rgb = core.vsgpucopy.ToRGB(clip, matrix=1)
rgbd = core.std.GPUDownload(rgb)
rt = core.vsgpucopy.FromRGB(rgb, subsampling=1, depth=8, matrix=1)
rtd = core.std.GPUDownload(rt)

f_in, f_rgb, f_rt = clip.get_frame(0), rgbd.get_frame(0), rtd.get_frame(0)
print("out format:", f_rgb.format.name, f_rgb.format.color_family, f_rgb.format.bits_per_sample)
print("rt  format:", f_rt.format.name)


def clamp(x):
    return 0.0 if x < 0.0 else (1.0 if x > 1.0 else x)


def expected(y, u, v):
    yn = (y - 16) / 219.0
    cb = (u - 128) / 224.0
    cr = (v - 128) / 224.0
    return (clamp(yn + 1.5748 * cr), clamp(yn - 0.1873 * cb - 0.4681 * cr),
            clamp(yn + 1.8556 * cb))


# gbrp 平面顺序：0=G 1=B 2=R
plane_index = {"R": 2, "G": 0, "B": 1}
worst = 0.0
for x in range(4, W, 97):
    y, u, v = f_in[0][0, x], f_in[1][0, x >> 1], f_in[2][0, x >> 1]
    er, eg, eb = expected(y, u, v)
    got = {"R": f_rgb[2][0, x], "G": f_rgb[0][0, x], "B": f_rgb[1][0, x]}
    for name, want in (("R", er), ("G", eg), ("B", eb)):
        d = abs(clamp(got[name]) - want)
        worst = max(worst, d)
print("ToRGB max |err| vs CPU formula: %.5f" % worst)

for p in range(3):
    in_plane = f_in[p]
    out_plane = f_rt[p]
    pw = W if p == 0 else W >> 1
    mx = 0
    for x in range(0, pw, 7):
        mx = max(mx, abs(int(in_plane[0, x]) - int(out_plane[0, x])))
    print("roundtrip plane %d max |diff|: %d" % (p, mx))

ok = worst <= 0.01
print("RESULT:", "OK" if ok else "FAIL")
