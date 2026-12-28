# LSFG smoke: 1080p source through lsfg (Lossless Scaling engine pack, user supplied).
# Run:  vspipe -p test\VSFG_LSFG.vpy NUL
# Proxy dir: VLSFG_PROXY (default Steam Lossless Scaling install; bin\lsfg holds only lsfg-vk.dll here).
import os

import vapoursynth as vs

core = vs.core

MULTI = int(os.environ.get("LSFG_MULTI", "2"))
DEFAULT_PROXY = r"D:\SteamLibrary\steamapps\common\Lossless Scaling"


def find_pkg():
    """包根 = 含 bin\\vlsfg.dll 的那一层。"""
    starts = [os.getcwd()]
    try:
        starts.append(os.path.dirname(os.path.abspath(__file__)))
    except NameError:
        pass
    for start in starts:
        d = start
        for _ in range(4):
            if os.path.exists(os.path.join(d, "bin", "vlsfg.dll")):
                return d
            d = os.path.dirname(d)
    return os.environ.get("VDLSSG_PKG", r"E:\code\dlssg-vfi\vs-fg")


PKG = find_pkg()
core.std.LoadPlugin(path=os.path.join(PKG, "bin", "vlsfg.dll"))

SRC = os.environ.get("VDLSSG_SRC", r"E:\code\dlssg-vfi\media\sintel_trailer_1080p.mp4")
PROXY = os.environ.get("VLSFG_PROXY", "").strip() or DEFAULT_PROXY
if not os.path.isdir(PROXY):
    raise SystemExit("lsfg proxy dir not found: %s (set VLSFG_PROXY)" % PROXY)

src = core.ffms2.Source(SRC)
src = core.resize.Bicubic(src, format=vs.RGBS, matrix_in_s="709")
src = core.std.Trim(src, 90, 93)   # 4 source frames -> 4*MULTI output frames

out = core.vlsfg.FrameGen(
    src,
    multi=MULTI,
    proxy_dir=PROXY,
    log=1,
)
out.set_output()
