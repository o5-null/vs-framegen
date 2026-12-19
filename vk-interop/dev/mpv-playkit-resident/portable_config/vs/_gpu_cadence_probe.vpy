# probe: GPUUpload -> GPU_SCENE -> GPU_CADENCE -> GPUDownload (no engine)
import vapoursynth as vs
core = vs.core
clip = core.std.GPUUpload(video_in)
clip = core.k7f.GPU_SCENE(clip, scene_threshold=0.12, script_file=__file__)
clip = core.k7f.GPU_CADENCE(clip, cadence_threshold=0.005, script_file=__file__)
clip = core.std.GPUDownload(clip)
clip.set_output()
