import vapoursynth as vs

core = vs.core
core.std.LoadPlugin(r"E:\code\dlssg-vfi\work\vk-interop\vs-plugin\vsxexport.dll")

clip = core.std.BlankClip(width=640, height=360, format=vs.YUV420P8,
                          color=[100, 128, 128], length=6)
g = core.std.GPUUpload(clip)
# 常量帧经 GPU 模糊仍是常量，读回可以逐字节校验
b = core.std.BoxBlur(g, hradius=8, hpasses=2)
out = core.vsxexport.Export(b)
out.set_output()
