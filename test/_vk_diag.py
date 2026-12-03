import sys, os
from PIL import Image
ROOT = r"E:\code\dlssg-vfi"
sys.path.insert(0, os.path.join(ROOT, "bench", "src"))
import vapoursynth as vs
core = vs.core
core.std.LoadPlugin(path=os.path.join(ROOT, "vs-dlssg", "bin", "vanrvk.dll"))
from common import RESOLUTIONS
RES_MAP = {name: (w, h) for w, h, name in RESOLUTIONS}
w, h = RES_MAP["1080p"]
frames = 3
src_dir = os.path.join(ROOT, "测试数据", "results", "anr_speed_frames")
os.makedirs(src_dir, exist_ok=True)
SRC_PNG = os.path.join(ROOT, "测试数据", "1080p")
names = sorted(n for n in os.listdir(SRC_PNG) if n.lower().endswith(".png"))[:frames]
for i, n in enumerate(names):
    img = Image.open(os.path.join(SRC_PNG, n)).convert("RGB")
    if img.size != (w, h):
        img = img.resize((w, h), Image.BILINEAR)
    img.save(os.path.join(src_dir, "src_%05d.png" % i))
pattern = os.path.join(src_dir, "src_%05d.png")
src = core.imwri.Read(pattern)
src = core.resize.Point(src, format=vs.RGBS)
src = core.std.AssumeFPS(src, fpsnum=30, fpsden=1)
mv = core.std.BlankClip(width=w, height=h, format=vs.RGBS, length=frames, fpsnum=30, fpsden=1)
mv = core.std.Expr(mv, expr=["-8.0", "0.0", "0.0"])
for name, clip in (("src", src), ("mv", mv)):
    print(name, "w", clip.width, "h", clip.height, "frames", clip.num_frames,
          "fps", clip.fps_num, clip.fps_den, "fmt", clip.format)
print("try pipeline")
import time
out = core.vanrvk.FrameGen(src, mv=mv, multi=2, scene_threshold=0.0, duplicate_threshold=0.0, log=1)
print("nout", out.num_frames)
for i in range(out.num_frames):
    t0 = time.perf_counter()
    f = out.get_frame(i)
    print("frame", i, "%.2f ms" % ((time.perf_counter() - t0) * 1000.0))
print("done")
