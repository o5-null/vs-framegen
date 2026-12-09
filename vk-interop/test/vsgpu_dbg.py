import vapoursynth as vs

core = vs.core
core.std.LoadPlugin(path="E:/code/dlssg-vfi/vs-dlssg/bin/vsgpucopy.dll")
W, H = 64, 32
steps = [(16, 128, 128), (235, 130, 128)]
blocks = [core.std.BlankClip(width=W, height=H, format=vs.YUV420P8, color=[y, u, v]) for y, u, v in steps]
clip = core.std.StackHorizontal(blocks)
rgb = core.vsgpucopy.ToRGB(clip, matrix=1)
rgbd = core.std.GPUDownload(rgb)
f_in = clip.get_frame(0)
f_rgb = rgbd.get_frame(0)
for p in range(3):
    print("in plane", p, f_in[p].shape, f_in[p].itemsize, f_in[p].format)
print("rgb planes:", [(f_rgb[p].shape, f_rgb[p].itemsize, f_rgb[p].format) for p in range(3)])

for x in (0, 40, 70):
    print(x, "in", [f_in[p][0, x] for p in range(3)], "rgb G/B/R", [f_rgb[p][0, x] for p in range(3)])
