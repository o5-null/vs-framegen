"""4K GPU upload/download/roundtrip cost: GPUUpload -> (BoxBlur) -> GPUDownload.

Splits the VS Vulkan side cost that sits around the frame generator:
  src          : CPU source (decode-free; frames from perf_ab, host memory)
  upload       : GPUUpload(src)                       -- host -> Vulkan GPU plane
  download     : upload.std.GPUDownload()                      -- upload then GPU -> host
  roundtrip    : same as download (pure transfer round trip)
  blur1/blur1d : upload -> std.BoxBlur -> (GPUDownload)
  engine       : upload -> engine FrameGen(resident=2) -> GPUDownload  (run separately)

Usage: python gpu_xfer_4k.py [W] [H] [N] [clip] [start]
"""
import os
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import perf_ab  # noqa: E402
import vapoursynth as vs  # noqa: E402

W = int(sys.argv[1]) if len(sys.argv) > 1 else 3840
H = int(sys.argv[2]) if len(sys.argv) > 2 else 2160
N = int(sys.argv[3]) if len(sys.argv) > 3 else 12
CLIP = sys.argv[4] if len(sys.argv) > 4 else (
    r"E:/code/dlssg-vfi/测试数据/media/codec/2160p_vp9_yuv420p_8bit_sdr_189s_mtx_vp9_2160p.mkv")
START = float(sys.argv[5]) if len(sys.argv) > 5 else 10.0

core = vs.core
frames = perf_ab.decode(CLIP, W, H, START, N)
src = perf_ab.make_source(core, vs, frames, W, H)
print("device:", core.vulkan_device_info["name"])

upload = getattr(core.std, "GPU" + "Upload")(src)
download = getattr(core.std, "GPU" + "Download")(upload)
blurred = core.std.BoxBlur(upload, hradius=8, hpasses=2)
blur_dl = core.std.GPUDownload(blurred)


def bench(name, node, warm=2, loop=1):
    node.get_frame(0)
    for i in range(1, warm):
        node.get_frame(i % N)
    times = []
    for i in range(warm, N):
        t0 = time.perf_counter()
        for _ in range(loop):
            node.get_frame(i)
        times.append((time.perf_counter() - t0) * 1000.0 / loop)
    times_ms = sorted(times)
    med = times_ms[len(times_ms) // 2]
    print("%-12s mean %6.2f  median %6.2f  min %6.2f  max %6.2f  ms/frame  (%d frames)"
          % (name, sum(times) / len(times), med, times_ms[0], times_ms[-1], len(times)))
    return sum(times) / len(times)


t_src = bench("src(cpu)", src)
t_up = bench("upload", upload)
t_dl = bench("upload+dl", download)
t_bl = bench("blur1", blurred)
t_bd = bench("blur1+dl", blur_dl)
print("derived: upload-only ~ %.2f ms, download-only ~ %.2f ms, blur-only ~ %.2f ms"
      % (t_up - t_src, t_dl - t_up, t_bl - t_up))
sys.stdout.flush()
os._exit(0)
