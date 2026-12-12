"""YUV→RGBS 与 RGBS→YUV 两条路径都不许报 1026（回归：mpv 硬解帧带 _Matrix）。"""
import sys
sys.path.insert(0, r'E:\code\dlssg-vfi\k7sfunc\src')
import vapoursynth as vs
from k7sfunc._internal import core, _resize_rgbs, _strip_color, _framegen_matrix_s

def stamp(clip, keys):
    def _s(n, f):
        g = f.copy()
        for k, v in keys.items():
            g.props[k] = v
        return g
    return core.std.ModifyFrame(clip, clip, _s)

bad = 0
for fmt, name in ((vs.YUV420P8, 'yuv420p8'), (vs.YUV420P10, 'yuv420p10')):
    for matrix in (1, 2):
        base = core.std.BlankClip(width=96, height=64, format=fmt, length=3)
        dirty = stamp(base, {'_Matrix': matrix, '_ColorSpace': matrix,
                             '_Primaries': 1, '_Transfer': 1})
        try:
            rgb = _resize_rgbs(dirty).get_frame(0)
            yuv = core.resize.Bilinear(_strip_color(_resize_rgbs(dirty)),
                                       format=vs.YUV420P10,
                                       matrix_s=_framegen_matrix_s(dirty)).get_frame(0)
            ok = rgb.format.name == 'RGBS' and yuv.format.name == 'YUV420P10'
            print(('ok   ' if ok else 'FAIL ') + f'{name} _Matrix={matrix}: {rgb.format.name} -> {yuv.format.name}')
            bad += 0 if ok else 1
        except Exception as exc:
            print(f'FAIL {name} _Matrix={matrix}: {exc}')
            bad += 1

# 未标记源仍要能转
plain = core.std.BlankClip(width=96, height=64, format=vs.YUV420P10, length=2)
try:
    _resize_rgbs(plain).get_frame(0)
    print('ok   plain yuv420p10 -> RGBS')
except Exception as exc:
    print('FAIL plain:', exc)
    bad += 1
sys.exit(1 if bad else 0)
