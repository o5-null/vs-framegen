# 导入帧 -> 让 VS 自己分配一帧（std.Expr 恒等），用来区分「原地写回导入内存」导致的黑帧
import vapoursynth as vs
core = vs.core

clip = video_in
clip = core.std.Expr(clip, ['x', 'x', 'x'])
clip.set_output()
