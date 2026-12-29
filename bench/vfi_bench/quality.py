"""质量评估：bench8 生成帧 / 目录对比 / 合成窗口（生成帧 vs 几何真值 + 线性混合基线）。"""
from __future__ import annotations

import json
import shutil
import subprocess
import tempfile
from pathlib import Path

from .config import get_settings
from .proc import run as run_proc

IMAGE_EXT = {".png", ".jpg", ".jpeg", ".bmp", ".webp", ".tif", ".tiff"}
QUALITY_ENGINES = ["vdlssg", "vvfg", "vxessfg", "vfsr4", "vflyhigh", "vlsfg", "vanr"]


def _list_images(d: Path) -> list[Path]:
    return sorted([p for p in d.iterdir() if p.is_file() and p.suffix.lower() in IMAGE_EXT], key=lambda p: p.name)


def _stage(paths: list[Path], dest: Path):
    dest.mkdir(parents=True, exist_ok=True)
    ext = paths[0].suffix.lower() if paths else ".png"
    for i, p in enumerate(paths, 1):
        dst = dest / f"{i:04d}{ext}"
        try:
            dst.hardlink_to(p)
        except Exception:
            shutil.copy2(p, dst)
    return ext


def _eval_sequences(run_obj, s, dist_paths, ref_paths, name, fields, extra_metrics=None):
    """把两组帧序列交给 image_eval worker，返回是否成功。"""
    if not s.python_bench or not s.ffmpeg:
        run_obj.add_case(name, "error", error="缺少 python_bench 或带 libvmaf 的 ffmpeg（见 vfi.py inventory）", **fields)
        return False
    worker = Path(__file__).parent / "workers" / "image_eval.py"
    if len(dist_paths) != len(ref_paths) or not dist_paths:
        run_obj.add_case(name, "error", error=f"帧数不一致或为空: dist={len(dist_paths)} ref={len(ref_paths)}", **fields)
        return False
    tmp = Path(tempfile.mkdtemp(prefix="q_", dir=str(run_obj.path("tmp", "_").parent)))
    try:
        ext = _stage(list(dist_paths), tmp / "dist")
        _stage(list(ref_paths), tmp / "ref")
        out_json = run_obj.path("raw", f"eval_{name}.json")
        lp = run_obj.log(name)
        cmd = [s.python_bench, str(worker), "--root", str(tmp), "--ext", ext, "--ffmpeg", s.ffmpeg, "--out", str(out_json)]
        pr = run_proc(cmd, log_path=lp, timeout=900)
        if not out_json.exists():
            err = (pr.err or pr.out or f"rc={pr.rc}")[-800:]
            run_obj.add_case(name, "error", error=f"image_eval 失败: {err}", details={"rc": pr.rc, "frames": len(dist_paths)}, log=lp, **fields)
            return False
        data = json.loads(out_json.read_text(encoding="utf-8"))
        pooled = data.get("pooled") or {}
        metrics = {}
        for k, v in pooled.items():
            if isinstance(v, (int, float)):
                metrics[k] = round(float(v), 4)
        for k in ("mae", "sharpness"):
            if data.get(k) is not None:
                metrics[k] = round(float(data[k]), 6 if k == "mae" else 4)
        metrics["frames"] = data.get("frames")
        if extra_metrics:
            metrics.update(extra_metrics)
        details = {"width": data.get("width"), "height": data.get("height"),
                   "ffmpeg": data.get("ffmpeg"), "raw_json": str(out_json.name)}
        run_obj.add_case(name, "ok", metrics=metrics, details=details, log=lp, **fields)
        return True
    finally:
        shutil.rmtree(tmp, ignore_errors=True)


# --------------------------------------------------------------------------- synth

def _ffprobe_for(ffmpeg: str) -> str:
    sib = Path(ffmpeg).with_name("ffprobe.exe" if ffmpeg.lower().endswith(".exe") else "ffprobe")
    return str(sib) if sib.exists() else "ffprobe"


def _probe_wh(ffmpeg: str, img: Path) -> tuple[int, int]:
    r = subprocess.run([_ffprobe_for(ffmpeg), "-v", "error", "-select_streams", "v:0",
                        "-show_entries", "stream=width,height", "-of", "json", str(img)],
                       capture_output=True, text=True, timeout=30)
    st = json.loads(r.stdout or "{}")["streams"][0]
    return int(st["width"]), int(st["height"])


def _decode_still(ffmpeg: str, img: Path, w: int, h: int):
    import numpy as np
    r = subprocess.run([ffmpeg, "-v", "error", "-i", str(img), "-f", "rawvideo", "-pix_fmt", "rgb24", "-"],
                       capture_output=True, timeout=120)
    if r.returncode != 0 or len(r.stdout) != w * h * 3:
        raise RuntimeError(f"解码底图失败: {r.stderr.decode('utf-8', 'replace')[-400:]}")
    return np.frombuffer(r.stdout, dtype=np.uint8).reshape(h, w, 3)


def _rgb_to_yuv420p10(rgb):
    """BT.709 limited-range 8bit RGB -> YUV420P10（uint16，Y 64..940，C 64..960）。"""
    import numpy as np
    r = rgb[..., 0].astype(np.float32) / 255.0
    g = rgb[..., 1].astype(np.float32) / 255.0
    b = rgb[..., 2].astype(np.float32) / 255.0
    Y = 0.2126 * r + 0.7152 * g + 0.0722 * b
    Cb = (b - Y) / (2.0 * (1.0 - 0.0722))
    Cr = (r - Y) / (2.0 * (1.0 - 0.2126))
    Cb2 = 0.25 * (Cb[0::2, 0::2] + Cb[0::2, 1::2] + Cb[1::2, 0::2] + Cb[1::2, 1::2])
    Cr2 = 0.25 * (Cr[0::2, 0::2] + Cr[0::2, 1::2] + Cr[1::2, 0::2] + Cr[1::2, 1::2])
    Y10 = np.clip(np.round(64.0 + 876.0 * Y), 64, 940).astype(np.uint16)
    U10 = np.clip(np.round(512.0 + 896.0 * Cb2), 64, 960).astype(np.uint16)
    V10 = np.clip(np.round(512.0 + 896.0 * Cr2), 64, 960).astype(np.uint16)
    return Y10, U10, V10


def _crop(P, x, y, w, h, half=False):
    if half:
        x, y, w, h = x // 2, y // 2, w // 2, h // 2
    return P[y:y + h, x:x + w]


def _psnr(a, b, peak=1023.0):
    import numpy as np
    mse = float(np.mean((a.astype(np.float64) - b.astype(np.float64)) ** 2))
    if mse <= 0:
        return 99.0
    return float(10.0 * np.log10(peak * peak / mse))


def _run_synth_engine(run_obj, s, args, engine, still: Path, Y10, U10, V10, W, H, n_src, multi, x0, y0, step):
    import numpy as np
    name = f"synth.{engine}"
    dll = s.plugins_dir / f"{engine}.dll"
    if not s.python_vs:
        run_obj.add_case(name, "error", error="缺少 python_vs", **{"engine": engine, "kind": "synth"})
        return
    if not dll.exists():
        run_obj.add_case(name, "error", error=f"插件不存在：{dll}", **{"engine": engine, "kind": "synth"})
        return
    if step % multi != 0:
        run_obj.add_case(name, "error", error=f"--step({step}) 必须能被 --multi({multi}) 整除", **{"engine": engine, "kind": "synth"})
        return
    worker = Path(__file__).parent / "workers" / "vs_engine_run.py"
    tmp = Path(tempfile.mkdtemp(prefix="synth_", dir=str(run_obj.path("tmp", "_").parent)))
    raw_in = tmp / "in.yuv"
    raw_out = tmp / "out.yuv"
    # 源帧 k：从底图取 [x0+k*step, y0] 的 W×H 窗口（整像素平移的裁剪，不重采样）
    with open(raw_in, "wb") as f:
        for k in range(n_src):
            xk = x0 + k * step
            for half, P in ((False, Y10), (True, U10), (True, V10)):
                C = _crop(P, xk, y0, W, H, half=half)
                f.write(np.ascontiguousarray(C).astype("<u2").tobytes())
    frame_bytes = (W * H + 2 * (W // 2) * (H // 2)) * 2
    lp = run_obj.log(name)
    cmd = [s.python_vs, str(worker), str(dll), engine, str(raw_in), str(raw_out), str(W), str(H), str(n_src), str(multi)]
    pr = run_proc(cmd, env={"VAPOURSYNTH_EXTRA_PLUGIN_PATH": None, "VDLSSG_ALLOW_AUTOLOAD": None},
                  timeout=args.timeout, log_path=lp)
    try:
        if not raw_out.exists() or pr.rc not in (0,):
            if not raw_out.exists():
                run_obj.add_case(name, "error", error="引擎 worker 未产出 raw 输出", details={"rc": pr.rc, "tail": pr.tail(15)}, log=lp, **{"engine": engine, "kind": "synth"})
                return
        out_bytes = raw_out.read_bytes()
        total_out = len(out_bytes) // frame_bytes
        expected_out = n_src * multi
        gen_psnr, gen_mae, gen_exact = [], [], []
        blend_psnr, blend_mae = [], []
        for k in range(n_src - 1):
            for j in range(1, multi):
                idx = k * multi + j
                if idx >= total_out:
                    continue
                xj = x0 + k * step + (j * step) // multi
                gt = _crop(Y10, xj, y0, W, H, half=False).astype(np.float32)
                off = idx * frame_bytes
                gen = np.frombuffer(out_bytes, dtype="<u2", count=W * H, offset=off).reshape(H, W).astype(np.float32)
                a = _crop(Y10, x0 + k * step, y0, W, H, half=False).astype(np.float32)
                b = _crop(Y10, x0 + (k + 1) * step, y0, W, H, half=False).astype(np.float32)
                alpha = j / float(multi)
                blend = np.round((1.0 - alpha) * a + alpha * b)
                gen_psnr.append(_psnr(gen, gt))
                gen_mae.append(float(np.mean(np.abs(gen - gt)) / 1023.0))
                gen_exact.append(float(np.mean(gen == gt)))
                blend_psnr.append(_psnr(blend, gt))
                blend_mae.append(float(np.mean(np.abs(blend - gt)) / 1023.0))
        if not gen_psnr:
            run_obj.add_case(name, "error", error=f"没有可比对的生成帧（out_frames={total_out}，期望 {expected_out}）", details={"rc": pr.rc, "tail": pr.tail(15)}, log=lp, **{"engine": engine, "kind": "synth"})
            return
        metrics = {
            "psnr_y_mean": round(float(np.mean(gen_psnr)), 3),
            "psnr_y_min": round(float(np.min(gen_psnr)), 3),
            "mae_y_mean": round(float(np.mean(gen_mae)), 6),
            "exact_ratio_mean": round(float(np.mean(gen_exact)), 4),
            "blend_psnr_y_mean": round(float(np.mean(blend_psnr)), 3),
            "blend_mae_y_mean": round(float(np.mean(blend_mae)), 6),
            "psnr_gain_db": round(float(np.mean(gen_psnr) - np.mean(blend_psnr)), 3),
            "out_frames": total_out, "expected_out": expected_out,
        }
        status = "ok" if total_out == expected_out and pr.rc == 0 else "warn"
        run_obj.add_case(name, status=status, metrics=metrics,
                         details={"rc": pr.rc, "out_frames": total_out, "expected_out": expected_out,
                                  "size": f"{W}x{H}", "step": step, "multi": multi, "still": str(still),
                                  "note": "GT=线性平移裁剪窗口；blend=相邻源帧线性混合基线"},
                         log=lp, **{"engine": engine, "kind": "synth", "path": "gpu"})
    finally:
        shutil.rmtree(tmp, ignore_errors=True)


def _run_synth(args, run_obj, s):
    if not s.ffmpeg:
        run_obj.add_case("synth.setup", "error", error="缺少 ffmpeg")
        return
    if not s.python_vs:
        run_obj.add_case("synth.setup", "error", error="缺少 python_vs")
        return
    still = Path(args.still) if args.still else (s.data_dir / "1080p" / "0001.png")
    if not still.exists():
        run_obj.add_case("synth.setup", "error", error=f"底图不存在：{still}")
        return
    try:
        W, H = (int(x) for x in args.size.lower().split("x"))
        sw, sh = _probe_wh(s.ffmpeg, still)
    except Exception as e:  # noqa: BLE001
        run_obj.add_case("synth.setup", "error", error=f"解析尺寸失败：{e}")
        return
    if args.x0 + (args.frames - 1) * args.step + W > sw or args.y0 + H > sh:
        run_obj.add_case("synth.setup", "error", error=f"窗口越出底图 {sw}x{sh}：需要 x<={sw}, y<={sh}，请调 --size/--x0/--y0/--frames/--step")
        return
    rgb = _decode_still(s.ffmpeg, still, sw, sh)
    Y10, U10, V10 = _rgb_to_yuv420p10(rgb)
    for engine in args.synth_engines:
        _run_synth_engine(run_obj, s, args, engine, still, Y10, U10, V10, W, H, args.frames, args.multi, args.x0, args.y0, args.step)


# --------------------------------------------------------------------------- run

def run(args, run_obj):
    s = get_settings()
    run_obj.params = {
        "mode": args.mode, "engines": args.engines, "dist": args.dist, "ref": args.ref, "name": args.name,
        "synth_engines": args.synth_engines, "size": args.size, "frames": args.frames, "step": args.step,
        "multi": args.multi, "still": args.still, "x0": args.x0, "y0": args.y0,
    }
    if args.mode == "dirs":
        if not args.dist or not args.ref:
            run_obj.add_case("quality.dirs", "error", error="--mode dirs 需要 --dist 和 --ref 目录")
        else:
            dd, rd = Path(args.dist), Path(args.ref)
            if not dd.exists() or not rd.exists():
                run_obj.add_case("quality.dirs", "error", error="--dist / --ref 目录不存在")
            else:
                dp, rp = _list_images(dd), _list_images(rd)
                _eval_sequences(run_obj, s, dp, rp, f"dirs.{args.name or 'pair'}",
                                {"kind": "dirs", "engine": args.name or "pair"}, None)
        return run_obj.finish()

    if args.mode == "bench8":
        qdir = s.data_dir / "engines" / "quality" / "frames"
        if not qdir.exists():
            run_obj.add_case("bench8.setup", "error", error=f"质量帧目录不存在：{qdir}")
            return run_obj.finish()
        src_dir = s.data_dir / "1080p"
        gt_all = _list_images(src_dir)
        engines = args.engines or [e for e in QUALITY_ENGINES if (qdir / e).exists()]
        if not engines:
            engines = sorted([d.name for d in qdir.iterdir() if d.is_dir()])
        for engine in engines:
            edir = qdir / engine
            if not edir.exists():
                run_obj.add_case(f"bench8.{engine}", "error", error=f"引擎质量帧目录不存在：{edir}", **{"engine": engine, "kind": "bench8"})
                continue
            dfiles = _list_images(edir)
            n = len(dfiles)
            if len(gt_all) < 2 * n:
                run_obj.add_case(f"bench8.{engine}", "error", error=f"GT 帧不足：{len(gt_all)} < 2*{n}", **{"engine": engine, "kind": "bench8"})
                continue
            rfiles = [gt_all[2 * i + 1] for i in range(n)]
            _eval_sequences(run_obj, s, dfiles, rfiles, f"bench8.{engine}",
                            {"engine": engine, "kind": "bench8"}, None)
        return run_obj.finish()

    if args.mode == "synth":
        if not args.synth_engines:
            args.synth_engines = ["vvfg"]
        _run_synth(args, run_obj, s)
        return run_obj.finish()
    return run_obj.finish()
