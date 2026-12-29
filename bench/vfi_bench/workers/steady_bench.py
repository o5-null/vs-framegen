"""One-minute steady-state throughput worker for the vvfg VapourSynth plugin.

Same decode / frame construction / warm-up convention as vk-interop/test/perf_ab.py.
Differences: the short decoded clip is repeated with VapourSynth std.Loop into a single
long clip (each output frame has a unique frame number, so no frame-cache hits), and the
measurement keeps requesting frames until the requested wall time (default 60 s) elapses.
Warm-up: get_frame(0) (init, reported as first_ms) + 2*multi output frames (2 pairs) like
perf_ab; timing starts after that. Reports per-generated-frame stats, per-pair stats,
10-second segment means (steady state check) and whole-window / after-5s stats.

Called by bench/vfi_bench/throughput_theory.py (`throughput --steady-seconds N`).

Usage:
    python steady_bench.py <mode> <plugin-dir> [options]
      mode: cpu | gpu | gpu_nodl   (gpu = resident=2 + GPUUpload ... GPUDownload)
      --pix yuv8|yuv10   (default yuv8)
      --w --h            (default 1920 816)
      --clip PATH        (default the 1080p h264 8-bit perf_ab clip; for yuv10 pass a 10-bit clip)
      --start SEC        (default 0)
      --multi N          (default 2)
      --lanes N          (vvfg only)
      --seconds S        (default 60)
      --source-frames N  base decoded frames looped (default 120)
      --loop-times N     std.Loop repetitions (default 1000)
      --json PATH        result JSON
      --dump PATH        per-pair / per-frame times JSON
      --tag STR
"""
import ctypes
import json
import os
import subprocess
import sys
import threading
import time
from pathlib import Path

ROOT = str(Path(__file__).resolve().parents[3])
FFMPEG = os.path.join(ROOT, "vk-interop", "prefix", "bin", "ffmpeg.exe")
DEFAULT_CLIP = os.path.join(ROOT, "测试数据", "media", "codec",
                            "1080p_h264_yuv420p_8bit_sdr_6s_mtx_h264_1080p.mkv")
TMP = os.environ.get("TEMP", ".")


def parse(argv):
    o = {"mode": argv[1], "dir": argv[2], "pix": "yuv8", "w": 1920, "h": 816,
         "clip": DEFAULT_CLIP, "start": 0.0, "multi": 2, "lanes": None,
         "seconds": 60.0, "source_frames": 120, "loop_times": 1000,
         "json": "", "dump": "", "tag": ""}
    keys = {"--pix": ("pix", str), "--w": ("w", int), "--h": ("h", int),
            "--clip": ("clip", str), "--start": ("start", float), "--multi": ("multi", int),
            "--lanes": ("lanes", int), "--seconds": ("seconds", float),
            "--source-frames": ("source_frames", int), "--loop-times": ("loop_times", int),
            "--json": ("json", str), "--dump": ("dump", str), "--tag": ("tag", str)}
    rest = argv[3:]
    i = 0
    while i < len(rest):
        k = keys.get(rest[i])
        if k is None:
            raise SystemExit("unknown option " + rest[i])
        o[k[0]] = k[1](rest[i + 1])
        i += 2
    return o


def decode(clip, width, height, start, frames, pix):
    bps = 1 if pix == "yuv8" else 2
    frame_bytes = width * height * 3 // 2 * bps
    need = frame_bytes * frames
    key = "%dx%d_%d_%s" % (width, height, int(start * 1000), pix)
    raw = os.path.join(TMP, "steady-ab-%s_%s.yuv" % (os.path.splitext(os.path.basename(clip))[0], key))
    if not (os.path.exists(raw) and os.path.getsize(raw) >= need):
        env = dict(os.environ)
        env["PATH"] = (os.path.join(ROOT, "vk-interop", "prefix", "bin") + os.pathsep +
                       r"C:\msys64\clang64\bin" + os.pathsep + env.get("PATH", ""))
        pf = "yuv420p" if bps == 1 else "yuv420p10le"
        subprocess.run([FFMPEG, "-v", "error", "-y", "-ss", str(start), "-i", clip,
                        "-frames:v", str(frames), "-pix_fmt", pf, "-f", "rawvideo", raw],
                       check=True, env=env)
    with open(raw, "rb") as handle:
        data = handle.read(need)
    out = []
    cw, ch = width // 2, height // 2
    for i in range(frames):
        base = i * frame_bytes
        y = data[base:base + width * height * bps]
        u = data[base + width * height * bps:base + (width * height + cw * ch) * bps]
        v = data[base + (width * height + cw * ch) * bps:base + frame_bytes]
        out.append((y, u, v))
    return out


def write_plane(frame, plane, blob, row_bytes, height):
    dst = frame.get_write_ptr(plane)
    if hasattr(dst, "value"):
        dst = dst.value
    stride = frame.get_stride(plane)
    src = (ctypes.c_ubyte * len(blob)).from_buffer_copy(blob)
    for row in range(height):
        ctypes.memmove(dst + row * stride, ctypes.byref(src, row * row_bytes), row_bytes)


def make_source(core, vs, frames, width, height, pix):
    fmt = vs.YUV420P8 if pix == "yuv8" else vs.YUV420P10
    bps = 1 if pix == "yuv8" else 2
    blank = core.std.BlankClip(width=width, height=height, format=fmt,
                               length=len(frames), fpsnum=24, fpsden=1)
    cw, ch = width // 2, height // 2

    def fill(n, f):
        fb = f.copy()
        y, u, v = frames[n]
        write_plane(fb, 0, y, width * bps, height)
        write_plane(fb, 1, u, cw * bps, ch)
        write_plane(fb, 2, v, cw * bps, ch)
        return fb

    return core.std.ModifyFrame(blank, blank, fill)


def stats(ms):
    ms = sorted(ms)
    n = len(ms)
    if not n:
        return None
    return {"n": n, "mean": sum(ms) / n, "median": ms[n // 2],
            "p95": ms[min(n - 1, int(n * 0.95))], "min": ms[0], "max": ms[-1]}


class _Sampler:
    """每 100ms 记录一次累计输出帧数，覆盖预热与稳态全流程（与 perf_ab 同口径）。"""

    def __init__(self, interval=0.1):
        self.interval = interval
        self.frames = 0
        self.samples = []
        self._t0 = None
        self._stop = threading.Event()
        self._thr = None

    def start(self):
        self._t0 = time.perf_counter()
        self.samples = [[0, 0]]
        self._stop.clear()
        self._thr = threading.Thread(target=self._run, daemon=True)
        self._thr.start()

    def _run(self):
        k = 1
        while not self._stop.is_set():
            wait = self._t0 + k * self.interval - time.perf_counter()
            if wait > 0 and self._stop.wait(wait):
                break
            if self._stop.is_set():
                break
            self.samples.append([int(round((time.perf_counter() - self._t0) * 1000)), self.frames])
            k += 1

    def stop(self):
        self._stop.set()
        if self._thr is not None:
            self._thr.join(timeout=1.0)
        if self._t0 is not None:
            self.samples.append([int(round((time.perf_counter() - self._t0) * 1000)), self.frames])


def main(argv):
    o = parse(argv)
    multi = o["multi"]
    width, height = o["w"], o["h"]
    seconds = o["seconds"]

    import vapoursynth as vs
    core = vs.core
    dll = os.path.join(o["dir"], "vvfg.dll")
    core.std.LoadPlugin(path=dll)

    decoded = decode(o["clip"], width, height, o["start"], o["source_frames"], o["pix"])
    src = make_source(core, vs, decoded, width, height, o["pix"])
    loop = core.std.Loop(src, times=o["loop_times"])
    if o["mode"] in ("gpu", "gpu_nodl"):
        chain = getattr(core.std, "GPU" + "Upload")(loop)
    else:
        chain = loop

    kwargs = {"multi": multi, "gpu": 0, "log": 0}
    if o["lanes"] is not None:
        kwargs["lanes"] = o["lanes"]
    if o["mode"] in ("gpu", "gpu_nodl"):
        kwargs["resident"] = 2
    node = core.vvfg.FrameGen(chain, **kwargs)
    if o["mode"] == "gpu":
        sink = getattr(core.std, "GPU" + "Download")(node)
    else:
        sink = node

    sampler = _Sampler(0.1)
    sampler.start()  # 采样从首帧初始化之前开始：预热段也被 100ms 时间轴覆盖
    t_ref = sampler._t0
    t0 = time.perf_counter()
    sink.get_frame(0)
    sampler.frames += 1
    first_ms = (time.perf_counter() - t0) * 1000.0
    for n in range(1, 2 * multi):
        sink.get_frame(n)  # two pairs warm-up (model load / lazy allocations), like perf_ab
        sampler.frames += 1

    gen, pas, pairs, pair_ends = [], [], [], []
    segs = []
    seg_start = time.perf_counter()
    seg_pairs = []
    cur = 0.0
    cnt = 0
    n = 2 * multi
    t_start = time.perf_counter()
    while True:
        if n >= 2 * multi and time.perf_counter() - t_ref >= seconds:
            break
        s = time.perf_counter()
        f = sink.get_frame(n)
        dt = (time.perf_counter() - s) * 1000.0
        sampler.frames += 1
        del f
        is_pass = (n % multi == 0)
        cur += dt
        if is_pass:
            pas.append(dt)
            cnt = 0
        else:
            gen.append(dt)
            cnt += 1
        if cnt == multi - 1:
            pairs.append(cur)
            seg_pairs.append(cur)
            now = time.perf_counter()
            pair_ends.append(now - t_start)
            if now - seg_start >= 10.0:
                segs.append({"t": round(now - t_start, 1), "pairs": len(seg_pairs),
                             "mean_pair_ms": round(sum(seg_pairs) / len(seg_pairs), 3)})
                seg_pairs = []
                seg_start = now
            cur = 0.0
            cnt = 0
        n += 1
    elapsed = time.perf_counter() - t_ref
    measure_elapsed = time.perf_counter() - t_start
    sampler.stop()
    if seg_pairs:
        segs.append({"t": round(time.perf_counter() - t_start, 1), "pairs": len(seg_pairs),
                     "mean_pair_ms": round(sum(seg_pairs) / len(seg_pairs), 3)})

    st_gen = stats(gen)
    st_pas = stats(pas)
    st_pair = stats(pairs)
    steady = [p for p, te in zip(pairs, pair_ends) if te >= 5.0]
    st_steady = stats(steady)
    res = {
        "engine": "vvfg", "mode": o["mode"], "pix": o["pix"], "size": "%dx%d" % (width, height),
        "multi": multi, "lanes": o["lanes"], "dll": dll,
        "seconds_target": seconds, "seconds_actual": round(elapsed, 2),
        "measure_seconds": round(measure_elapsed, 2),
        "pairs_n": len(pairs), "gen_frames_n": len(gen), "first_ms": round(first_ms, 2),
        "warmup_pairs": 2, "loop_times": o["loop_times"], "source_frames": o["source_frames"],
        "sample_ms": 100, "samples": sampler.samples,
        "ms_per_gen_mean": st_gen["mean"], "ms_per_gen_median": st_gen["median"],
        "ms_per_gen_p95": st_gen["p95"],
        "ms_pair_mean": st_pair["mean"], "ms_pair_median": st_pair["median"],
        "ms_pair_p95": st_pair["p95"],
        "passthru_ms_mean": st_pas["mean"] if st_pas else None,
        "out_fps": 1000.0 * multi / st_pair["mean"],
        "after5s_ms_pair_mean": st_steady["mean"] if st_steady else None,
        "after5s_out_fps": (1000.0 * multi / st_steady["mean"]) if st_steady else None,
        "segments_10s": segs,
        "tag": o["tag"],
    }
    brief = dict(res)
    brief.pop("samples", None)
    print(json.dumps(brief, ensure_ascii=False))
    if o["json"]:
        with open(o["json"], "w", encoding="utf-8") as handle:
            json.dump(res, handle, ensure_ascii=False, indent=2)
    if o["dump"]:
        with open(o["dump"], "w", encoding="utf-8") as handle:
            json.dump({"pairs": pairs, "gen": gen, "pas": pas,
                       "samples": sampler.samples}, handle)
    sys.stdout.flush()
    os._exit(0)  # same as perf_ab: engine teardown can crash at interpreter exit


if __name__ == "__main__":
    main(sys.argv)
