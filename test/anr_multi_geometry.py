r"""ANR multi-frame slot timing probe (path D: pixel-unit motion + real optical flow).

Generates a synthetic clip of a bright vertical bar moving STEP px per frame with an
exact per-pixel motion field (R16G16_FLOAT in-frame-pixels, pointing current->previous),
feeds it through vanr.FrameGen at each multiplier 2..6, and recovers the interpolation
parameter t for every generated slot by the bar's luminance centroid.

For pair (k, k+1) slot s the expected position is k*STEP + STEP*(s/MULTI), so
    t = (centroid - (k*STEP + barWidth/2)) / STEP
and a correct runtime yields t ~= s/MULTI for all slots.

Usage:
    python test\anr_multi_geometry.py
    python test\anr_multi_geometry.py --multi 4 --no-mv   # zero-motion control
Env:
    ANR_STEP      bar shift per frame, default 8 px
    ANR_FRAMES    source frames, default 41
    ANR_WIDTH     frame width, default 960
    ANR_HEIGHT    frame height, default 540
Writes: 测试数据\results\anr_multi_geometry.json
"""

import argparse
import json
import os
import sys

import numpy as np
import vapoursynth as vs
from PIL import Image

ROOT = r"E:\code\dlssg-vfi"
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

p = argparse.ArgumentParser()
p.add_argument("--multi", type=int, default=0, help="only test this multiplier (default: all 2..6)")
p.add_argument("--no-mv", action="store_true", help="omit the motion clip (zero-motion control)")
p.add_argument("--step", type=int, default=int(os.environ.get("ANR_STEP", "8")))
p.add_argument("--motion", type=float, default=None,
               help="override the per-frame motion value (default: -step)")
p.add_argument("--frames", type=int, default=int(os.environ.get("ANR_FRAMES", "41")))
p.add_argument("--width", type=int, default=int(os.environ.get("ANR_WIDTH", "960")))
p.add_argument("--height", type=int, default=int(os.environ.get("ANR_HEIGHT", "540")))
p.add_argument("--plugin", default="vanr", help="FrameGen plugin name (vanr or vanrvk)")
a = p.parse_args()

BAR_W = 40
STEP = a.step
FRAMES = a.frames
W = a.width
H = a.height

core = vs.core
core.std.LoadPlugin(path=os.path.join(ROOT, "vs-dlssg", "bin", a.plugin + ".dll"))

# A hard-edged bar shifting STEP px to the right on every frame. std.Expr has no frame-number or
# coordinate variable (its `x` is the pixel value of the input clip), so the bar sequence is drawn
# as PNGs and loaded with imwri, then converted to RGBS for the plugin.
frames_dir = os.path.join(ROOT, "测试数据", "results", "anr_geom_frames")
os.makedirs(frames_dir, exist_ok=True)
# Gaussian bar (sigma = BAR_W/5): a hard edge warped by the runtime rings and skews the centroid;
# the original 2x probe in docs/anr-fg-integration-2026-11-29.md also used a Gaussian bar.
sigma = BAR_W / 5.0
xs = np.arange(W, dtype=np.float32)
for n in range(FRAMES):
    center = n * STEP + BAR_W / 2.0
    profile = np.exp(-0.5 * ((xs - center) / sigma) ** 2)
    arr = np.repeat(profile[np.newaxis, :, np.newaxis], H, axis=0)
    arr = np.repeat(arr, 3, axis=2)
    Image.fromarray((arr * 255.0).astype(np.uint8)).save(
        os.path.join(frames_dir, "bar_%05d.png" % n))
src = core.imwri.Read(os.path.join(frames_dir, "bar_%05d.png"))
src = core.resize.Point(src, format=vs.RGBS)
src = core.std.AssumeFPS(src, fpsnum=30, fpsden=1)

# Exact motion field: plane 0 = horizontal displacement in frame pixels (current->previous).
# The bar moves +STEP px per frame, so a frame pointing back at its predecessor carries -STEP.
# R16G16_FLOAT texture is filled by fgUploadMotion from this RGBS float32 clip.
mv = core.std.BlankClip(width=W, height=H, format=vs.RGBS, length=FRAMES,
                        fpsnum=30, fpsden=1)
motion_val = a.motion if a.motion is not None else float(-STEP)
mv = core.std.Expr(mv, expr=[str(motion_val), "0.0", "0.0"])


def centroid(frame):
    """Bar centre x from the red plane; the bar is 1.0 and the background 0.0."""
    row = np.asarray(frame[0], dtype=np.float32)[H // 2]
    idx = np.flatnonzero(row > 0.5)
    if idx.size == 0:
        return None
    return float(idx.mean())


def run(multi):
    # scene_threshold=0 / duplicate_threshold=0: the moving bar is not a cut or a duplicate.
    kwargs = dict(multi=multi, scene_threshold=0.0, duplicate_threshold=0.0)
    if not a.no_mv:
        kwargs["mv"] = mv
    out = getattr(core, a.plugin).FrameGen(src, **kwargs)
    nout = out.num_frames
    report = {"multi": multi, "mv": not a.no_mv, "frames": FRAMES, "output_frames": nout,
              "step": STEP, "slots": {}}
    ts_by_slot = {s: [] for s in range(1, multi)}
    # ANR keeps a rolling history of fed pairs across output frames, so every output frame must be
    # requested in order (including the slot-0 source frames); requesting only generated slots
    # skips frames and desynchronises the provider's history.
    for n in range(nout):
        k = n // multi
        s = n % multi
        f = out.get_frame(n)
        # ANR suppresses the first two fed pairs (primed = pushedFrames > 2) and the tail holds,
        # so only the steady middle pairs carry a trustworthy slot timing.
        if s != 0 and 2 <= k < FRAMES - 2:
            c = centroid(f)
            if c is not None:
                t = (c - (k * STEP + BAR_W / 2.0)) / float(STEP)
                ts_by_slot[s].append(t)
    for s in range(1, multi):
        ts = ts_by_slot[s]
        if ts:
            report["slots"][str(s)] = {
                "t_mean": round(float(np.mean(ts)), 4),
                "t_std": round(float(np.std(ts)), 4),
                "t_min": round(float(np.min(ts)), 4),
                "t_max": round(float(np.max(ts)), 4),
                "expected": round(s / float(multi), 4),
                "n": len(ts),
            }
    return report


multis = [a.multi] if a.multi else list(range(2, 7))
reports = []
for m in multis:
    print("probing multi=%d%s ..." % (m, " (no mv)" if a.no_mv else ""))
    r = run(m)
    reports.append(r)
    for s, v in r["slots"].items():
        print("  slot %s: t=%.4f +/- %.4f (expected %.4f, n=%d)" %
              (s, v["t_mean"], v["t_std"], v["expected"], v["n"]))

outdir = os.path.join(ROOT, "测试数据", "results")
os.makedirs(outdir, exist_ok=True)
outpath = os.path.join(outdir, "anr_multi_geometry.json")
with open(outpath, "w", encoding="utf-8") as fh:
    json.dump({"step": STEP, "bar_width": BAR_W, "size": [W, H], "reports": reports},
              fh, indent=2, ensure_ascii=False)
print("wrote", outpath)
