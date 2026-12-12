"""Control run for the supersampling repro: the SR session without DLSS-G in the process.

Loads sront.dll (profile FG_PLUGIN_SRONT: vdlssg's SR session and nothing else), builds the same
sawtooth clip sr_smoke.py uses, and upscales it. If this node evaluates and sr_smoke.py does not,
the frame generation feature in the same process is what breaks the SR kernel chain; if it fails the
same way, the problem is in the SR session's own setup.

Usage: python sr_probe.py [W H OUT_W OUT_H]
"""
import os
import sys

import numpy as np
import vapoursynth as vs

here = os.path.dirname(os.path.abspath(__file__))
plugin_dir = os.path.join(here, "..", "bin")

core = vs.core
core.std.LoadPlugin(os.path.join(plugin_dir, "sront.dll"))

W, H, OW, OH = (320, 180, 640, 360)
if len(sys.argv) > 4:
    W, H, OW, OH = (int(a) for a in sys.argv[1:5])

fmt = core.query_video_format(vs.RGB, vs.FLOAT, 32, 0, 0)
FRAMES = 4


def put_source(n, f):
    out = f.copy()
    yy, xx = np.mgrid[0:H, 0:W]
    x = xx + n * 5
    saw = ((x + yy) % 16) / 16.0
    planes = [
        saw.astype(np.float32),
        (((x * 0.5 + yy) % 16) / 16.0).astype(np.float32),
        (((x // 5 + yy // 2) % 2) * 0.6).astype(np.float32),
    ]
    for p in range(3):
        np.asarray(out[p])[...] = planes[p]
    return out


base = core.std.BlankClip(width=W, height=H, format=fmt, length=FRAMES)
clip = core.std.ModifyFrame(base, base, put_source)

node = core.sront.FrameGen(
    clip,
    sr=f"{OW}x{OH}",
    sr_order=1,
    camera=0,
    log=1,
    proxy_dir=os.path.join(plugin_dir, "dlss45"),
)

assert (node.width, node.height) == (OW, OH), (node.width, node.height)

for i in range(node.num_frames):
    frame = node.get_frame(i)
    lo = min(float(np.nanmin(np.asarray(frame[p]))) for p in range(3))
    hi = max(float(np.nanmax(np.asarray(frame[p]))) for p in range(3))
    print(f"frame {i}: {node.width}x{node.height} range {lo:.3f}..{hi:.3f}")

# Same reason as sr_smoke.py: leave through the C runtime instead of unwinding NGX objects.
sys.stdout.flush()
os._exit(0)
