# ANR smoke: 1080p source through anr (Apex Neural Rendering).
# Run:  vspipe -p test\VSFG_ANR.vpy NUL
# Proxy dir: VANR_PROXY_DIR (default bin\anr).
import os

import vapoursynth as vs

core = vs.core

MULTI = int(os.environ.get("ANR_MULTI", "4"))   # ANR supports 2..6


def find_pkg():
    """包根 = 含 bin\\vanr.dll 的那一层。"""
    starts = [os.getcwd()]
    try:
        starts.append(os.path.dirname(os.path.abspath(__file__)))
    except NameError:
        pass
    for start in starts:
        d = start
        for _ in range(4):
            if os.path.exists(os.path.join(d, "bin", "vanr.dll")):
                return d
            d = os.path.dirname(d)
    return os.environ.get("VDLSSG_PKG", r"E:\code\dlssg-vfi\vs-fg")


PKG = find_pkg()
core.std.LoadPlugin(path=os.path.join(PKG, "bin", "vanr.dll"))

SRC = os.environ.get("VDLSSG_SRC", r"E:\code\dlssg-vfi\media\sintel_trailer_1080p.mp4")
PROXY = os.environ.get("VANR_PROXY_DIR") or os.path.join(PKG, "bin", "anr")

src = core.ffms2.Source(SRC)
src = core.resize.Bicubic(src, format=vs.RGBS, matrix_in_s="709")
src = core.std.Trim(src, 90, 113)   # 24 source frames -> 24*MULTI output frames

out = core.vanr.FrameGen(
    src,
    multi=MULTI,
    proxy_dir=PROXY,
    log=1,
)
out.set_output()
