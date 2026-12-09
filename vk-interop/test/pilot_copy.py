import time
import vapoursynth as vs
core = vs.core
core.std.LoadPlugin(r"E:/code/dlssg-vfi/vs-dlssg/bin/vsgpucopy.dll")

src = core.std.BlankClip(width=1920, height=1080, length=8, format=vs.YUV420P8, color=[80, 128, 128])
gpu = core.std.GPUUpload(src)
bur = core.std.BoxBlur(gpu, hradius=6, hpasses=2, vradius=6, vpasses=2)
cp = core.vsgpucopy.Copy(bur)

dl_cp = core.std.GPUDownload(cp)
dl_ref = core.std.GPUDownload(bur)

# 正确性：平面逐个采样对比
f = dl_cp.get_frame(0)
r = dl_ref.get_frame(0)
ok = True
for p in range(3):
    a, b = bytes(f[p]), bytes(r[p])
    if a != b:
        ok = False
        print(f"plane{p} differs (len {len(a)} vs {len(b)})")
print("plane bytes match:", ok, "luma sample:", f[0][0, 0], "ref:", r[0][0, 0])

# 性能：copy 链 vs 纯 GPU 链，各 8 帧
for name, clip in (("copy", dl_cp), ("ref", dl_ref)):
    t0 = time.perf_counter()
    for n in range(8):
        clip.get_frame(n)
    dt = (time.perf_counter() - t0) * 1000 / 8
    print(f"{name}: {dt:.2f} ms/frame (含 GPU 管线与下载)")
