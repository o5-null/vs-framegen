"""1080p / 4K throughput A/B for the three frame-generation engines.

Usage:
    python perf_ab.py <engine> <mode> <frames> <plugin-dir> [options]

    engine      vdlssg | vvfg | vxessfg
    mode        cpu | gpu      (gpu = resident=2, GPUUpload input + GPUDownload sink)
    --no-download  gpu only: stop at the GPU output node (no GPUDownload); times submit/return of
                   the resident filter without the 4K readback that the real zero-copy VO does not do
    frames      source frames; the output node carries frames*multi
    plugin-dir  directory holding <engine>.dll (its runtime dirs sit next to it)

    --w N --h N     source size (default 1920x816, the h264 test clip)
    --clip PATH     source video (default the 1080p h264 clip)
    --start SEC     seek offset in the source before decoding (default 0)
    --multi N       frames generated per pair + 1 (default 2)
    --lanes N       vvfg only: lanes= passed to the filter (default: not passed = 1)
    --tag LABEL     free-form label written into the JSON (e.g. 0.4.0)
    --json PATH     write the result object here
    --dump PATH     write the raw per-frame times here (locating one-off stalls)

Why one engine per process: the engine session is a process-level singleton and fixes its back
buffer at create time, so a second filter (or the other path) cannot be timed in the same process.

Why the first two pairs are warm-up: engines build their model lazily. vvfg pays about 2 s on its
second interpolation (nvVFXVideoFrameGeneration load), and charging that one-off to a measured
frame swamps the mean.

The source is decoded once by the bundled ffmpeg into raw yuv420p (4K included) and written into
VS frames, same as vdlssg_real1080p.py -- the VS builds here carry no source filter.
"""
import ctypes
import json
import os
import subprocess
import sys
import threading
import time

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)  # work/vk-interop
FFMPEG = os.path.join(ROOT, "prefix", "bin", "ffmpeg.exe")
DEFAULT_CLIP = (r"E:/code/dlssg-vfi/测试数据/media/codec/"
                r"1080p_h264_yuv420p_8bit_sdr_6s_mtx_h264_1080p.mkv")
TMP = os.path.join(os.environ.get("TEMP", "."))


def _ffmpeg(args):
    env = dict(os.environ)
    env["PATH"] = (os.path.join(ROOT, "prefix", "bin") + os.pathsep +
                   r"C:\msys64\clang64\bin" + os.pathsep + env.get("PATH", ""))
    return subprocess.run([FFMPEG] + args, check=True, env=env)


def decode(clip, width, height, start, frames):
    """Decode once into a raw file keyed by clip/size/start, shared by every run of the matrix."""
    frame_bytes = width * height * 3 // 2
    need = frame_bytes * frames
    key = "%dx%d_%d" % (width, height, int(start * 1000))
    raw = os.path.join(TMP, "perf-ab-%s_%s.yuv" % (os.path.splitext(os.path.basename(clip))[0], key))
    if not (os.path.exists(raw) and os.path.getsize(raw) >= need):
        _ffmpeg(["-v", "error", "-y", "-ss", str(start), "-i", clip, "-frames:v", str(frames),
                 "-pix_fmt", "yuv420p", "-f", "rawvideo", raw])
    with open(raw, "rb") as handle:
        data = handle.read(need)
    out = []
    for i in range(frames):
        base = i * frame_bytes
        y = data[base:base + width * height]
        u = data[base + width * height:base + width * height + width * height // 4]
        v = data[base + width * height + width * height // 4:base + frame_bytes]
        out.append((y, u, v))
    return out


def write_plane(frame, plane, blob, width, height):
    dst = frame.get_write_ptr(plane)
    stride = frame.get_stride(plane)
    if stride == width:
        ctypes.memmove(dst, blob, len(blob))
        return
    src = (ctypes.c_ubyte * len(blob)).from_buffer_copy(blob)
    for row in range(height):
        ctypes.memmove(dst + row * stride, ctypes.byref(src, row * width), width)


def make_source(core, vs, frames, width, height):
    blank = core.std.BlankClip(width=width, height=height, format=vs.YUV420P8,
                               length=len(frames), fpsnum=24, fpsden=1)
    cw, ch = width // 2, height // 2

    def fill(n, f):
        fb = f.copy()
        y, u, v = frames[n]
        write_plane(fb, 0, y, width, height)
        write_plane(fb, 1, u, cw, ch)
        write_plane(fb, 2, v, cw, ch)
        return fb

    return core.std.ModifyFrame(blank, blank, fill)


def stats(ms):
    ms = sorted(ms)
    n = len(ms)
    return {"n": n, "mean": sum(ms) / n, "median": ms[n // 2],
            "p95": ms[min(n - 1, int(n * 0.95))], "min": ms[0], "max": ms[-1]}


class _Sampler:
    """每 100ms 记录一次累计输出帧数（覆盖预热与稳态整个进程），供画曲线/分层统计。"""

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


def parse(argv):
    opts = {"engine": argv[1], "mode": argv[2], "frames": int(argv[3]), "dir": argv[4],
            "w": 1920, "h": 816, "clip": DEFAULT_CLIP, "start": 0.0, "multi": 2,
            "lanes": None,
            "scene": None, "cadence": None, "duplicate": None,
            "log": 0, "tag": "", "json": "", "dump": "", "hash": "", "no_download": False,
            "script_opts": {}}
    keys = {"--w": ("w", int), "--h": ("h", int), "--clip": ("clip", str),
            "--start": ("start", float), "--multi": ("multi", int),
            "--lanes": ("lanes", int),
            "--scene": ("scene", float), "--cadence": ("cadence", float),
            "--duplicate": ("duplicate", float), "--log": ("log", int),
            "--tag": ("tag", str), "--json": ("json", str), "--dump": ("dump", str),
            "--hash": ("hash", str)}
    rest = argv[5:]
    i = 0
    while i < len(rest):
        if rest[i] == "--no-download":
            opts["no_download"] = True
            i += 1
            continue
        if rest[i] == "--opt":
            name, _, value = rest[i + 1].partition("=")
            if not name or "=" not in rest[i + 1]:
                raise SystemExit("--opt expects name=value")
            # 插件属性统一按数值/字符串下发，便于压测脚本选项。
            conv = value
            for cast in (int, float):
                try:
                    conv = cast(value)
                    break
                except ValueError:
                    pass
            opts["script_opts"][name] = conv
            i += 2
            continue
        key = keys.get(rest[i])
        if key is None:
            raise SystemExit("unknown option " + rest[i])
        opts[key[0]] = key[1](rest[i + 1])
        i += 2
    return opts


def main(argv):
    o = parse(argv)
    engine, mode, frames, multi = o["engine"], o["mode"], o["frames"], o["multi"]
    width, height = o["w"], o["h"]

    import vapoursynth as vs
    core = vs.core
    dll = os.path.join(o["dir"], engine + ".dll")
    core.std.LoadPlugin(path=dll)

    decoded = decode(o["clip"], width, height, o["start"], frames)
    src = make_source(core, vs, decoded, width, height)
    if mode == "gpu":
        src = getattr(core.std, "GPU" + "Upload")(src)

    kwargs = {"multi": multi, "gpu": 0, "log": o["log"]}
    if o["scene"] is not None:
        kwargs["scene_threshold"] = o["scene"]
    if o["cadence"] is not None:
        kwargs["cadence_threshold"] = o["cadence"]
    if o["duplicate"] is not None:
        kwargs["duplicate_threshold"] = o["duplicate"]
    if engine == "vvfg" and o["lanes"] is not None:
        kwargs["lanes"] = o["lanes"]
    kwargs.update(o["script_opts"])
    # mode=gpu 已由 GPUUpload 输入帧自动选路（插件移除了 resident 参数），不再下发。
    node = getattr(core, engine).FrameGen(src, **kwargs)
    no_download = bool(o["no_download"])
    if no_download and mode != "gpu":
        raise SystemExit("--no-download only applies to mode=gpu")
    if no_download and o["hash"]:
        raise SystemExit("--hash needs CPU frames; drop --no-download or --hash")
    sink = node if no_download else (
        getattr(core.std, "GPU" + "Download")(node) if mode == "gpu" else node)

    total_out = frames * multi
    # 采样线程覆盖整个进程：首帧初始化/模型懒加载/预热/稳态都在同一时间轴上，每 100ms 记一次累计输出帧数。
    sampler = _Sampler(0.1)
    sampler.start()
    t0 = time.perf_counter()
    sink.get_frame(0)  # session init, stage create
    sampler.frames += 1
    t_first = (time.perf_counter() - t0) * 1000.0
    # Two pairs of warm-up: frame 0 is a pass-through, the rest cover the lazily built model
    # (vvfg's ~2 s NVVFX load lands on its second interpolation).
    for n in range(1, 2 * multi):
        sink.get_frame(n)
        sampler.frames += 1

    generated, passthru, hashes = [], [], []
    for n in range(2 * multi, total_out):
        t0 = time.perf_counter()
        f = sink.get_frame(n)
        dt = (time.perf_counter() - t0) * 1000.0
        sampler.frames += 1
        (passthru if n % multi == 0 else generated).append(dt)
        if o["hash"]:
            import hashlib
            h = hashlib.sha256()
            for p in range(f.format.num_planes):
                hh = f.height >> (f.format.subsampling_h if p > 0 else 0)
                stride = f.get_stride(p)
                ptr = f.get_read_ptr(p)
                if hasattr(ptr, "value"):
                    ptr = ptr.value
                arr = (ctypes.c_ubyte * (stride * hh)).from_address(ptr)
                h.update(bytes(arr))
            hashes.append(h.hexdigest())
        del f
        f = None

    st = stats(generated)
    sampler.stop()
    result = {"engine": engine, "mode": mode, "frames": frames, "multi": multi,
              "lanes": o["lanes"], "no_download": no_download,
              "size": "%dx%d" % (width, height), "tag": o["tag"],
              "ms_per_frame": st["mean"], "fps": 1000.0 / st["mean"],
              "ms_per_generated": st["median"], "fps_median": 1000.0 / st["median"],
              "first_ms": t_first, "stats": st,
              "passthru": stats(passthru) if passthru else None, "dll": dll,
              "sample_ms": 100, "samples": sampler.samples}
    if hashes:
        result["hashes"] = hashes
    if o["dump"]:
        with open(o["dump"], "w", encoding="utf-8") as handle:
            json.dump({"tag": o["tag"], "engine": engine, "multi": multi,
                       "generated": generated, "passthru": passthru,
                       "first_ms": t_first, "samples": sampler.samples}, handle)
    # stdout 只打摘要（samples 可能几百行），完整 samples 在 --json 文件里
    brief = dict(result)
    brief.pop("samples", None)
    print(json.dumps(brief, ensure_ascii=False))
    if o["json"]:
        with open(o["json"], "w", encoding="utf-8") as handle:
            json.dump(result, handle, ensure_ascii=False, indent=2)

    # The engine's teardown can crash while the process unloads; the measurement is already
    # printed, so leave without running the module cleanup.
    sys.stdout.flush()
    os._exit(0)


if __name__ == "__main__":
    sys.exit(main(sys.argv))
