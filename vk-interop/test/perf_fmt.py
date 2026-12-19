"""Colour-format compatibility matrix for vdlssg (and any FrameGen filter using the same contract).

Decodes a real clip into planar YUV at the requested bit depth, tags every frame with the colour
metadata VapourSynth callers use, runs the filter and reports reach + per-format output hashes.
Used as the baseline for the GPU-side colour conversion work.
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


def _decode(clip, width, height, start, frames, bits):
    bps = 1 if bits == 8 else 2
    frame_bytes = width * height * 3 // 2 * bps
    key = "%dx%d_%d_%d" % (width, height, int(start * 1000), bits)
    raw = os.path.join(TMP, "perf-fmt-%s_%s.yuv" % (os.path.splitext(os.path.basename(clip))[0], key))
    if not (os.path.exists(raw) and os.path.getsize(raw) >= frame_bytes * frames):
        pix = "yuv420p" if bits == 8 else "yuv420p10le"
        env = dict(os.environ)
        env["PATH"] = (os.path.join(ROOT, "vk-interop", "prefix", "bin") + os.pathsep +
                       r"C:\msys64\clang64\bin" + os.pathsep + env.get("PATH", ""))
        subprocess.run([FFMPEG, "-v", "error", "-y", "-ss", str(start), "-i", clip, "-frames:v",
                        str(frames), "-pix_fmt", pix, "-f", "rawvideo", raw], check=True, env=env)
    with open(raw, "rb") as handle:
        data = handle.read(frame_bytes * frames)
    return [data[i * frame_bytes:(i + 1) * frame_bytes] for i in range(frames)], frame_bytes


def main(argv):
    ap = argparse.ArgumentParser()
    ap.add_argument("--clip", required=True)
    ap.add_argument("--w", type=int, default=1920)
    ap.add_argument("--h", type=int, default=1080)
    ap.add_argument("--start", type=float, default=1.0)
    ap.add_argument("--frames", type=int, default=8)
    ap.add_argument("--bits", type=int, default=8)
    ap.add_argument("--multi", type=int, default=6)
    ap.add_argument("--transfer", type=int, default=1)     # 1=SDR 16=PQ 18=HLG
    ap.add_argument("--matrix", type=int, default=1)       # 1=BT.709 9=BT.2020nc
    ap.add_argument("--primaries", type=int, default=1)    # 1=BT.709 9=BT.2020
    ap.add_argument("--range", type=int, default=0)        # 0=limited 1=full
    ap.add_argument("--dovi", type=int, default=0)
    ap.add_argument("--pipeline", type=int, default=1)
    ap.add_argument("--dir", default=os.path.join(ROOT, "vs-fg", "bin"))
    ap.add_argument("--hash", type=int, default=1)
    ap.add_argument("--log", type=int, default=0)
    ap.add_argument("--json", default="")
    ap.add_argument("--dumpdir", default="")
    a = ap.parse_args(argv)

    import vapoursynth as vs
    core = vs.core
    core.std.LoadPlugin(path=os.path.join(a.dir, "vdlssg.dll"))

    frames, frame_bytes = _decode(a.clip, a.w, a.h, a.start, a.frames, a.bits)
    bps = 1 if a.bits == 8 else 2
    fmt = vs.YUV420P8 if a.bits == 8 else vs.YUV420P10
    blank = core.std.BlankClip(width=a.w, height=a.h, format=fmt, length=len(frames), fpsnum=24,
                               fpsden=1)
    ys = a.w * a.h * bps
    us = a.w // 2 * (a.h // 2) * bps

    def planes(i):
        b = frames[i]
        return b[:ys], b[ys:ys + us], b[ys + us:]

    def write_plane(frame, plane, blob, width, height):
        dst = frame.get_write_ptr(plane)
        stride = frame.get_stride(plane)
        if stride == width * bps:
            ctypes.memmove(dst, blob, len(blob))
            return
        for row in range(height):
            ctypes.memmove(dst + row * stride * bps, blob[row * width * bps:(row + 1) * width * bps],
                           width * bps)

    def fill(n, f):
        fb = f.copy()
        y, u, v = planes(n)
        write_plane(fb, 0, y, a.w, a.h)
        write_plane(fb, 1, u, a.w // 2, a.h // 2)
        write_plane(fb, 2, v, a.w // 2, a.h // 2)
        p = fb.props
        p._Transfer = a.transfer
        p._Matrix = a.matrix
        p._Primaries = a.primaries
        p._Range = a.range
        p._ChromaLocation = 0
        if a.dovi:
            p._DolbyVision = 1
        return fb

    src = core.std.ModifyFrame(blank, blank, fill)
    os.environ["VDLSSG_ASYNC"] = str(a.pipeline)
    node = core.vdlssg.FrameGen(src, multi=a.multi, gpu=0, log=a.log)
    total = a.frames * a.multi
    hashes = []
    first = None
    for n in range(total):
        try:
            f = node.get_frame(n)
        except Exception as e:  # noqa: BLE001
            first = "raise@%d: %s" % (n, e)
            break
        if a.hash and n >= 2 * a.multi:
            h = hashlib.sha256()
            parts = []
            for p in range(f.format.num_planes):
                hh = f.height >> (f.format.subsampling_h if p > 0 else 0)
                ww = f.width >> (f.format.subsampling_w if p > 0 else 0)
                ptr = f.get_read_ptr(p)
                if hasattr(ptr, "value"):
                    ptr = ptr.value
                arr = (ctypes.c_ubyte * (f.get_stride(p) * hh)).from_address(ptr)
                raw = bytes(arr)
                h.update(raw)
                if a.dumpdir:
                    row = ww * bps
                    parts.append(b"".join(raw[y * f.get_stride(p):y * f.get_stride(p) + row]
                                          for y in range(hh)))
            hashes.append(h.hexdigest())
            if a.dumpdir:
                os.makedirs(a.dumpdir, exist_ok=True)
                with open(os.path.join(a.dumpdir, "n%03d.yuv" % n), "wb") as out:
                    out.write(b"".join(parts))
        del f
    res = {"clip": os.path.basename(a.clip), "bits": a.bits, "transfer": a.transfer,
           "matrix": a.matrix, "primaries": a.primaries, "range": a.range, "dovi": a.dovi,
           "pipeline": a.pipeline, "frames_ok": len(hashes) if a.hash else total, "error": first,
           "hashes": hashes}
    print(json.dumps({k: v for k, v in res.items() if k != "hashes"}))
    if a.json:
        with open(a.json, "w", encoding="utf-8") as h:
            json.dump(res, h, ensure_ascii=False, indent=2)
    sys.stdout.flush()
    os._exit(0)


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
