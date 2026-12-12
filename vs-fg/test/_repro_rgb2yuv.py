import sys
sys.path.insert(0, r'E:\code\dlssg-vfi\k7sfunc\src')
import vapoursynth as vs
from k7sfunc._internal import core
r = core.std.BlankClip(width=64, height=64, format=vs.RGBS, length=3)
def stamp_rgb(n, f):
    g = f.copy()
    g.props['_Matrix'] = 1
    g.props['_Primaries'] = 1
    g.props['_Transfer'] = 1
    return g

r = core.std.ModifyFrame(r, r, stamp_rgb)
print('rgb props:', {k: v for k, v in r.get_frame(0).props.items() if k.startswith('_')})

# 不剥属性
for kw in ({'matrix_s': '709'}, {'matrix_in_s': '709'},
           {'matrix_s': '709', 'transfer_s': '709', 'primaries_s': '709'}):
    try:
        out = core.resize.Bilinear(clip=r, format=vs.YUV420P10, **kw).get_frame(0)
        print(f'dirty {kw} -> ok {out.format.name}')
    except Exception as e:
        print(f'dirty {kw} -> FAIL {e}')

# 剥属性后再转
def strip(n, f):
    g = f.copy()
    for k in ('_Matrix', '_Primaries', '_Transfer', '_ChromaLocation', '_ColorRange', '_Range'):
        if k in g.props:
            del g.props[k]
    return g
s = core.std.ModifyFrame(r, r, strip)
print('stripped props:', {k: v for k, v in s.get_frame(0).props.items() if k.startswith('_')})
for kw in ({'matrix_s': '709'}, {'matrix_in_s': '709'}, {'matrix_s': '709', 'transfer_s': '709', 'primaries_s': '709'}):
    try:
        out = core.resize.Bilinear(clip=s, format=vs.YUV420P10, **kw).get_frame(0)
        print(f'clean {kw} -> ok {out.format.name}')
    except Exception as e:
        print(f'clean {kw} -> FAIL {e}')
