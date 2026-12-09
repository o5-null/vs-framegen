import os
import sys

import vapoursynth as vs

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import _vfg_load as vfg  # noqa: E402

core = vs.core
vfg.engine()
src = core.std.BlankClip(width=320, height=240, format=vs.YUV420P8, length=16, fpsnum=25, fpsden=1, color=[128,128,128])
src = core.std.Lut(src, planes=[0], function=lambda x: (x + 40) % 256)
out = core.vdlssg.FrameGen(src, multi=2, gpu=0, log=1, proxy_dir=vfg.proxy_dir())
out.set_output()
print("[e2e] blank ok")
