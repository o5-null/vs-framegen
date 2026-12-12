import sys
sys.path.insert(0, r'E:\code\dlssg-vfi\k7sfunc\src')
import vapoursynth as vs
from k7sfunc._internal import core
c = core.std.BlankClip(width=64, height=64, format=vs.YUV420P10, length=3)
def stamp(n, f):
    f2 = f.copy()
    for k, v in (('_Matrix', 1), ('_Primaries', 1), ('_Transfer', 1), ('_ColorSpace', 1)):
        f2.props[k] = v
    return f2
c2 = core.std.ModifyFrame(c, c, stamp)
print('props with matrix:', {k:v for k,v in c2.get_frame(0).props.items() if k.startswith('_')})

# 带属性 + in_s
for ms in ('709', '2020ncl'):
    try:
        out = core.resize.Bilinear(clip=c2, format=vs.RGBS, matrix_in_s=ms).get_frame(0)
        print(f'props+in_s={ms} -> ok {out.format.name} {out.props.get("_Matrix")}')
    except Exception as e:
        print(f'props+in_s={ms} -> FAIL {e}')

# 输出 RGBS -> YUV420P10：这时 matrix_s 才是对的
r = core.std.BlankClip(width=64, height=64, format=vs.RGBS, length=3)
def stamp_rgb(n, f):
    f2 = f.copy()
    f2.props['_Matrix'] = 1
    return f2
r = core.std.ModifyFrame(r, r, stamp_rgb)
for kw in ('matrix_s', 'matrix_in_s'):
    try:
        out = core.resize.Bilinear(clip=r, format=vs.YUV420P10, **{kw: '709'}).get_frame(0)
        print(f'rgb->yuv {kw} -> ok {out.format.name}')
    except Exception as e:
        print(f'rgb->yuv {kw} -> FAIL {e}')
