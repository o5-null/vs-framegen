# Real 1080p content through vdlssg, one back-buffer kind per process.
#
# Usage:  python vdlssg_real1080p.py cpu|gpu [frames]   run one path, write its luma samples
#         python vdlssg_real1080p.py compare            compare the two files
#
# Why separate processes: the engine session fixes its back buffer at create time (R10G10B10A2 for
# the GPU-resident path, RGBA16F for the CPU path) and refuses a second filter asking for the other
# one in the same process. Two runs also keep the GPU path's stage creation out of the CPU timing.
#
# The VapourSynth builds here carry no source filter (no lsmash/ffms2/imwri), so the frames are
# decoded by the bundled ffmpeg into raw yuv420p and copied into VS frames through ModifyFrame and
# VideoFrame.get_write_ptr. That keeps the content real (h264 -> yuv420p) without adding a plugin.
import ctypes
import os
import subprocess
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
FFMPEG = os.path.join(ROOT, "prefix", "bin", "ffmpeg.exe")
CLIP = (r"E:/code/dlssg-vfi/测试数据/media/codec/"
        r"1080p_h264_yuv420p_8bit_sdr_6s_mtx_h264_1080p.mkv")
TMP = os.path.join(os.environ.get("TEMP", "."))
RAW = os.path.join(TMP, "vdlssg-real-1080p.yuv")
PLUGIN = r"E:/code/dlssg-vfi/vs-dlssg/bin/vdlssg.dll"
WIDTH, HEIGHT = 1920, 816
STEP = 32  # grid pitch for the comparison, in pixels


def _ffmpeg(args):
    # The bundled ffmpeg is a mingw build that finds its DLLs on PATH (libc++ comes from clang64).
    env = dict(os.environ)
    env["PATH"] = (os.path.join(ROOT, "prefix", "bin") + os.pathsep + r"C:\msys64\clang64\bin" +
                   os.pathsep + env.get("PATH", ""))
    return subprocess.run([FFMPEG] + args, check=True, env=env)


def decode(frames):
    """Decode once into a raw file, so both paths see exactly the same pixels."""
    frame_bytes = WIDTH * HEIGHT * 3 // 2
    need = frame_bytes * frames
    if not (os.path.exists(RAW) and os.path.getsize(RAW) >= need):
        _ffmpeg(["-v", "error", "-y", "-i", CLIP, "-frames:v", str(frames),
                 "-pix_fmt", "yuv420p", "-f", "rawvideo", RAW])
    with open(RAW, "rb") as handle:
        data = handle.read(need)
    out = []
    for i in range(frames):
        base = i * frame_bytes
        y = data[base:base + WIDTH * HEIGHT]
        u = data[base + WIDTH * HEIGHT:base + WIDTH * HEIGHT + WIDTH * HEIGHT // 4]
        v = data[base + WIDTH * HEIGHT + WIDTH * HEIGHT // 4:base + frame_bytes]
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


def make_source(core, vs, frames):
    blank = core.std.BlankClip(width=WIDTH, height=HEIGHT, format=vs.YUV420P8, length=len(frames),
                               fpsnum=24, fpsden=1)
    cw, ch = WIDTH // 2, HEIGHT // 2

    def fill(n, f):
        fb = f.copy()
        y, u, v = frames[n]
        write_plane(fb, 0, y, WIDTH, HEIGHT)
        write_plane(fb, 1, u, cw, ch)
        write_plane(fb, 2, v, cw, ch)
        return fb

    return core.std.ModifyFrame(blank, blank, fill)


def samples(frame):
    ptr = frame.get_read_ptr(0)
    stride = frame.get_stride(0)
    buf = ctypes.cast(ptr, ctypes.POINTER(ctypes.c_ubyte))
    return [buf[y * stride + x] for y in range(0, HEIGHT, STEP) for x in range(0, WIDTH, STEP)]


def run(mode, frames):
    import vapoursynth as vs

    core = vs.core
    core.std.LoadPlugin(path=PLUGIN)
    up = getattr(core.std, "GPU" + "Upload", None) or getattr(core.std, "GPU" + "UpLoad")

    decoded = decode(frames)
    src = make_source(core, vs, decoded)
    if mode == "gpu":
        src = up(src)

    resident = 2 if mode == "gpu" else 1
    t0 = time.perf_counter()
    node = core.vdlssg.FrameGen(src, multi=2, resident=resident, gpu=0, log=0)
    # The GPU path hands back device frames, which cannot be read without a download; that download
    # is the comparison's own cost and is not part of the per-frame figure above.
    node_cpu = core.std.GPUDownload(node) if mode == "gpu" else node
    first = node_cpu.get_frame(0)
    t_first = (time.perf_counter() - t0) * 1000.0
    t0 = time.perf_counter()
    rest = [node_cpu.get_frame(n) for n in range(1, frames * 2)]
    t_rest = (time.perf_counter() - t0) * 1000.0 / (frames * 2 - 1)

    print("%s path: first frame %.1f ms (stage create + first evaluation), then %.2f ms/frame"
          % (mode, t_first, t_rest))
    probe = samples(first)
    print("%s path: source mean luma frame 0 %.1f, output mean luma frame 0 %.1f"
          % (mode, sum(decoded[0][0]) / len(decoded[0][0]), sum(probe) / len(probe)))

    out = os.path.join(TMP, "vdlssg-real-%s.txt" % mode)
    with open(out, "w") as handle:
        for idx, frame in enumerate([first] + rest):
            handle.write("%d %s\n" % (idx, " ".join(str(v) for v in samples(frame))))
    print("%s path: %d frames of samples -> %s" % (mode, 1 + len(rest), out))

    del node, node_cpu, src, first, rest
    core.clear_cache()
    sys.stdout.flush()
    return 0


def compare():
    def load(mode):
        path = os.path.join(TMP, "vdlssg-real-%s.txt" % mode)
        rows = {}
        with open(path) as handle:
            for line in handle:
                parts = line.split()
                rows[int(parts[0])] = [int(v) for v in parts[1:]]
        return rows

    cpu, gpu = load("cpu"), load("gpu")
    if sorted(cpu) != sorted(gpu):
        print("FAIL: different frame counts %d vs %d" % (len(cpu), len(gpu)))
        return 1
    # Even slots are the source frames passed through and must match bit for bit; odd slots are the
    # engine's own interpolation, where the CPU path runs float (RGBA16F) and the GPU path packs
    # 10-bit RGB, so a few edge pixels may land one or more levels apart.
    src_worst, interp_worst, interp_over_two = 0, 0, 0
    for idx in sorted(cpu):
        diff = [abs(a - b) for a, b in zip(cpu[idx], gpu[idx])]
        if idx % 2 == 0:
            src_worst = max(src_worst, max(diff))
        else:
            interp_worst = max(interp_worst, max(diff))
            interp_over_two += sum(1 for d in diff if d > 2)
    samples_per_frame = len(cpu[0])
    print("frames compared: %d, samples per frame: %d" % (len(cpu), samples_per_frame))
    print("source frames      max |cpu-gpu| luma: %d (must be 0)" % src_worst)
    print("interpolated frames max |cpu-gpu| luma: %d, samples over 2: %d of %d"
          % (interp_worst, interp_over_two, samples_per_frame * (len(cpu) // 2)))
    ok = src_worst == 0 and interp_worst <= 8
    print("PASS" if ok else "FAIL: paths disagree beyond the packing tolerance")
    return 0 if ok else 1


if __name__ == "__main__":
    if len(sys.argv) < 2:
        print(__doc__)
        sys.exit(2)
    if sys.argv[1] == "compare":
        sys.exit(compare())
    count = int(sys.argv[2]) if len(sys.argv) > 2 else 16
    sys.exit(run(sys.argv[1], count))
