# 静态背景 + 小方块逐帧右移的合成片段，用于跨路径像素比对：
# 背景逐像素固定（含强色度图案），帧与帧只在 96x96 的小方块位置不同，
# 因此"捕获时差一帧"只影响那一小块，大面积的像素差就只能是传输错误。
# VVFG_MODE: resident2（全驻留）| dl（resident2 + GPUDownload）| resident1（CPU 路径）
import os
import vapoursynth as vs

core = vs.core

W, H, N = 1920, 816, 90
base = core.std.BlankClip(width=W, height=H, format=vs.YUV420P10,
                          length=N, fpsnum=30, fpsden=1)
# 位置相关图案：Y 斜纹、U 纵向渐变、V 双向斜纹（10 bit 样本）
bg = core.std.Expr(base, [
    "x 5 * y 3 * + 1023 %",
    "y 7 * 1023 %",
    "x 11 * y 13 * + 1023 %",
])
# 小方块：一个高色度、低亮度的 96x96 区域
patch = core.std.BlankClip(width=96, height=96, format=vs.YUV420P10,
                           length=1, color=[900, 300, 700])

frames = [core.std.Overlay(bg[i], patch, x=i * 8, y=120) for i in range(N)]
clip = core.std.Interleave(frames)

up = getattr(core.std, "GPU" + "Upload")
mode = os.environ.get("VVFG_MODE", "resident2")
if mode == "resident1":
    src = clip
    resident = 1
else:
    src = up(clip)
    resident = 2

_kw = dict(multi=2, log=1, resident=resident)
_proxy = os.environ.get("VVFG_PROXY_DIR")
if _proxy:
    _kw["proxy_dir"] = _proxy
out = core.vvfg.FrameGen(src, **_kw)
if mode == "dl":
    out = core.std.GPUDownload(out)
out.set_output()
