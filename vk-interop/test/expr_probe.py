import vapoursynth as vs
core = vs.core
src = core.std.BlankClip(width=320, height=180, length=4, format=vs.YUV420P8, color=[80, 128, 128])
for expr in ("x 3 * N + 255 %", "X 3 * N + 255 %", "x 3 * n + 255 %"):
    try:
        c = core.std.Expr([src], [expr])
        f = c.get_frame(2)
        print("OK  ", expr, "->", f[0][0, 0])
    except Exception as e:
        print("FAIL", expr, "->", e)
