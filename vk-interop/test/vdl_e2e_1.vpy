import vapoursynth as vs
core = vs.core
video_in.set_output()
print("[e2e] stage1 ok", video_in.width, video_in.height, video_in.format.name)
