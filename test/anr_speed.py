r"""ANR frame-generation throughput probe (ms/pair + equivalent output fps).

Measures wall-clock throughput of vanr.FrameGen end-to-end, including the readback
of generated frames to host memory -- the same "host I/O included" boundary used
by the SMV backends in bench/src/run_throughput.py, so the numbers are directly
comparable with bench/results/report.md's eight-engine table.

Method (mirrors bench/src/run_throughput.py's "min of N passes" convention):
  * source frames: 测试数据/1080p (40 consecutive frames), Point/Bilinear-scaled to
    each requested resolution and converted to RGBS float;
  * one motion clip (constant horizontal flow) is supplied so ANR takes its real
    batch/evaluate path (not the zero-motion fallback);
  * each pass builds a FRESH FrameGen clip (a fresh ANR session) and requests every
    output frame in order -- ANR keeps rolling history, so frames cannot be skipped;
  * the first pass is discarded as warm-up (model load + JIT), the minimum of the
    remaining passes is reported, matching the benchmark's convention.

Timing unit: ms/pair = time to advance one real-frame pair (for multi=M that pair
emits M output frames). Equivalent output fps = 1000*M / ms_per_pair. For M=2 this
is exactly the bench's 2000/ms_per_pair, so the tables line up.

Usage:
    python test\anr_speed.py
    python test\anr_speed.py --res 1080p --multi 2 3 4 6 --passes 5
    python test\anr_speed.py --no-mv                  # zero-motion control
Writes: 测试数据\results\anr_speed.json
"""

import argparse
import json
import os
import sys
import time

import numpy as np
import vapoursynth as vs
from PIL import Image

ROOT = r"E:\code\dlssg-vfi"
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, "bench", "src"))
from common import RESOLUTIONS  # noqa: E402

SRC_PNG = os.path.join(ROOT, "测试数据", "1080p")  # common.VFI_ROOT differs from this repo

p = argparse.ArgumentParser()
p.add_argument("--res", nargs="+", default=["720p", "1080p", "1440p", "4k"],
               help="resolution labels from common.RESOLUTIONS")
p.add_argument("--multi", nargs="+", type=int, default=[2, 3, 4, 6])
p.add_argument("--passes", type=int, default=5, help="timed passes after warm-up")
p.add_argument("--frames", type=int, default=40)
p.add_argument("--no-mv", action="store_true", help="omit motion clip (zero-motion control)")
p.add_argument("--out", default=None,
               help="override output json path (used by the per-combination driver)")
p.add_argument("--plugin", default="vanr", help="VapourSynth plugin namespace (vanr or vanrvk)")
p.add_argument("--dll", default=None, help="override DLL filename under vs-dlssg/bin")
a = p.parse_args()

RES_MAP = {name: (w, h) for w, h, name in RESOLUTIONS}
core = vs.core
core.std.LoadPlugin(path=os.path.join(ROOT, "vs-dlssg", "bin", a.dll or (a.plugin + ".dll")))


def stage_source(w, h, frames):
    """Copy the real 1080p source PNGs into a prefixed sequence (imwri needs a
    literal prefix before %0Nd) at the target resolution. Returns the pattern."""
    src_dir = os.path.join(ROOT, "测试数据", "results", "anr_speed_frames")
    os.makedirs(src_dir, exist_ok=True)
    # Clear any sequence left by an earlier, longer run; imwri reads every file matching the
    # pattern, so a stale tail would make the source longer than the motion clip.
    for old in os.listdir(src_dir):
        if old.startswith("src_") and old.lower().endswith(".png"):
            os.remove(os.path.join(src_dir, old))
    names = sorted(n for n in os.listdir(SRC_PNG) if n.lower().endswith(".png"))
    names = names[:frames]
    for i, n in enumerate(names):
        img = Image.open(os.path.join(SRC_PNG, n)).convert("RGB")
        if img.size != (w, h):
            img = img.resize((w, h), Image.BILINEAR)
        img.save(os.path.join(src_dir, "src_%05d.png" % i))
    return os.path.join(src_dir, "src_%05d.png")


def build_clips(w, h, frames):
    """Source + motion clips for one resolution."""
    pattern = stage_source(w, h, frames)
    src = core.imwri.Read(pattern)
    src = core.resize.Point(src, format=vs.RGBS)
    src = core.std.AssumeFPS(src, fpsnum=30, fpsden=1)
    mv = core.std.BlankClip(width=w, height=h, format=vs.RGBS,
                            length=frames, fpsnum=30, fpsden=1)
    # constant horizontal flow, current->previous (pixels); value irrelevant to cost
    mv = core.std.Expr(mv, expr=["-8.0", "0.0", "0.0"])
    return src, mv


def measure(src, mv, multi):
    """Minimum per-pair time (ms) over timed passes; first pass is warm-up."""
    nout = None
    pair_ms = []
    for i in range(a.passes + 1):
        kwargs = dict(multi=multi, scene_threshold=0.0, duplicate_threshold=0.0)
        if os.environ.get("ANR_LOG"):
            kwargs["log"] = 1
        if not a.no_mv:
            kwargs["mv"] = mv
        out = getattr(core, a.plugin).FrameGen(src, **kwargs)  # fresh session each pass
        if nout is None:
            nout = out.num_frames
        t0 = time.perf_counter()
        for n in range(nout):
            out.get_frame(n)  # synchronous: drives evaluate + readback
        dt = (time.perf_counter() - t0) * 1000.0  # ms for whole sequence
        if i > 0:  # discard warm-up pass
            pair_ms.append(dt / (src.num_frames - 1))
    return min(pair_ms), nout, len(pair_ms)


reports = []
for label in a.res:
    if label not in RES_MAP:
        print("skip unknown resolution", label)
        continue
    w, h = RES_MAP[label]
    src, mv = build_clips(w, h, a.frames)
    for m in a.multi:
        print("measuring %-6s %dx ..." % (label, m), flush=True)
        ms_pair, nout, npass = measure(src, mv, m)
        fps = 1000.0 * m / ms_pair
        print("  ms/pair=%.3f  out_fps=%.1f  (nout=%d, passes=%d)"
              % (ms_pair, fps, nout, npass), flush=True)
        reports.append({"res": label, "size": [w, h], "multi": m,
                        "ms_per_pair": round(ms_pair, 3),
                        "out_fps": round(fps, 1),
                        "output_frames": nout, "timed_passes": npass})

outdir = os.path.join(ROOT, "测试数据", "results")
os.makedirs(outdir, exist_ok=True)
outpath = a.out or os.path.join(outdir, "anr_speed.json")
with open(outpath, "w", encoding="utf-8") as fh:
    json.dump({"plugin": a.plugin, "source_frames": a.frames, "no_mv": a.no_mv,
               "passes": a.passes, "reports": reports}, fh,
              indent=2, ensure_ascii=False)
print("wrote", outpath)
