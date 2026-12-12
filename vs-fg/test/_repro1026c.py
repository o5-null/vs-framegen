"""端到端：非法 YUV 帧 → _resize_rgbs 是否可用，再转回 YUV420P10。"""
import sys
sys.path.insert(0, r'E:\code\dlssg-vfi\k7sfunc\src')
import vapoursynth as vs
from k7sfunc._internal import core, _resize_rgbs, _strip_color, _framegen_matrix_s

# 关键路径：mpv 硬解帧常带 _ColorSpace=1/_Matrix=1
for fmt, name in ((vs.YUV420P10, 'yuv420p10'), (vs.YUV420P8, 'yuv420p8')):
    base = core.std.BlankClip(width=64, height=64, format=fmt, length=3)
    def stamp(n, f):
        g = f.copy()
        g.props['_Matrix'] = 1
        g.props['_ColorSpace'] = 1
        g.props['_Primaries'] = 1
        g.props['_Transfer'] = 1
        return g
    dirty = core.std.ModifyFrame(base, base, stamp)
    try:
        rgb = _resize_rgbs(dirty)
        f0 = rgb.get_frame(0)
        print(f'{name}: YUV->RGBS ok fmt={f0.format.name} props={ {k:v for k,v in f0.props.items() if k.startswith("_")} }')
        # 回转（模拟插件输出 -> YUV420P10）
        yuv = core.resize.Bilinear(_strip_color(rgb), format=vs.YUV420P10,
                                   matrix_s=_framegen_matrix_s(dirty))
        f1 = yuv.get_frame(0)
        print(f'{name}: RGBS->YUV420P10 ok fmt={f1.format.name}')
    except Exception as e:
        print(f'{name}: FAIL {e}')

# 未标记源（无属性）
plain = core.std.BlankClip(width=64, height=64, format=vs.YUV420P10, length=3)
rgb = _resize_rgbs(plain)
print('plain: ok', rgb.get_frame(0).format.name, 'input matrix_s =', _framegen_matrix_s(plain))
