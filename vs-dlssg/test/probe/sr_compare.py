"""SR 探针的 sr_out.bin 与源帧的对比图：左=双线性，右=DLSS SR，下面是 4x 局部放大。"""
import struct
import sys

import numpy as np

from sr_png import write_png


def read_last_frame(seq_path):
    raw = open(seq_path, "rb").read()
    assert raw[:8] == b"SRSEQ001"
    n, w, h, ow, oh = struct.unpack_from("<5I", raw, 8)
    off = 8 + 20
    last = 0
    for _ in range(n):
        ln = struct.unpack_from("<I", raw, off)[0]
        off += 4
        last = off
        off += ln
    c = np.frombuffer(raw, dtype=np.float16, count=w * h * 4, offset=last).reshape(h, w, 4)
    return c[:, :, :3].astype(np.float32), w, h, ow, oh


def bilinear(src, ow, oh):
    h, w = src.shape[:2]
    yi = (np.arange(oh) + 0.5) * h / oh - 0.5
    xi = (np.arange(ow) + 0.5) * w / ow - 0.5
    y0 = np.clip(np.floor(yi).astype(int), 0, h - 1)
    x0 = np.clip(np.floor(xi).astype(int), 0, w - 1)
    y1 = np.clip(y0 + 1, 0, h - 1)
    x1 = np.clip(x0 + 1, 0, w - 1)
    ty = (yi - y0)[:, None, None]
    tx = (xi - x0)[None, :, None]
    top = (1 - tx) * src[y0][:, x0] + tx * src[y0][:, x1]
    bot = (1 - tx) * src[y1][:, x0] + tx * src[y1][:, x1]
    return (1 - ty) * top + ty * bot


def main():
    seq = sys.argv[1] if len(sys.argv) > 1 else "srseq.bin"
    sr_bin = sys.argv[2] if len(sys.argv) > 2 else "sr_out.bin"
    out = sys.argv[3] if len(sys.argv) > 3 else "sr_compare.png"
    src, w, h, ow, oh = read_last_frame(seq)
    sr = np.fromfile(sr_bin, dtype=np.float32).reshape(oh, ow, 3)
    bil = bilinear(src, ow, oh)

    psnr = -10 * np.log10(float(((sr - bil) ** 2).mean()) + 1e-12)
    # 放大 4 倍看细节（最近邻，便于比较锐度）
    def zoom(img, cx, cy, size, k):
        y0 = max(0, cy - size // 2); x0 = max(0, cx - size // 2)
        crop = img[y0:y0 + size, x0:x0 + size]
        return np.repeat(np.repeat(crop, k, axis=0), k, axis=1)

    # 选细节最丰富的区域：梯度最大处
    lum = bil.mean(axis=2)
    g = np.abs(np.diff(lum, axis=1))
    cy, cx = np.unravel_index(np.argmax(np.convolve(g.ravel(), np.ones(32) / 32, "same")), g.shape)
    cx = int(cx); cy = int(cy)
    size = 80
    a = zoom(bil, cx, cy, size, 4)
    b = zoom(sr, cx, cy, size, 4)
    sep = np.ones((a.shape[0], 8, 3), np.float32)
    strip = np.concatenate([a, sep, b], axis=1)

    canvas = np.ones((oh + 12 + strip.shape[0], max(ow * 2 + 8, strip.shape[1]), 3), np.float32)
    canvas[:oh, :ow] = np.clip(bil, 0, 1)
    canvas[:oh, ow + 8:ow * 2 + 8] = np.clip(sr, 0, 1)
    canvas[oh + 12:oh + 12 + strip.shape[0], :strip.shape[1]] = np.clip(strip, 0, 1)
    write_png(out, (canvas * 255).astype(np.uint8))
    print(f"{out}: left bilinear / right DLSS SR, PSNR(sr,bilinear)={psnr:.2f} dB, "
          f"zoom at ({cx},{cy})")


if __name__ == "__main__":
    main()
