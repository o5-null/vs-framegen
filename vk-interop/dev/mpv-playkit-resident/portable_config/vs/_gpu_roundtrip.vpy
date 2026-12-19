# minimal GPU roundtrip: upload -> blur -> download (no engine, no host import)
import vapoursynth as vs
core = vs.core
clip = core.std.GPUUpload(video_in)
clip = core.std.BoxBlur(clip, hradius=8, hpasses=2)
clip = core.std.GPUDownload(clip)
clip.set_output()
