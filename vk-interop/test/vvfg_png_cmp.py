# 两张 PNG 的全像素绝对差统计（用于 GPU 零拷贝 vs CPU 参考的截图比对）。
import sys

sys.path.insert(0, r"E:\code\dlssg-vfi\work\vk-interop")
from pngdiff import load


def main(a, b):
    w, h, bpp, A = load(a)
    w2, h2, bpp2, B = load(b)
    assert (w, h, bpp) == (w2, h2, bpp2), ((w, h, bpp), (w2, h2, bpp2))
    px = bpp // 3  # 8bit: 3=RGB, 4=RGBA(最后 1 字节 alpha，不参与比较)
    assert px in (1, 2) and bpp in (3, 4, 6, 8), (bpp,)
    mx = 0
    tot = 0
    n = 0
    hist = [0] * 8  # 0,1,2,3,4-7,8-15,16-63,>=64
    total = 0
    for i in range(0, len(A), bpp):
        for c in range(px * 3):
            d = abs(A[i + c] - B[i + c])
            total += 1
            if d > mx:
                mx = d
            if d:
                tot += d
                n += 1
                if d < 4:
                    hist[d] += 1
                elif d < 8:
                    hist[4] += 1
                elif d < 16:
                    hist[5] += 1
                elif d < 64:
                    hist[6] += 1
                else:
                    hist[7] += 1
    print(f"size={w}x{h} bpp={bpp} samples={total}")
    print(f"max|diff|={mx} mean|diff|(all)={tot / total:.4f} differing={n} ({100.0 * n / total:.3f}%)")
    print(f"hist 1..3={hist[1] + hist[2] + hist[3]} 4-7={hist[4]} 8-15={hist[5]} "
          f"16-63={hist[6]} >=64={hist[7]}")


if __name__ == "__main__":
    main(sys.argv[1], sys.argv[2])
