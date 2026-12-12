"""Plugin-level SR smoke test: FrameGen(sr=...) round trip through the built DLL.

Builds an RGBS float32 clip where every pixel differs from its neighbours, asks the plugin to upscale
it to a larger target, and checks that the node reports that size, that every output frame is finite
and that none of them is a single flat value. That is all this covers: it proves the SR session
creates, evaluates and reads back -- not that the picture looks right.

The source is not flat on purpose. An upscale of a flat picture is flat too, and DLSS-G suppresses
interpolation on a pair it considers static, so a flat source would hide either failure as a pass.

The pattern is generated on the host with numpy: std.Expr's dialect differs between VapourSynth
builds, so nothing here depends on it.

Needs the DLSS SR snippet in the engine pack, next to the frame generation runtime:
`<bin>/dlss45/dlssg_sm86/runtime/nvngx_dlss.dll`. Without it NGX reports SuperSampling.Available=0
and the node raises.

Usage: python sr_smoke.py [W H OUT_W OUT_H ORDER]
"""
import os
import sys

import numpy as np
import vapoursynth as vs

here = os.path.dirname(os.path.abspath(__file__))
plugin_dir = os.path.join(here, "..", "bin")

core = vs.core
core.std.LoadPlugin(os.path.join(plugin_dir, "vdlssg.dll"))

W, H, OW, OH, ORDER = (640, 360, 1280, 720, 0)
if len(sys.argv) > 5:
    W, H, OW, OH, ORDER = (int(a) for a in sys.argv[1:6])

# RGBS float32 is what the engine path already accepts.
fmt = core.query_video_format(vs.RGB, vs.FLOAT, 32, 0, 0)
FRAMES = 8


def put_source(n, f, _cache=None):
    """Frame n of the test picture: a sawtooth with a fine checkerboard, shifted a few pixels per frame."""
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

# The motion clip: when mv is on, the plugin hands real vectors to both the SR session and the frame
# generator. Frames shift 5 px per frame horizontally and 0 vertically, so the field is a constant
# (5, 0) -- enough to prove the upload path and the resample into the engine-sized texture run
# without faulting, not enough to judge quality.
#
# The session is process-wide and bound to one size and pixel layout, so this has to be the only
# node in the process: SR_SMOKE_MV=1 builds the mv variant instead of the plain one, and running
# both would raise "only one frame size, pixel layout and engine per process is supported".
MV = os.environ.get("SR_SMOKE_MV") == "1"
extra = {}
if MV:
    mvfmt = core.query_video_format(vs.RGB, vs.FLOAT, 32, 0, 0)
    mvbase = core.std.BlankClip(width=W, height=H, format=mvfmt, length=FRAMES)

    def put_motion(n, f, _cache=None):
        out_f = f.copy()
        for p in range(3):
            np.asarray(out_f[p])[...] = 0.0
        np.asarray(out_f[0])[...] = 5.0
        return out_f

    extra["mv"] = core.std.ModifyFrame(mvbase, mvbase, put_motion)

out = core.vdlssg.FrameGen(
    clip,
    multi=2,
    sr=f"{OW}x{OH}",
    sr_order=ORDER,
    camera=0,
    log=1,
    proxy_dir=os.path.join(plugin_dir, "dlss45"),
    **extra,
)

assert (out.width, out.height) == (OW, OH), (out.width, out.height)

flat = []
for i in range(out.num_frames):
    frame = out.get_frame(i)
    assert all(np.isfinite(np.asarray(frame[p])).all() for p in range(frame.format.num_planes)), i
    if max(float(np.ptp(np.asarray(frame[p]))) for p in range(frame.format.num_planes)) == 0.0:
        flat.append(i)

tag = "mv " if MV else ""
print(f"{tag}format {out.format.name} size {out.width}x{out.height} frames {out.num_frames}")
print(f"{tag}degenerate {flat}")

# The DLSS-G backend faults in its unload path on this driver (sm86_backend.dll, during process
# detach), before and after super resolution landed, so a clean exit code proves nothing here.
# Leave through the C runtime while the objects are still alive instead.
if flat:
    sys.stderr.flush()
    sys.stdout.flush()
    os._exit(1)
sys.stdout.flush()
os._exit(0)
