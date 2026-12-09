import vapoursynth as vs

core = vs.core
core.std.LoadPlugin(path="E:/code/dlssg-vfi/vs-dlssg/bin/vsgpucopy.dll")
W, H = 640, 360
steps = [(16, 128, 128), (40, 120, 150), (80, 150, 100), (120, 100, 180),
         (160, 90, 90), (200, 110, 140), (235, 130, 128)]
blocks = [core.std.BlankClip(width=8, height=H, format=vs.YUV420P8, color=[y, u, v]) for y, u, v in steps]
clip = core.resize.Point(core.std.StackHorizontal(blocks), width=W, height=H)
rgb = core.vsgpucopy.ToRGB(clip, matrix=1)
rgbd = core.std.GPUDownload(rgb)
rt = core.vsgpucopy.FromRGB(rgb, subsampling=1, depth=8, matrix=1)
rtd = core.std.GPUDownload(rt)
f_in, f_rgb, f_rt = clip.get_frame(0), rgbd.get_frame(0), rtd.get_frame(0)

for x in (4, 100, 200, 300, 400, 500, 620):
    y, u, v = f_in[0][0, x], f_in[1][0, x >> 1], f_in[2][0, x >> 1]
    yn = (y - 16) / 219.0
    cb = (u - 128) / 224.0
    cr = (v - 128) / 224.0
    exp = [max(0.0, min(1.0, val)) for val in
           (yn + 1.5748 * cr, yn - 0.1873 * cb - 0.4681 * cr, yn + 1.8556 * cb)]
    got = [f_rgb[p][0, x] for p in range(3)]   # G,B,R
    print("x=%d in=%s exp(G,B,R)=%s got=%s rt=%s" %
          (x, (y, u, v), ["%.3f" % e for e in exp], ["%.3f" % g for g in got],
           (f_rt[0][0, x], f_rt[1][0, x >> 1], f_rt[2][0, x >> 1])))
