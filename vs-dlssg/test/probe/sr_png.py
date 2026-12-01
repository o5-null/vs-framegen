"""把 srprobe 输出的 sr_out.bin 转成 PNG，便于肉眼比对。"""
import sys

import numpy as np


def write_png(path, rgb):
    """最小 PNG 编码器（RGB8），避免依赖 PIL。"""
    import struct
    import zlib

    h, w = rgb.shape[:2]
    raw = b"".join(b"\x00" + rgb[y].tobytes() for y in range(h))

    def chunk(tag, data):
        c = struct.pack(">I", len(data)) + tag + data
        return c + struct.pack(">I", zlib.crc32(tag + data) & 0xFFFFFFFF)

    png = b"\x89PNG\r\n\x1a\n"
    png += chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 2, 0, 0, 0))
    png += chunk(b"IDAT", zlib.compress(raw, 6))
    png += chunk(b"IEND", b"")
    open(path, "wb").write(png)


def main():
    src, dst = sys.argv[1], sys.argv[2]
    w, h = (int(v) for v in (sys.argv[3] if len(sys.argv) > 3 else "1280x720").lower().split("x"))
    sr = np.fromfile(src, dtype=np.float32).reshape(h, w, 3)
    write_png(dst, (np.clip(sr, 0, 1) * 255).astype(np.uint8))
    print("wrote", dst)


if __name__ == "__main__":
    main()
