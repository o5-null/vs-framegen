# 在两张同尺寸截图上搜索最佳整像素位移，判断差异是"空间错位"还是"内容不同"。
import sys
import os

sys.path.insert(0, r"E:\code\dlssg-vfi\work\vk-interop")
from pngdiff import load

D = r"E:\code\dlssg-vfi\work\vk-interop\results\vvfg-interop"


def compare(a, b, max_shift=40, step=4):
    w, h, bpp, A = load(os.path.join(D, a))
    w2, h2, bpp2, B = load(os.path.join(D, b))
    assert (w, h, bpp) == (w2, h2, bpp2)
    st = w * bpp
    ch = 3 if bpp in (3, 4) else 6  # 参与比较的通道字节数（跳过 alpha）

    def diff(sx, sy):
        tot = n = 0
        mx = 0
        for y in range(max(0, sy), min(h, h + sy), step):
            for x in range(max(0, sx), min(w, w + sx), step):
                ia = y * st + x * bpp
                ib = (y - sy) * st + (x - sx) * bpp
                for c in range(ch):
                    aa = abs(A[ia + c] - B[ib + c])
                    if aa > mx:
                        mx = aa
                    tot += aa
                    n += 1
        return (mx, tot / max(n, 1))

    best = None
    for sy in range(-max_shift, max_shift + 1):
        mx, mean = diff(0, sy)
        if best is None or mean < best[2]:
            best = (0, sy, mean, mx)
    sy = best[1]
    best2 = None
    for sx in range(-8, 9):
        mx, mean = diff(sx, sy)
        if best2 is None or mean < best2[2]:
            best2 = (sx, sy, mean, mx)
    print(f"{a} vs {b}")
    print(f"  same-pos     max={diff(0,0)[0]:3d} mean={diff(0,0)[1]:7.3f}")
    print(f"  best shift   sx={best2[0]:3d} sy={best2[1]:3d} max={best2[3]:3d} mean={best2[2]:7.3f}")


if __name__ == "__main__":
    compare(sys.argv[1], sys.argv[2])
