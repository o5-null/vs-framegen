import os
import sys

import vapoursynth as vs

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import _vfg_load as vfg  # noqa: E402

core = vs.core
# GPU 帧直接交给 VO 需要 vsxexport 把平面导出去（否则 vf 只能回读，interop 宿主会崩）
vfg.load("vsxexport")
up = getattr(core.std, "GPU" + "Upload", None) or getattr(core.std, "GPU" + "UpLoad")
g = up(video_in)
g.set_output()
print("[e2e] stage2 ok", g.width, g.height)
