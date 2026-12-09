import vapoursynth as vs
core = vs.core
# R82 的 python 绑定没有 set_output/get_output_node，GPU 驻留只能走 vspipe/VSScript；
# 这里只验证真实插件（按 R65 头文件编译的 vdlssg.dll）在 R82 能否加载。
try:
    core.std.LoadPlugin("E:/code/dlssg-vfi/vs-dlssg/bin/vdlssg.dll")
    print("vdlssg loaded OK")
    print("namespace:", dir(core.vdlssg)[:10])
    c = core.std.BlankClip(width=640, height=360, length=4, format=vs.YUV420P8)
    try:
        out = core.vdlssg.FrameGen(c, multi=2, gpu=0, log=1)
        print("FrameGen node ok:", out)
    except Exception as e:
        print("FrameGen call failed:", type(e).__name__, e)
except Exception as e:
    print("vdlssg load failed:", type(e).__name__, e)
