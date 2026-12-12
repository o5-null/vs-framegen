import sys
sys.path.insert(0, r'E:\code\dlssg-vfi\k7sfunc\src')
import vapoursynth as vs
from k7sfunc._internal import core
c = core.std.BlankClip(width=64, height=64, format=vs.YUV420P10, length=3)
print('blank props:', dict(c.get_frame(0).props))

# 各种 matrix_s 试一遍
for ms in ('709', '470bg', '2020ncl', 'unspec', 'rgb'):
    try:
        out = core.resize.Bilinear(clip=c, format=vs.RGBS, matrix_s=ms).get_frame(0)
        print(f'ms={ms} -> ok {out.format.name}')
    except Exception as e:
        print(f'ms={ms} -> FAIL {e}')
print('---')
# 不给 matrix_s
try:
    out = core.resize.Bilinear(clip=c, format=vs.RGBS).get_frame(0)
    print('no ms -> ok', out.format.name, {k:v for k,v in out.props.items() if k.startswith('_')})
except Exception as e:
    print('no ms -> FAIL', e)

# 给 matrix_in_s 而不是 matrix_s
for ms in ('709', '470bg'):
    try:
        out = core.resize.Bilinear(clip=c, format=vs.RGBS, matrix_in_s=ms).get_frame(0)
        print(f'in_s={ms} -> ok {out.format.name} props={ {k:v for k,v in out.props.items() if k.startswith("_")} }')
    except Exception as e:
        print(f'in_s={ms} -> FAIL {e}')
