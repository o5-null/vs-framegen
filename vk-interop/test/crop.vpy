import vapoursynth as vs

core = vs.core
clip = video_in
clip = core.std.Crop(clip, right=256)
clip.set_output()
