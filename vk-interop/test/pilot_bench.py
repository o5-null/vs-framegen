import time
import vapoursynth as vs
core = vs.core
core.std.LoadPlugin(r"E:/code/dlssg-vfi/vs-dlssg/bin/vsgpucopy.dll")

def run(w, h, frames=30):
    src = core.std.BlankClip(width=w, height=h, length=frames, format=vs.YUV420P8, color=[80, 128, 128])
    gpu = core.std.GPUUpload(src)
    bur = core.std.BoxBlur(gpu, hradius=6, hpasses=2, vradius=6, vpasses=2)
    cp = core.vsgpucopy.Copy(bur)
    out = {}
    for name, clip in (("copy", core.std.GPUDownload(cp)), ("ref", core.std.GPUDownload(bur))):
        clip.get_frame(0)  # 预热：设备/导入/分配一次
        t0 = time.perf_counter()
        for n in range(frames):
            clip.get_frame(n)
        out[name] = (time.perf_counter() - t0) * 1000 / frames
    f = core.std.GPUDownload(cp).get_frame(1)
    r = core.std.GPUDownload(bur).get_frame(1)
    same = all(bytes(f[p]) == bytes(r[p]) for p in range(3))
    print(f"{w}x{h}: copy {out['copy']:.2f} ms/frame, ref {out['ref']:.2f} ms/frame, "
          f"delta {out['copy']-out['ref']:.2f} ms, bytes match {same}")

run(1280, 720)
run(1920, 1080)
