import os
import sys

import vapoursynth as vs

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import _vfg_load as vfg  # noqa: E402

core = vs.core
vfg.engine()
up = getattr(core.std, "GPU" + "Upload", None) or getattr(core.std, "GPU" + "UpLoad")
g = up(video_in)
out = core.vdlssg.FrameGen(g, multi=2, resident=2, gpu=0, log=1,
                           proxy_dir=vfg.proxy_dir())
out.set_output()
print("[e2e] stage3 ok", g.width, g.height)
