"""SR 探针的输出来源：真实视频帧序列。

srprobe.exe --seq <bin> inW inH outW outH 读这个文件，一次喂 N 帧（含前后运动矢量），
用来确认「真实内容 + SDR」在 M-INT8 档下是否真的出图。

格式（小端）：
  char magic[8] = "SRSEQ001"
  uint32 frames, inW, inH, outW, outH
  frames × [ uint32 bytes; RGBA16F color(inW*inH*8) | R32F depth(4) | RG16F motion(4) ]

用法：
  python sr_input.py --src <video> [--w 640 --h 360 --out 1280x720] [--frames 16] [--start 120]
                     [--seq out.bin] [--ppm out_dir]

画面用 VapourSynth 解码（avoid any extra deps）：
  core.ffms2.B Source(path)  ->  resize 到 (w,h)  ->  RGB48/RGB24 -> 归一化
无 ffms2 时退回 bs.VideoSource。
"""
import argparse
import os
import struct
import sys

import numpy as np


def load_clip(path, w, h):
    import vapoursynth as vs

    core = vs.core
    clip = None
    for ns, name in (("ffms2", "Source"), ("bs", "VideoSource"), ("lsmas", "LibavSource")):
        if hasattr(getattr(core, ns, None), name):
            try:
                clip = getattr(getattr(core, ns), name)(path)
                break
            except Exception as exc:  # try the next source filter
                print(f"  {ns}.{name} failed: {exc}", file=sys.stderr)
    if clip is None:
        raise RuntimeError("no usable source filter (ffms2 / bs / lsmas)")

    clip = clip.resize.Bicubic(w, h, format=vs.RGB48)
    return clip


def frames_to_bin(clip, count, start):
    """逐帧读取并组装 SRSEQ001。"""
    frames = []
    for i in range(count):
        frame = clip.get_frame(min(start + i, clip.num_frames - 1))
        planes = [np.asarray(frame[p], dtype=np.float32) / 65535.0 for p in range(3)]
        frames.append(np.stack(planes, axis=2))  # (h, w, 3)
    if not frames:
        raise RuntimeError("no frames read")
    h, w = frames[0].shape[:2]
    return frames, w, h


def rgb_to_half(rgb):
    """(h,w,3) float32 -> (h,w,4) float16，alpha=1。"""
    h, w = rgb.shape[:2]
    out = np.ones((h, w, 4), np.float16)
    out[..., :3] = rgb.astype(np.float16)
    return out


def estimate_motion(frames):
    """相邻帧运动矢量（像素单位，RG16F），用简单块匹配的近似：

    探针对 SR 的输入只要求「有运动」而非精确，这里用前后帧的全局平移估计
    （频域相位相关太贵，改用 32x32 块中心差的最强匹配）。
    """
    out = []
    for i in range(len(frames)):
        prev = frames[max(i - 1, 0)]
        cur = frames[i]
        nxt = frames[min(i + 1, len(frames) - 1)]
        g = lambda f: f.mean(axis=2)
        mv = np.zeros((cur.shape[0], cur.shape[1], 2), np.float16)
        # 粗估全局位移：在 ±8 px 内找 SAD 最小
        a, b = g(prev), g(cur)
        best, bx, by = 1e18, 0, 0
        for dy in range(-4, 5, 2):
            for dx in range(-4, 5, 2):
                sa = a[8 + dy:8 + dy + 24, 8 + dx:8 + dx + 24]
                sb = b[8:32, 8:32]
                s = float(np.abs(sa - sb).mean())
                if s < best:
                    best, bx, by = s, dx, dy
        mv[..., 0] = bx  # 当前帧到上一帧的位移
        mv[..., 1] = by
        out.append(mv)
    return out


def write_seq(path, frames, w, h, outw, outh):
    with open(path, "wb") as f:
        f.write(b"SRSEQ001")
        f.write(struct.pack("<5I", len(frames), w, h, outw, outh))
        for i, rgb in enumerate(frames):
            color = rgb_to_half(rgb)
            depth = np.full((h, w), 0.5, np.float32)
            mv = np.zeros((h, w, 2), np.float16)
            if i > 0:
                # 用整帧差的最小二乘估计一个常数位移，够 SR 用
                prev = frames[i - 1].mean(axis=2)
                cur = rgb.mean(axis=2)
                gy, gx = np.gradient(prev)
                den = float((gx * gx + gy * gy).sum()) + 1e-6
                d = prev - cur
                dx = float((gx * d).sum() / den)
                dy = float((gy * d).sum() / den)
                mv[..., 0] = dx
                mv[..., 1] = dy
            blob = color.tobytes() + depth.tobytes() + mv.tobytes()
            f.write(struct.pack("<I", len(blob)))
            f.write(blob)
    print(f"wrote {len(frames)} frames, {w}x{h} -> {outw}x{outh}, "
          f"{os.path.getsize(path) / 1048576:.1f} MB")


def write_ppm(path, rgb):
    """参考图：源尺寸放大到目标尺寸的双线性结果，供肉眼比对。"""
    h, w = rgb.shape[:2]
    data = np.clip(rgb * 255.0, 0, 255).astype(np.uint8)
    with open(path, "wb") as f:
        f.write(b"P6\n%d %d\n255\n" % (w, h))
        f.write(data.tobytes())


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--src", required=True)
    ap.add_argument("--w", type=int, default=640)
    ap.add_argument("--h", type=int, default=360)
    ap.add_argument("--out", default="1280x720")
    ap.add_argument("--frames", type=int, default=16)
    ap.add_argument("--start", type=int, default=120)
    ap.add_argument("--seq", default="srseq.bin")
    ap.add_argument("--ppm", default="")
    args = ap.parse_args()

    outw, outh = (int(v) for v in args.out.lower().split("x"))
    clip = load_clip(args.src, args.w, args.h)
    print(f"clip {args.src}: {clip.width}x{clip.height}, {clip.num_frames} frames")
    frames, w, h = frames_to_bin(clip, args.frames, args.start)
    if (w, h) != (args.w, args.h):
        raise RuntimeError(f"resize produced {w}x{h}, expected {args.w}x{args.h}")
    write_seq(args.seq, frames, w, h, outw, outh)
    if args.ppm:
        os.makedirs(args.ppm, exist_ok=True)
        write_ppm(os.path.join(args.ppm, "src.ppm"), frames[len(frames) // 2])


if __name__ == "__main__":
    main()
