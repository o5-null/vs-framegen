"""验证 _strip_color 是否真把 _Matrix 从帧 props 里去掉。"""
import sys
sys.path.insert(0, r'E:\code\dlssg-vfi\k7sfunc\src')
import vapoursynth as vs
from k7sfunc._internal import core, _strip_color

c = core.std.BlankClip(width=64, height=64, format=vs.YUV420P10, length=3)

def stamp(n, f):
    f2 = f.copy()
    f2.props['_Matrix'] = 1
    f2.props['_Primaries'] = 1
    f2.props['_Transfer'] = 1
    return f2
c = core.std.ModifyFrame(c, c, stamp)
print('before:', dict(c.get_frame(0).props))
s = _strip_color(c)
p = dict(s.get_frame(0).props)
print('after :', {k: v for k, v in p.items() if k.startswith('_')})

# 不经 ModifyFrame：直接在 resize 前去 props
try:
    out = core.resize.Bilinear(clip=s, format=vs.RGBS, matrix_s='709').get_frame(0)
    print('resize ok fmt=', out.format.name, 'props=', {k: v for k, v in out.props.items() if k.startswith('_')})
except Exception as e:
    print('resize FAIL', e)

# 对照：不剥
try:
    out = core.resize.Bilinear(clip=c, format=vs.RGBS, matrix_s='709')
    print('resize raw ok fmt=', out.get_frame(0).format.name)
except Exception as e:
    print('resize raw FAIL', e)
