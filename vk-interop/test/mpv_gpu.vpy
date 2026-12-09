import vapoursynth as vs
core = vs.core

clip = core.std.BlankClip(width=320, height=240, format=vs.YUV420P8,
                          length=60, fpsnum=25, fpsden=1, color=[128, 128, 128])
clip = core.std.Lut(clip, planes=[0], function=lambda x: (x + 40) % 256)
# 仅这一句让输出帧驻留 GPU，交给 mpv 零拷贝
clip = core.std.GPUUpload(clip)
clip.set_output()
