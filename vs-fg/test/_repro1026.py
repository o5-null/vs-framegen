"""最小复现：初始 YUV clip 带 _Matrix → Bilinear(matrix_s=709) → RGBS 是否报 1026。"""
import sys, os
sys.path.insert(0, r'E:\code\dlssg-vfi\k7sfunc\src')
import vapoursynth as vs
from k7sfunc._internal import core, _resize_rgbs, _framegen_matrix_s

def make(yuv_fmt, prop_matrix):
    c = core.std.BlankClip(width=64, height=64, format=yuv_fmt, length=3)
    def stamp(n, f, prop=prop_matrix):
        f2 = f.copy()
        f2.props['_Matrix'] = prop
        f2.props['_Primaries'] = 1
        f2.props['_Transfer'] = 1
        return f2
    return core.std.ModifyFrame(c, c, stamp)

for fmt, name in [(vs.YUV420P10, 'yuv420p10'), (vs.YUV420P8, 'yuv420p8'), (vs.YUV420P16, 'yuv420p16')]:
    for m in (1, 2, 0):
        clip = make(fmt, m)
        try:
            r = _resize_rgbs(clip)
            out = r.get_frame(0)
            print(f'{name} _Matrix={m} -> RGBS ok  fmt={out.format.name} '
                  f'props_matrix={out.props.get("_Matrix")} matrix_s={_framegen_matrix_s(clip)}')
        except Exception as e:
            print(f'{name} _Matrix={m} -> FAIL {type(e).__name__}: {e}')
