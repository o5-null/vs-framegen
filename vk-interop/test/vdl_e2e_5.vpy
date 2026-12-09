import vapoursynth as vs
core = vs.core
info = "core=%r\nstd_gpu=%r\n" % (core.core_version, [a for a in dir(core.std) if "GPU" in a.upper()])
open(r"E:/code/dlssg-vfi/work/vk-interop/results/fork-core.txt","w").write(info)
video_in.set_output()
