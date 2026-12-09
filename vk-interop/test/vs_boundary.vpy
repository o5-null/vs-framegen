# VS 边界测试脚本：只做一次 std 滤镜，便于观察 mpv 在进出 VS 时是否发生 HW 下载/上传
import vapoursynth as vs
core = vs.core
clip = video_in                      # mpv 注入的输入 clip
clip = core.std.FlipVertical(clip)   # 纯 CPU 滤镜，保证 VS 真实执行
clip.set_output()
