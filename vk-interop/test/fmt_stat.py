"""Numeric sanity check: generated frame plane statistics under different metadata.

Runs a short clip through vdlssg, returns per-plane min/mean/max of generated frames so a wrong
transfer curve or range shows up as an obvious outlier.
"""
import argparse
import ctypes
import json
import os
import sys

ROOT = r"E:\code\dlssg-vfi"
FFMPEG = os.path.join(ROOT, "vk-interop", "prefix", "bin", "ffmpeg.exe")
TMP = os.path.join(os.environ.get("TEMP", "."))


def decode(clip, w, h, start, frames, bits):
    bps = 1 if bits == 8 else 2
    fb = w * h * 3 // 2 * bps
    raw = os.path.join(TMP, "fmtstat-%s_%dx%d_%d_%d.yuv" % (
        os.path.splitext(os.path.basename(clip))[0], w, h, int(start * 1000), bits))
    if not (os.path.exists(raw) and os.path.getsize(raw) >= fb * frames):
        env = dict(os.environ)
        env["PATH"] = os.path.join(ROOT, "vk-interop", "prefix", "bin") + os.pathsep + \
            r"C:\msys64\clang64\bin" + os.pathsep + env.get("PATH", "")
        import subprocess
        subprocess.run([FFMPEG, "-v", "error", "-y", "-ss", str(start), "-i", clip, "-frames:v",
                        str(frames), "-pix_fmt", "yuv420p" if bits == 8 else "yuv420p10le",
                        "-f", "rawvideo", raw], check=True, env=env)
    with open(raw, "rb") as fh:
        data = fh.read(fb * frames)
    return [data[i * fb:(i + 1) * fb] for i in range(frames)], fb


def main(argv):
    ap = argparse.ArgumentParser()
    ap.add_argument("--clip", required=True)
    ap.add_argument("--w", type=int, default=1920)
    ap.add_argument("--h", type=int, default=1080)
    ap.add_argument("--start", type=float, default=1.0)
    ap.add_argument("--frames", type=int, default=6)
    ap.add_argument("--bits", type=int, default=8)
    ap.add_argument("--multi", type=int, default=6)
    ap.add_argument("--transfer", type=int, default=1)
    ap.add_argument("--matrix", type=int, default=1)
    ap.add_argument("--primaries", type=int, default=1)
    ap.add_argument("--range", type=int, default=0)
    a = ap.parse_args(argv)

    import vapoursynth as vs
    core = vs.core
    core.std.LoadPlugin(path=os.path.join(ROOT, "vs-fg", "bin", "vdlssg.dll"))
    frames, fb = decode(a.clip, a.w, a.h, a.start, a.frames, a.bits)
    bps = 1 if a.bits == 8 else 2
    fmt = vs.YUV420P8 if a.bits == 8 else vs.YUV420P10
    blank = core.std.BlankClip(width=a.w, height=a.h, format=fmt, length=len(frames), fpsnum=24,
                               fpsden=1)
    ys = a.w * a.h * bps
    us = a.w // 2 * (a.h // 2) * bps

    def fill(n, f):
        fb2 = f.copy()
        y, u, v = frames[n][:ys], frames[n][ys:ys + us], frames[n][ys + us:]
        for p, blob, ww, hh in ((0, y, a.w, a.h), (1, u, a.w // 2, a.h // 2),
                                (2, v, a.w // 2, a.h // 2)):
            dst = fb2.get_write_ptr(p)
            st = fb2.get_stride(p)
            if st == ww * bps:
                ctypes.memmove(dst, blob, len(blob))
            else:
                for row in range(hh):
                    ctypes.memmove(dst + row * st,
                                   blob[row * ww * bps:(row + 1) * ww * bps], ww * bps)
        pr = fb2.props
        pr._Transfer, pr._Matrix, pr._Primaries, pr._Range = (a.transfer, a.matrix,
                                                              a.primaries, a.range)
        return fb2

    src = core.std.ModifyFrame(blank, blank, fill)
    node = core.vdlssg.FrameGen(src, multi=a.multi, gpu=0)
    out = []
    for n in (a.multi, a.multi + 1, 2 * a.multi, 2 * a.multi + 1):
        f = node.get_frame(n)
        stat = []
        for p in range(3):
            plane = f[p]
            arr = memoryview(plane)
            if bps == 1:
                vals = bytes(arr)
                stat.append([min(vals), sum(vals) / len(vals), max(vals)])
            else:
                vv = memoryview(plane).cast("H")
                stat.append([min(vv), sum(vv) / len(vv), max(vv)])
        out.append({"n": n, "planes": stat})
    print(json.dumps({"meta": {k: getattr(a, k) for k in
                               ("transfer", "matrix", "primaries", "range", "bits")},
                      "out": out}))
    sys.stdout.flush()
    os._exit(0)


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
