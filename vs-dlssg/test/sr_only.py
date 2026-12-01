"""Pure super-resolution smoke test: FrameGen(multi=1, sr=...) with no interpolation.

multi=1 means "upscale, do not interpolate": every source frame becomes exactly one
output frame at the target size, and the DLSS-G engine/session is never opened (only
the SR session is). sr_order is rejected by the plugin in this mode.

Usage: python sr_only.py [W H OUT_W OUT_H]
"""
import os
import sys

import numpy as np
import vapoursynth as vs

here = os.path.dirname(os.path.abspath(__file__))
plugin_dir = os.path.join(here, "..", "bin")

core = vs.core
core.std.LoadPlugin(os.path.join(plugin_dir, "vdlssg.dll"))

W, H, OW, OH = (640, 360, 1280, 720)
if len(sys.argv) > 4:
    W, H, OW, OH = (int(a) for a in sys.argv[1:5])

fmt = core.query_video_format(vs.RGB, vs.FLOAT, 32, 0, 0)
FRAMES = 8


def put_source(n, f, _cache=None):
    out = f.copy()
    yy, xx = np.mgrid[0:H, 0:W]
    x = xx + n * 5
    saw = ((x + yy) % 16) / 16.0
    checker = ((x // 3 + yy // 3) % 2) * 0.5
    planes = [
        (saw * 0.8 + checker * 0.2).astype(np.float32),
        (((x * 0.5 + yy) % 16) / 16.0 * 0.9 + 0.05).astype(np.float32),
        (((x // 5 + yy // 2) % 2) * 0.6 + saw * 0.3).astype(np.float32),
    ]
    for p in range(3):
        np.asarray(out[p])[...] = planes[p]
    return out


base = core.std.BlankClip(width=W, height=H, format=fmt, length=FRAMES)
clip = core.std.ModifyFrame(base, base, put_source)

out = core.vdlssg.FrameGen(
    clip,
    multi=1,
    sr=f"{OW}x{OH}",
    camera=0,
    log=1,
    proxy_dir=os.path.join(plugin_dir, "dlss45"),
)

assert (out.width, out.height) == (OW, OH), (out.width, out.height)
assert out.num_frames == FRAMES, (out.num_frames, FRAMES)

flat = []
for i in range(out.num_frames):
    frame = out.get_frame(i)
    assert all(np.isfinite(np.asarray(frame[p])).all() for p in range(frame.format.num_planes)), i
    if max(float(np.ptp(np.asarray(frame[p]))) for p in range(frame.format.num_planes)) == 0.0:
        flat.append(i)

print(f"format {out.format.name} size {out.width}x{out.height} frames {out.num_frames}")
print(f"degenerate {flat}")

if flat:
    sys.stderr.flush()
    sys.stdout.flush()
    os._exit(1)
sys.stdout.flush()
os._exit(0)
