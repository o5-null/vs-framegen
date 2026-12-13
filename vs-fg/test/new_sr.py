"""Quick contract test for the new sr spelling: cap semantics, DLAA and sharpness.

Usage: python new_sr.py CAPW CAPH SHARP     (source is 640x360, IsRGBS asserted by the plugin)
On a crash the exit code is the one Windows gives it (0xC0000374 heap corruption), not a Python
traceback: these faults bypass VapourSynth. Set NOCLEAN=1 to skip deleting the SR session, which
is the step the DLAA case dies in (the process then exits through os._exit and the code is 0).
"""
import os
import sys

import vapoursynth as vs
import numpy as np

core = vs.core
here = os.path.dirname(os.path.abspath(__file__))
plugin_dir = os.path.normpath(os.path.join(here, "..", "bin"))
core.std.LoadPlugin(os.path.join(plugin_dir, "vdlssg.dll"))

W, H = 640, 360
FRAMES = 4
fmt = core.query_video_format(vs.RGB, vs.FLOAT, 32, 0, 0)

base = core.std.BlankClip(width=W, height=H, format=fmt, length=FRAMES)


def put_source(n, f):
    out_f = f.copy()
    y = (np.arange(H, dtype=np.float32) / H)[:, None]
    x = (np.arange(W, dtype=np.float32) / W)[None, :]
    v = (0.5 + 0.4 * np.sin(6.0 * x + 0.2 * n)) * (0.6 + 0.4 * y)
    for p in range(3):
        np.asarray(out_f[p])[...] = v
    return out_f


clip = core.std.ModifyFrame(base, base, put_source)

cap = sys.argv[1] if len(sys.argv) > 1 else ""
sharp = float(sys.argv[2]) if len(sys.argv) > 2 else 0.5

kw = dict(multi=2, sr=cap, log=1,
          proxy_dir=os.path.join(plugin_dir, "dlss45"))
if os.environ.get("SR_ORDER"):
    kw["sr_order"] = int(os.environ["SR_ORDER"])
if sharp:
    kw["sr_sharpness"] = sharp

out = core.vdlssg.FrameGen(clip, **kw)

flat = []
means = []
for i in range(out.num_frames):
    frame = out.get_frame(i)
    planes = [np.asarray(frame[p]) for p in range(frame.format.num_planes)]
    if max(float(np.ptp(p)) for p in planes) == 0.0:
        flat.append(i)
    means.append(float(planes[0].mean()))

if os.environ.get("NOOSE"):
    # Exit through the normal path, so teardown destructors run (os._exit skips them and used to
    # mask a crash on release). print() before it: the Release behaviour checked here is
    # keepSessionAcrossFilters, off by default.
    raise SystemExit(1 if flat else 0)

if os.environ.get("NOCLEAN"):
    print(f"sr={cap!r} sharp={sharp} -> {out.width}x{out.height} frames={out.num_frames} "
          f"degenerate={flat} mean={means[0]:.4f} (kept alive)")
    sys.stdout.flush()
    os._exit(1 if flat else 0)

print(f"sr={cap!r} sharp={sharp} -> {out.width}x{out.height} frames={out.num_frames} "
      f"degenerate={flat} mean={means[0]:.4f}")
sys.stdout.flush()
if os.environ.get("SLOWEXIT"):
    # Exit through the interpreter's teardown: VapourSynth frees the graph, the plugin destroys the
    # SR session, and NGX runs its own cleanup. os._exit skips that and reports success even when
    # the release corrupts the heap, which is how a 0xC0000374 used to look like a clean run.
    raise SystemExit(1 if flat else 0)
os._exit(1 if flat else 0)
