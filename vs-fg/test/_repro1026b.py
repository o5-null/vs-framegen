"""复现 1026 的另一种可能：ModifyFrame 给 YUV 帧写 _Matrix，再转 RGBS。"""
import sys
sys.path.insert(0, r'E:\code\dlssg-vfi\k7sfunc\src')
import vapoursynth as vs
from k7sfunc._internal import core
from k7sfunc.mod_vpy import color_carrier

# 源帧已带 _Matrix=1（模拟 mpv 给的首帧），color_carrier 会把它钉到每一帧
c = core.std.BlankClip(width=64, height=64, format=vs.YUV420P10, length=3)

def stamp(n, f):
    f2 = f.copy()
    f2.props['_Matrix'] = 1
    f2.props['_Primaries'] = 1
    f2.props['_Transfer'] = 1
    return f2
c = core.std.ModifyFrame(c, c, stamp)

for mode in ('carrier', 'plain'):
    clip = color_carrier(c, gpu=False) if mode == 'carrier' else c
    try:
        out = core.resize.Bilinear(clip=clip, format=vs.RGBS, matrix_s='709').get_frame(0)
        print(f'{mode}: ok fmt={out.format.name} props_matrix={out.props.get("_Matrix")}')
    except Exception as e:
        print(f'{mode}: FAIL {e}')

# 反向检查：RGBS 帧上挂了 _Matrix 会怎样（插件输出帧带属性时）
r = core.std.BlankClip(width=64, height=64, format=vs.RGBS, length=3)
def stamp_rgb(n, f):
    f2 = f.copy()
    f2.props['_Matrix'] = 1
    return f2
r = core.std.ModifyFrame(r, r, stamp_rgb)
try:
    r.get_frame(0)
    print('rgb with _Matrix=1: frame ok (no validation at get_frame)')
    out = core.resize.Bilinear(clip=r, format=vs.YUV420P10, matrix_s='709').get_frame(0)
    print(f'rgb(_Matrix=1) -> yuv420p10: ok fmt={out.format.name}')
except Exception as e:
    print(f'rgb(_Matrix=1) -> yuv420p10: FAIL {e}')
