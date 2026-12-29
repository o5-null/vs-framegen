#!/usr/bin/env python3
"""图像序列质量评估 worker（由 python_bench 运行，依赖 numpy + ffmpeg/libvmaf）。

用法：image_eval.py --root <dir> --ext <ext> --ffmpeg <ffmpeg> --out <json>

约定：<root>/dist/0001<ext>... 与 <root>/ref/0001<ext>... 一一对应；帧数 1..N。
输出：VMAF / PSNR-Y / float_SSIM（libvmaf），MAE 与 Laplacian 锐度（numpy）。
"""
import argparse
import json
import subprocess
import sys
from pathlib import Path


def _probe_size(ffprobe, img: Path):
    r = subprocess.run([ffprobe, "-v", "error", "-select_streams", "v:0",
                        "-show_entries", "stream=width,height", "-of", "json", str(img)],
                       capture_output=True, text=True, timeout=30)
    info = json.loads(r.stdout or "{}")
    st = info["streams"][0]
    return int(st["width"]), int(st["height"])


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--root", required=True)
    ap.add_argument("--ext", required=True)
    ap.add_argument("--ffmpeg", required=True)
    ap.add_argument("--out", required=True)
    args = ap.parse_args()
    root = Path(args.root)
    ext = args.ext if args.ext.startswith(".") else "." + args.ext
    dist_dir, ref_dir = root / "dist", root / "ref"
    dist_files = sorted(dist_dir.glob("*" + ext))
    ref_files = sorted(ref_dir.glob("*" + ext))
    if not dist_files or len(dist_files) != len(ref_files):
        raise SystemExit(f"帧数不一致或为空: dist={len(dist_files)} ref={len(ref_files)}")

    import numpy as np

    ffmpeg = args.ffmpeg
    ffprobe = str(Path(ffmpeg).with_name("ffprobe.exe" if ffmpeg.lower().endswith(".exe") else "ffprobe"))
    if not Path(ffprobe).exists():
        ffprobe = "ffprobe"
    w, h = _probe_size(ffprobe, dist_files[0])
    n = len(dist_files)

    def decode(sub: str):
        cmd = [ffmpeg, "-v", "error", "-framerate", "25", "-i", f"{sub}/%04d{ext}",
               "-frames:v", str(n), "-f", "rawvideo", "-pix_fmt", "rgb24", "-"]
        r = subprocess.run(cmd, cwd=str(root), capture_output=True, timeout=300)
        if r.returncode != 0:
            raise SystemExit(f"ffmpeg 解码 {sub} 失败: {r.stderr.decode('utf-8', 'replace')[-800:]}")
        if len(r.stdout) != n * w * h * 3:
            raise SystemExit(f"{sub} 解码大小不符: {len(r.stdout)} != {n * w * h * 3}")
        return np.frombuffer(r.stdout, dtype=np.uint8).reshape(n, h, w, 3)

    dist = decode("dist")
    ref = decode("ref")

    # MAE（0..1）与锐度（拉普拉斯方差比）
    mae = float(np.abs(dist.astype(np.float32) - ref.astype(np.float32)).mean() / 255.0)
    ratios = []
    for i in range(n):
        g = (0.299 * dist[i][..., 0] + 0.587 * dist[i][..., 1] + 0.114 * dist[i][..., 2]).astype(np.float32)
        r = (0.299 * ref[i][..., 0] + 0.587 * ref[i][..., 1] + 0.114 * ref[i][..., 2]).astype(np.float32)
        lg = 4 * g[1:-1, 1:-1] - g[:-2, 1:-1] - g[2:, 1:-1] - g[1:-1, :-2] - g[1:-1, 2:]
        lr = 4 * r[1:-1, 1:-1] - r[:-2, 1:-1] - r[2:, 1:-1] - r[1:-1, :-2] - r[1:-1, 2:]
        vr = float(lr.var())
        if vr > 1e-6:
            ratios.append(float(lg.var()) / vr)
    sharpness = float(np.mean(ratios)) if ratios else 0.0

    # libvmaf：相对路径避免 drive colon 进入 filter graph
    vmaf_json = "vmaf.json"
    filt = ("[0:v]format=yuv420p[d];[1:v]format=yuv420p[r];"
            "[d][r]libvmaf=log_fmt=json:log_path=" + vmaf_json +
            ":n_threads=8:feature=name=psnr|name=float_ssim")
    cmd = [ffmpeg, "-y", "-hide_banner", "-loglevel", "error",
           "-framerate", "25", "-i", f"dist/%04d{ext}",
           "-framerate", "25", "-i", f"ref/%04d{ext}",
           "-lavfi", filt, "-f", "null", "-"]
    r = subprocess.run(cmd, cwd=str(root), capture_output=True, timeout=600)
    if r.returncode != 0 or not (root / vmaf_json).exists():
        raise SystemExit("libvmaf 失败: " + r.stderr.decode("utf-8", "replace")[-800:])
    vdata = json.loads((root / vmaf_json).read_text(encoding="utf-8"))
    pooled = vdata.get("pooled_metrics", {})
    out = {
        "frames": n, "width": w, "height": h,
        "pooled": {
            "vmaf": pooled.get("vmaf", {}).get("mean"),
            "psnr_y": pooled.get("psnr_y", {}).get("mean"),
            "ssim": pooled.get("float_ssim", {}).get("mean"),
        },
        "mae": round(mae, 6),
        "sharpness": round(sharpness, 4),
        "ffmpeg": ffmpeg,
        "libvmaf_version": (vdata.get("version") or {}).__str__()[:120],
    }
    Path(args.out).write_text(json.dumps(out, ensure_ascii=False, indent=2), encoding="utf-8")
    print(json.dumps(out, ensure_ascii=False))


if __name__ == "__main__":
    sys.exit(main())
