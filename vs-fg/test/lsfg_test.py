"""LSFG 3.1 engine smoke test: runs vlsfg.FrameGen on the shared trailer clip and checks the
generated frames really are in-betweens of their source pair (not copies of either side)."""
import os
import sys

import numpy as np
import vapoursynth as vs

core = vs.core
here = os.path.dirname(os.path.abspath(__file__))
pkg = os.path.abspath(os.path.join(here, ".."))
multi = int(sys.argv[1]) if len(sys.argv) > 1 else 2
proxy = os.environ.get("VLSFG_PROXY", r"D:\SteamLibrary\steamapps\common\Lossless Scaling")
# Extra CLI arguments are passed to FrameGen as lsfg_* options: lsfg_perf=1, lsfg_fp16=1,
# lsfg_flow=0.5, lsfg_color_space=hdr10, lsfg_transfer=pq, lsfg_dll=<path>.
extra = {}
for arg in sys.argv[2:]:
    key, _, value = arg.partition("=")
    if key in ("lsfg_perf", "lsfg_fp16"):
        extra[key] = int(value)
    elif key == "lsfg_flow":
        extra[key] = float(value)
    else:
        extra[key] = value
print("options:", extra)

core.std.LoadPlugin(path=os.path.join(pkg, "bin", "vlsfg.dll"))
src = core.ffms2.Source(os.path.join(pkg, "..", "media", "sintel_trailer_1080p.mp4"))
src = core.resize.Bicubic(src, format=vs.RGBS, matrix_in_s="709")
src = core.std.Trim(src, 90, 93)
clip = getattr(core, "vlsfg").FrameGen(src, multi=multi, proxy_dir=proxy, log=1, **extra)
print("frames:", len(clip), "expected:", len(src) * multi)
frames = [np.asarray(clip.get_frame(i), dtype=np.float32) for i in range(len(clip))]
srcs = [np.asarray(src.get_frame(i), dtype=np.float32) for i in range(len(src))]
bad = 0
for k in range(len(src) - 1):
    a, b = srcs[k], srcs[k + 1]
    for j in range(multi - 1):
        idx = k * multi + 1 + j
        f = frames[idx]
        da = float(np.abs(f - a).mean())
        db = float(np.abs(f - b).mean())
        ab = float(np.abs(a - b).mean())
        # A true tween sits strictly between the pair: it differs from both and its distance ratio
        # roughly matches (j+1)/(multi), and its mean is close to the linear blend.
        t = (j + 1) / multi
        blend = float(np.abs(a * (1 - t) + b * t - f).mean())
        ok = da > 1e-4 and db > 1e-4 and blend < 0.05
        bad += 0 if ok else 1
        print(f"pair {k} slot {j + 1}/{multi - 1} idx {idx}: d(a)={da:.4f} d(b)={db:.4f} "
              f"d(a,b)={ab:.4f} blend_err={blend:.4f} mean={float(f.mean()):.4f} {'ok' if ok else 'FAIL'}")
repeats = sum(1 for x, y in zip(frames, frames[1:]) if float(np.abs(x - y).mean()) < 1e-4)
print("repeats:", repeats, "bad:", bad)
sys.exit(0 if bad == 0 and len(frames) == len(src) * multi else 1)
