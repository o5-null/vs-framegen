#!/usr/bin/env python
"""最小 PNG 解码 + 对比（支持 8/16bit、RGB/RGBA、非隔行——mpv 截图就是这些规格）。

判断截图是"错位/翻转"还是"完全不同"：
  - 同序、上下翻转的平均差
  - 行均值互相关的最佳纵向位移（错位几行会在这里显形）
"""
import sys, zlib, struct

def load(path):
    data = open(path, "rb").read()
    assert data[:8] == b"\x89PNG\r\n\x1a\n"
    pos, idat = 8, b""
    while pos < len(data):
        ln, typ = struct.unpack(">I4s", data[pos:pos+8])
        body = data[pos+8:pos+8+ln]
        if typ == b"IHDR":
            w, h, bd, ct, comp, filt, inter = struct.unpack(">IIBBBBB", body)
            assert bd in (8, 16) and inter == 0 and ct in (2, 6), (bd, ct, inter)
            bpp = (3 if ct == 2 else 4) * (bd // 8)
        elif typ == b"IDAT":
            idat += body
        elif typ == b"IEND":
            break
        pos += 12 + ln
    raw = zlib.decompress(idat)
    stride = w * bpp
    out = bytearray(h * stride)
    prev = bytearray(stride)
    p = 0
    for y in range(h):
        f = raw[p]; p += 1
        line = bytearray(raw[p:p+stride]); p += stride
        if f == 1:
            for i in range(bpp, stride):
                line[i] = (line[i] + line[i-bpp]) & 255
        elif f == 2:
            for i in range(stride):
                line[i] = (line[i] + prev[i]) & 255
        elif f == 3:
            for i in range(stride):
                a = line[i-bpp] if i >= bpp else 0
                line[i] = (line[i] + ((a + prev[i]) >> 1)) & 255
        elif f == 4:
            for i in range(stride):
                a = line[i-bpp] if i >= bpp else 0
                b = prev[i]
                c = prev[i-bpp] if i >= bpp else 0
                pa, pb, pc = abs(b-c), abs(a-c), abs(a+b-2*c)
                pr = a if (pa <= pb and pa <= pc) else (b if pb <= pc else c)
                line[i] = (line[i] + pr) & 255
        out[y*stride:(y+1)*stride] = line
        prev = line
    return w, h, bpp, out

def mean_abs_diff(w, h, bpp, a, b, flip=False):
    stride = w * bpp
    tot = n = 0
    for y in range(0, h, 4):
        ra = a[y*stride:(y+1)*stride]
        ry = h - 1 - y if flip else y
        rb = b[ry*stride:(ry+1)*stride]
        for i in range(0, stride, 17):   # 采样，够判断性质
            tot += abs(ra[i] - rb[i]); n += 1
    return tot / max(n, 1)

def row_means(w, h, bpp, buf):
    stride = w * bpp
    return [sum(buf[y*stride:(y+1)*stride]) / stride for y in range(h)]

def main():
    w, h, bpp, A = load(sys.argv[1])
    w2, h2, bpp2, B = load(sys.argv[2])
    assert (w, h) == (w2, h2), ((w, h), (w2, h2))
    print(f"size={w}x{h} bpp={bpp}/{bpp2}")
    print(f"mean|diff| same-order = {mean_abs_diff(w, h, bpp, A, B):.2f}")
    print(f"mean|diff| flipped    = {mean_abs_diff(w, h, bpp, A, B, True):.2f}")
    ma, mb = row_means(w, h, bpp, A), row_means(w, h, bpp, B)
    best = None
    for d in range(-32, 33):
        num = den1 = den2 = 0.0
        for y in range(h):
            yy = y + d
            if 0 <= yy < h:
                num += ma[y]*mb[yy]; den1 += ma[y]**2; den2 += mb[yy]**2
        c = num / ((den1**0.5 * den2**0.5) or 1)
        if best is None or c > best[1]:
            best = (d, c)
    print(f"best row-profile shift = {best[0]} rows (corr {best[1]:.4f})")

if __name__ == "__main__":
    main()
