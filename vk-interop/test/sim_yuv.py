"""Compare the CPU yuvRowToRgb arithmetic with the GPU kYuvBufferToRgbShader arithmetic on the
same source frame (no engine in between): both should agree closely for the same format."""
import struct
import sys
import math
import numpy as np


def parse(idx, bits, w, h):
    bps = 1 if bits == 8 else 2
    raw = np.fromfile(TMP_FILE, dtype=np.uint8)
    fs = (w * h + 2 * (w // 2) * (h // 2)) * bps * 8  # 8 frames * ... -> bad
    return raw


def load_frame(path, n, w, h, bits):
    bps = 1 if bits == 8 else 2
    ys = w * h
    cs = (w // 2) * (h // 2)
    fbytes = (ys + 2 * cs) * bps
    with open(path, "rb") as f:
        f.seek(n * fbytes)
        b = f.read(fbytes)
    dt = np.uint8 if bits == 8 else np.dtype("<u2")
    y = np.frombuffer(b[:ys * bps], dtype=dt).reshape(h, w).astype(np.float32)
    u = np.frombuffer(b[ys * bps:(ys + cs) * bps], dtype=dt).reshape(h // 2, w // 2).astype(np.float32)
    v = np.frombuffer(b[(ys + cs) * bps:], dtype=dt).reshape(h // 2, w // 2).astype(np.float32)
    return y, u, v


def yuv_quant(bits, full):
    mx = (1 << bits) - 1
    if full:
        lo, ls = 0.0, 1.0 / mx
        co, cs = mx * 0.5, 1.0 / mx
    else:
        step = float(1 << (bits - 8))
        lo, ls = 16.0 * step, 1.0 / (219.0 * step)
        co, cs = 128.0 * step, 1.0 / (224.0 * step)
    return lo, ls, co, cs


def coeffs(matrix):
    if matrix in (9, 10):
        return 0.2627, 0.6780, 0.0593
    if matrix in (4, 5, 6):
        return 0.299, 0.587, 0.114
    if matrix == 7:
        return 0.212, 0.701, 0.087
    return 0.2126, 0.7152, 0.0722


def bilinear(plane, w, h, xs, ys_, shiftX, shiftY):
    """Vectorised CPU bilinear chroma (as yuvRowToRgb does)."""
    cw, ch = w // 2, h // 2
    cx = (xs - shiftX) / 2.0
    cy = (ys_ - shiftY) / 2.0
    cx0 = np.floor(cx).astype(np.int32)
    cy0 = np.floor(cy).astype(np.int32)
    fx = cx - cx0
    fy = cy - cy0
    xa = np.clip(cx0, 0, cw - 1); xb = np.clip(cx0 + 1, 0, cw - 1)
    ya = np.clip(cy0, 0, ch - 1); yb = np.clip(cy0 + 1, 0, ch - 1)
    p = plane
    top = p[ya, xa] * (1 - fx) + p[ya, xb] * fx
    bot = p[yb, xa] * (1 - fx) + p[yb, xb] * fx
    return top * (1 - fy) + bot * fy


def conv(y, u, v, bits, matrix, full):
    h, w = y.shape
    lo, ls, co, cs = yuv_quant(bits, full)
    kr, kg, kb = coeffs(matrix)
    xs = np.arange(w, dtype=np.float32)[None, :]
    ys_ = np.arange(h, dtype=np.float32)[:, None]
    # chromaLocation 0 (left): shift 0
    U = (bilinear(u, w, h, xs, ys_, 0.0, 0.0) - co) * cs
    V = (bilinear(v, w, h, xs, ys_, 0.0, 0.0) - co) * cs
    Y = (y - lo) * ls
    bv = Y + 2 * (1 - kb) * U
    rv = Y + 2 * (1 - kr) * V
    gv = (Y - kr * rv - kb * bv) / kg
    return np.stack([rv, gv, bv], axis=0)


if __name__ == "__main__":
    path, n, w, h, bits, matrix, full = sys.argv[1], int(sys.argv[2]), int(sys.argv[3]), int(sys.argv[4]), int(sys.argv[5]), int(sys.argv[6]), int(sys.argv[7]) != 0
    y, u, v = load_frame(path, n, w, h, bits)
    rgb = conv(y, u, v, bits, matrix, full)
    print("shape", rgb.shape, "range", float(rgb.min()), float(rgb.max()))
