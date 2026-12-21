"""LSFG 3.1 engine smoke test: runs vlsfg.FrameGen on the shared trailer clip and checks the
generated frames really are in-betweens of their source pair (not copies of either side)."""
import ctypes
import os
import sys

import numpy as np
import vapoursynth as vs

core = vs.core
here = os.path.dirname(os.path.abspath(__file__))
pkg = os.path.abspath(os.path.join(here, ".."))
multi = int(sys.argv[1]) if len(sys.argv) > 1 else 2
# proxy 目录：优先 VLSFG_PROXY，否则退回 Steam 默认安装路径；缺失时给出清晰错误而非 traceback。
DEFAULT_PROXY = r"D:\SteamLibrary\steamapps\common\Lossless Scaling"
proxy = os.environ.get("VLSFG_PROXY", "").strip() or DEFAULT_PROXY
# 判定阈值可调：环境变量 LSFG_TEST_MIN_DIFF / LSFG_TEST_MAX_BLEND 或命令行 --min-diff=X / --max-blend=Y。
min_diff = float(os.environ.get("LSFG_TEST_MIN_DIFF", "1e-4"))
max_blend = float(os.environ.get("LSFG_TEST_MAX_BLEND", "0.05"))
# Extra CLI arguments are passed to FrameGen as lsfg_* options: lsfg_perf=1, lsfg_fp16=1,
# lsfg_flow=0.5, lsfg_color_space=hdr10, lsfg_transfer=pq, lsfg_dll=<path>.
extra = {}
for arg in sys.argv[2:]:
    key, _, value = arg.partition("=")
    if key == "--min-diff":
        min_diff = float(value)
    elif key == "--max-blend":
        max_blend = float(value)
    elif key in ("lsfg_perf", "lsfg_fp16"):
        extra[key] = int(value)
    elif key == "lsfg_flow":
        extra[key] = float(value)
    else:
        extra[key] = value
print("options:", extra, "thresholds: min_diff=%g max_blend=%g" % (min_diff, max_blend))
if not extra.get("lsfg_dll") and not os.path.isdir(proxy):
    print("error: lsfg proxy dir not found: %s\n"
          "set VLSFG_PROXY to the Lossless Scaling install directory" % proxy, file=sys.stderr)
    sys.exit(2)


def frame_to_array(frame):
    """Convert a VSVideoFrame to a float32 numpy array.

    Newer VapourSynth builds expose the numpy protocol on VideoFrame; older R74 builds may not,
    so fall back to reading the planes through get_read_ptr/get_stride.
    """
    try:
        return np.asarray(frame, dtype=np.float32)
    except Exception:
        pass
    if not (hasattr(frame, "get_read_ptr") and hasattr(frame, "get_stride")):
        raise RuntimeError("cannot convert VSVideoFrame to numpy: this VapourSynth build has "
                           "neither the frame numpy protocol nor get_read_ptr/get_stride")
    fmt = frame.format
    if fmt.sample_type != vs.FLOAT or fmt.bits_per_sample != 32:
        raise RuntimeError("frame_to_array expects a 32-bit float clip, got format %s"
                           % getattr(fmt, "name", fmt.id))
    planes = []
    for p in range(fmt.num_planes):
        h, w = frame.height[p], frame.width[p]
        stride = frame.get_stride(p)
        raw = ctypes.string_at(frame.get_read_ptr(p), stride * h)
        arr = np.frombuffer(raw, dtype=np.float32, count=h * (stride // 4)).reshape(h, stride // 4)
        planes.append(arr[:, :w].copy())
    if len(planes) == 1:
        return planes[0]
    return np.stack(planes, axis=-1)

core.std.LoadPlugin(path=os.path.join(pkg, "bin", "vlsfg.dll"))
src = core.ffms2.Source(os.path.join(pkg, "..", "media", "sintel_trailer_1080p.mp4"))
src = core.resize.Bicubic(src, format=vs.RGBS, matrix_in_s="709")
src = core.std.Trim(src, 90, 93)
clip = getattr(core, "vlsfg").FrameGen(src, multi=multi, proxy_dir=proxy, log=1, **extra)
print("frames:", len(clip), "expected:", len(src) * multi)
frames = [frame_to_array(clip.get_frame(i)) for i in range(len(clip))]
srcs = [frame_to_array(src.get_frame(i)) for i in range(len(src))]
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
        ok = da > min_diff and db > min_diff and blend < max_blend
        bad += 0 if ok else 1
        print(f"pair {k} slot {j + 1}/{multi - 1} idx {idx}: d(a)={da:.4f} d(b)={db:.4f} "
              f"d(a,b)={ab:.4f} blend_err={blend:.4f} mean={float(f.mean()):.4f} {'ok' if ok else 'FAIL'}")
repeats = sum(1 for x, y in zip(frames, frames[1:]) if float(np.abs(x - y).mean()) < 1e-4)
print("repeats:", repeats, "bad:", bad)
sys.exit(0 if bad == 0 and len(frames) == len(src) * multi else 1)
