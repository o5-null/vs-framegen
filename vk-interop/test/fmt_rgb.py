"""RGBS (planar float RGB) input path check: build an RGBS clip from YUV, run vdlssg, report reach
plus hashes for SDR and PQ metadata. Complements perf_fmt.py, which only covers planar YUV.
"""
import argparse
import ctypes
import hashlib
import json
import os
import subprocess
import sys

ROOT = r"E:\code\dlssg-vfi"
FFMPEG = os.path.join(ROOT, "vk-interop", "prefix", "bin", "ffmpeg.exe")
TMP = os.path.join(os.environ.get("TEMP", "."))


def decode(clip, w, h, start, frames, bits):
    bps = 1 if bits == 8 else 2
    fb = w * h * 3 // 2 * bps
    raw = os.path.join(TMP, "fmtrgb-%s_%dx%d_%d_%d.yuv" % (
        os.path.splitext(os.path.basename(clip))[0], w, h, int(start * 1000), bits))
    if not (os.path.exists(raw) and os.path.getsize(raw) >= fb * frames):
        env = dict(os.environ)
        env["PATH"] = os.path.join(ROOT, "vk-interop", "prefix", "bin") + os.pathsep + \
            r"C:\msys64\clang64\bin" + os.pathsep + env.get("PATH", "")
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
    ap.add_argument("--frames", type=int, default=8)
    ap.add_argument("--bits", type=int, default=8)
    ap.add_argument("--multi", type=int, default=6)
    ap.add_argument("--transfer", type=int, default=1)
    ap.add_argument("--matrix", type=int, default=1)
    ap.add_argument("--primaries", type=int, default=1)
    ap.add_argument("--hash", type=int, default=1)
    ap.add_argument("--json", default="")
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
        pr._Transfer, pr._Matrix, pr._Primaries, pr._Range = a.transfer, a.matrix, a.primaries, 0
        return fb2

    yuv = core.std.ModifyFrame(blank, blank, fill)
    # YUV -> RGBS (float), carry transfer metadata through
    matrix = "2020ncl" if a.matrix == 9 else "709"
    rgb = core.resize.Bicubic(yuv, format=vs.RGBS, matrix_in_s=matrix, range_in_s="limited")
    node = core.vdlssg.FrameGen(rgb, multi=a.multi, gpu=0)
    hashes = []
    first = None
    for n in range(a.frames * a.multi):
        try:
            f = node.get_frame(n)
        except Exception as e:  # noqa: BLE001
            first = "raise@%d: %s" % (n, e)
            break
        if a.hash and n >= 2 * a.multi:
            h = hashlib.sha256()
            for p in range(f.format.num_planes):
                hh = f.height >> (f.format.subsampling_h if p > 0 else 0)
                ptr = f.get_read_ptr(p)
                if hasattr(ptr, "value"):
                    ptr = ptr.value
                arr = (ctypes.c_ubyte * (f.get_stride(p) * hh)).from_address(ptr)
                h.update(bytes(arr))
            hashes.append(h.hexdigest())
        del f
    res = {"rgbs": 1, "bits": a.bits, "transfer": a.transfer, "matrix": a.matrix,
           "frames_ok": len(hashes), "error": first, "hashes": hashes}
    print(json.dumps({k: v for k, v in res.items() if k != "hashes"}))
    if a.json:
        with open(a.json, "w", encoding="utf-8") as h:
            json.dump(res, h, ensure_ascii=False, indent=2)
    sys.stdout.flush()
    os._exit(0)


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
