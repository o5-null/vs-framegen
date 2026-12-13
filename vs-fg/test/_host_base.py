"""Baseline: nothing but VapourSynth frames, no plugin. If this process can fail to exit cleanly,
the fault is in the host, not in vdlssg."""
import sys

import numpy as np
import vapoursynth as vs

core = vs.core
fmt = core.query_video_format(vs.RGB, vs.FLOAT, 32, 0, 0)
base = core.std.BlankClip(width=64, height=36, format=fmt, length=8)
for i in range(base.num_frames):
    f = base.get_frame(i)
    v = np.asarray(f[0])
print("host-only done", flush=True)
sys.exit(0)
