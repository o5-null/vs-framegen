r"""Raw per-output-frame centroid dump for ANR multi-frame probes.

Unlike anr_multi_geometry.py (which folds each frame into t via k=n//multi), this prints the
bare luminance-centroid sequence for a 3X run so the slot-to-real-frame alignment can be read
directly. Used to decide whether the t mismatch is a measurement/alignment error or a real
runtime issue. Reads the PNG bar sequence produced by anr_multi_geometry.py.

Usage:
    python test\anr_multi_dump.py [--multi 3] [--frames 12]
"""

import argparse
import os
import sys

import numpy as np
import vapoursynth as vs

ROOT = r"E:\code\dlssg-vfi"
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

p = argparse.ArgumentParser()
p.add_argument("--multi", type=int, default=3)
p.add_argument("--frames", type=int, default=12, help="number of output frames to dump")
p.add_argument("--width", type=int, default=960)
p.add_argument("--height", type=int, default=540)
p.add_argument("--step", type=int, default=8)
a = p.parse_args()

W, H, STEP = a.width, a.height, a.step
BAR_W = 40
core = vs.core
core.std.LoadPlugin(path=os.path.join(ROOT, "vs-dlssg", "bin", "vanr.dll"))

frames_dir = os.path.join(ROOT, "测试数据", "results", "anr_geom_frames")
src = core.imwri.Read(os.path.join(frames_dir, "bar_%05d.png"))
src = core.resize.Point(src, format=vs.RGBS)
src = core.std.AssumeFPS(src, fpsnum=30, fpsden=1)

mv = core.std.BlankClip(width=W, height=H, format=vs.RGBS, length=src.num_frames,
                        fpsnum=30, fpsden=1)
mv = core.std.Expr(mv, expr=[str(float(-STEP)), "0.0", "0.0"])

out = core.vanr.FrameGen(src, multi=a.multi, mv=mv,
                         scene_threshold=0.0, duplicate_threshold=0.0)
print("multi=%d output_frames=%d" % (a.multi, out.num_frames))
print(" n   k  s   centroid   raw_t  (c-20)/8")
for n in range(min(a.frames, out.num_frames)):
    k, s = divmod(n, a.multi)
    f = out.get_frame(n)
    row = np.asarray(f[0], dtype=np.float32)[H // 2]
    idx = np.flatnonzero(row > 0.5)
    c = float(idx.mean()) if idx.size else float("nan")
    raw_t = (c - BAR_W / 2.0) / float(STEP)
    print("%3d %3d %2d  %9.4f  %7.4f" % (n, k, s, c, raw_t))
