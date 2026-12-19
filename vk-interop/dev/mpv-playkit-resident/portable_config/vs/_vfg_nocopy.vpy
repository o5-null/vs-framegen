# VFG resident without vsgpucopy (no GPU_SCENE / GPU_CADENCE)
import vapoursynth as vs
import k7sfunc as k7f
core = vs.core
Resident = 1
clip = core.std.GPUUpload(video_in)
out = k7f.FRAMEGEN_VPY(clip, __file__, engine="vvfg", fps_in=container_fps,
    multi=2, resident=Resident, mode=1, scene=0.12, duplicate=0, cadence=0.005,
    stack=bool(Resident))
out = core.std.GPUDownload(out) if Resident == 1 else out
out.set_output()
