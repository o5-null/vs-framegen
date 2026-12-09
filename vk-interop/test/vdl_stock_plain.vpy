# Control for the stock-engine probe: same clip path and mpv chain as vdlssg_gpu_e2e.vpy, but no
# FrameGen call. If this plays in the interop build, script evaluation and VSScript init are fine and
# anything that still fails with FrameGen belongs to NGX.
import vapoursynth as vs

core = vs.core
video_in.set_output()
