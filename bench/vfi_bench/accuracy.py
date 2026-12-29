"""准确度：逐像素对比（rawdiff）、确定性（双跑 hash）、hash 回归对比、插件格式解耦矩阵。"""
from __future__ import annotations

import array
import hashlib
import json
import re
import sys
from pathlib import Path

from .config import get_settings
from .proc import run as run_proc

# perf_fmt 的格式档位：bits / transfer / matrix / primaries / range / dovi
FORMATS = {
    "yuv420p8_sdr": dict(bits=8, transfer=1, matrix=1, primaries=1, range=0, dovi=0),
    "yuv420p10_sdr": dict(bits=10, transfer=1, matrix=1, primaries=1, range=0, dovi=0),
    "yuv420p10_pq": dict(bits=10, transfer=16, matrix=9, primaries=9, range=0, dovi=0),
    "yuv420p10_hlg": dict(bits=10, transfer=18, matrix=9, primaries=9, range=0, dovi=0),
    "yuv420p8_full": dict(bits=8, transfer=1, matrix=1, primaries=1, range=1, dovi=0),
    "dovi_pq": dict(bits=10, transfer=16, matrix=9, primaries=9, range=0, dovi=1),
}


# --------------------------------------------------------------------------- rawdiff

def _frame_stats(data_a: bytes, data_b: bytes, width: int, height: int, fmt: str, tolerance: int):
    """按格式统计逐样本差异。返回 (planes, metrics, details)。"""
    try:
        import numpy as np
    except Exception:
        np = None
    if fmt == "yuv420p8":
        planes = [("Y", width * height, 1), ("U", (width // 2) * (height // 2), 1), ("V", (width // 2) * (height // 2), 1)]
        peak = 255.0
    elif fmt == "yuv420p10le":
        planes = [("Y", width * height, 2), ("U", (width // 2) * (height // 2), 2), ("V", (width // 2) * (height // 2), 2)]
        peak = 1023.0
    elif fmt == "rgb24":
        planes = [("RGB", width * height * 3, 1)]
        peak = 255.0
    else:
        raise ValueError(f"未知 --format {fmt}（yuv420p8/yuv420p10le/rgb24）")
    frame_bytes = sum(samples * bps for _, samples, bps in planes)
    frames = min(len(data_a), len(data_b)) // frame_bytes
    if frames == 0:
        raise ValueError(f"数据长度不足以构成一帧（需要 {frame_bytes} 字节/帧）")

    detail_planes = {}
    total_samples = 0
    total_diff = 0
    max_abs = 0
    sum_abs = 0.0
    sum_sq = 0.0
    exact_equal = True
    off = 0
    for pname, nsamp, bps in planes:
        raw_a = data_a[off:off + frames * nsamp * bps]
        raw_b = data_b[off:off + frames * nsamp * bps]
        off += frames * nsamp * bps
        if raw_a == raw_b:
            detail_planes[pname] = {"diff": 0, "max_abs": 0, "samples": frames * nsamp, "mean_abs": 0.0}
            total_samples += frames * nsamp
            continue
        exact_equal = False
        if np is not None:
            if bps == 1:
                a = np.frombuffer(raw_a, dtype=np.uint8).astype(np.int32)
                b = np.frombuffer(raw_b, dtype=np.uint8).astype(np.int32)
            else:
                a = np.frombuffer(raw_a, dtype="<u2").astype(np.int32)
                b = np.frombuffer(raw_b, dtype="<u2").astype(np.int32)
            d = np.abs(a - b)
            diff = int(np.count_nonzero(d > tolerance))
            ma = int(d.max()) if d.size else 0
            sa = float(d.sum())
            sq = float(np.sum(d.astype(np.float64) ** 2))
            ns = int(d.size)
        else:
            if bps == 1:
                a = raw_a
                b = raw_b
            else:
                ar = array.array("H")
                br = array.array("H")
                ar.frombytes(raw_a)
                br.frombytes(raw_b)
                a, b = ar, br
            ns = len(a)
            diff = 0
            ma = 0
            sa = 0.0
            sq = 0.0
            for x, y in zip(a, b):
                dd = x - y
                if dd < 0:
                    dd = -dd
                if dd:
                    sa += dd
                    sq += dd * dd
                    if dd > ma:
                        ma = dd
                    if dd > tolerance:
                        diff += 1
        detail_planes[pname] = {"diff": diff, "max_abs": ma, "samples": ns, "mean_abs": round(sa / max(1, ns), 6)}
        total_samples += ns
        total_diff += diff
        max_abs = max(max_abs, ma)
        sum_abs += sa
        sum_sq += sq
    mse = sum_sq / total_samples if total_samples else 0.0
    mean_abs = sum_abs / total_samples if total_samples else 0.0
    psnr = None if mse <= 0 else 10.0 * (__import__("math").log10(peak * peak / mse))
    metrics = {
        "frames": frames,
        "samples": total_samples,
        "samples_over_tol": total_diff,
        "max_abs_diff": max_abs,
        "mean_abs_diff": round(mean_abs, 6),
        "identical_after_tol": total_diff == 0,
        "psnr_db": None if psnr is None else round(psnr, 3),
    }
    return detail_planes, metrics


def _mode_rawdiff(args, run_obj, s):
    pa, pb = Path(args.a), Path(args.b)
    if not pa.exists() or not pb.exists():
        run_obj.add_case("rawdiff", "error", error=f"文件不存在：{pa} / {pb}")
        return
    da, db = pa.read_bytes(), pb.read_bytes()
    details_base = {"a": str(pa), "b": str(pb), "size_a": len(da), "size_b": len(db), "format": args.raw_format}
    if len(da) != len(db):
        run_obj.add_case("rawdiff", "error", error=f"文件大小不一致：{len(da)} vs {len(db)}", details=details_base)
        return
    if args.width and args.height:
        width, height = args.width, args.height
    else:
        run_obj.add_case("rawdiff", "error", error="需要 --width 和 --height")
        return
    payload_len = len(da)
    if args.frames:
        # 截断到 frames 帧
        if args.raw_format == "yuv420p8":
            fb = width * height * 3 // 2
        elif args.raw_format == "yuv420p10le":
            fb = width * height * 3
        else:
            fb = width * height * 3
        payload_len = min(payload_len, fb * args.frames)
        da, db = da[:payload_len], db[:payload_len]
        details_base["truncated_bytes"] = payload_len
    try:
        planes, metrics = _frame_stats(da, db, width, height, args.raw_format, args.tolerance)
    except Exception as e:  # noqa: BLE001
        run_obj.add_case("rawdiff", "error", error=str(e), details=details_base)
        return
    metrics["bytes"] = len(da)
    metrics["tolerance"] = args.tolerance
    metrics["md5_equal"] = hashlib.md5(da).hexdigest() == hashlib.md5(db).hexdigest()
    metrics["sha256_equal"] = hashlib.sha256(da).hexdigest() == hashlib.sha256(db).hexdigest()
    run_obj.add_case("rawdiff", "ok", metrics=metrics, details={**details_base, "planes": planes})


# --------------------------------------------------------------------------- hash

def _load_hashes(path: Path):
    data = json.loads(path.read_text(encoding="utf-8"))
    if isinstance(data, list):
        return data
    if isinstance(data, dict):
        for key in ("hashes", "hash", "frames"):
            if isinstance(data.get(key), list):
                return data[key]
        # 支持 result.json：取 cases 中首个带 hashes 的
        for c in data.get("cases", []):
            if isinstance(c.get("hashes"), list):
                return c["hashes"]
    raise ValueError(f"{path} 中找不到 hash 列表")


def _mode_hash(args, run_obj, s):
    try:
        ha = _load_hashes(Path(args.a))
        hb = _load_hashes(Path(args.b))
    except Exception as e:  # noqa: BLE001
        run_obj.add_case("hash", "error", error=str(e))
        return
    n = max(len(ha), len(hb))
    mism = [i for i in range(min(len(ha), len(hb))) if ha[i] != hb[i]]
    total = min(len(ha), len(hb))
    metrics = {
        "hashes_a": len(ha), "hashes_b": len(hb), "compared": total,
        "matched": total - len(mism), "mismatched": len(mism),
        "identical": len(ha) == len(hb) and not mism,
        "first_mismatch": mism[0] if mism else None,
    }
    run_obj.add_case("hash", "ok" if metrics["identical"] else "warn", metrics=metrics,
                     details={"a": str(args.a), "b": str(args.b), "mismatches": mism[:20],
                              "hash_a_head": ha[:2], "hash_b_head": hb[:2]})


# --------------------------------------------------------------------------- determinism

def _perf_ab_run(s, run_obj, args, engine: str, path: str, tag: str):
    clip = Path(args.clip) if args.clip else s.clips.get("perf_ab")
    jp = run_obj.path("raw", f"perf_ab_{engine}_{path}_{tag}.json")
    cmd = [s.python_vs, str(s.root / "vk-interop" / "test" / "perf_ab.py"),
           engine, path, str(args.frames), str(s.plugins_dir),
           "--multi", str(args.multi), "--json", str(jp), "--log", "0", "--hash", "1"]
    if args.w:
        cmd += ["--w", str(args.w)]
    if args.h:
        cmd += ["--h", str(args.h)]
    if clip:
        cmd += ["--clip", str(clip)]
    if args.start:
        cmd += ["--start", str(args.start)]
    lp = run_obj.log(f"determinism_{tag}")
    pr = run_proc(cmd, log_path=lp, timeout=args.timeout)
    if not jp.exists():
        return None, pr, lp
    try:
        return json.loads(jp.read_text(encoding="utf-8")), pr, lp
    except Exception:
        return None, pr, lp


def _mode_determinism(args, run_obj, s):
    if not s.python_vs:
        run_obj.add_case("determinism", "error", error="缺少 python_vs")
        return
    engines = args.engines or [args.engine]
    paths = args.paths or [args.path]
    for engine in engines:
        for path in paths:
            if engine not in ("vdlssg", "vvfg", "vxessfg"):
                run_obj.add_case(f"determinism.{engine}.{path}", "error", error=f"未知引擎 {engine}")
                continue
            d1, p1, l1 = _perf_ab_run(s, run_obj, args, engine, path, "run1")
            d2, p2, l2 = _perf_ab_run(s, run_obj, args, engine, path, "run2")
            name = f"determinism.{engine}.{path}"
            fields = {"engine": engine, "path": path, "kind": "determinism"}
            if not d1 or not d2:
                run_obj.add_case(name, "error", error="perf_ab 运行失败（见日志）",
                                 details={"run1_rc": p1.rc, "run2_rc": p2.rc, "tail1": p1.tail(8), "tail2": p2.tail(8)},
                                 log=l2, **fields)
                continue
            h1, h2 = d1.get("hashes") or [], d2.get("hashes") or []
            n = min(len(h1), len(h2))
            mism = [i for i in range(n) if h1[i] != h2[i]]
            metrics = {
                "hashes_1": len(h1), "hashes_2": len(h2), "compared": n,
                "mismatched": len(mism), "identical": len(h1) == len(h2) and not mism and n > 0,
                "first_mismatch": mism[0] if mism else None,
            }
            # 同时保留吞吐快照作为参考
            from .throughput_theory import normalize_ab
            base = normalize_ab(d2, args.multi)
            metrics.update({f"run2_{k}": v for k, v in base.items() if k in ("ms_per_gen_mean", "out_fps")})
            run_obj.add_case(name, "ok" if metrics["identical"] else "warn", metrics=metrics,
                             details={"run1": str(run_obj.path("raw", f"perf_ab_{engine}_{path}_run1.json").name),
                                      "run2": str(run_obj.path("raw", f"perf_ab_{engine}_{path}_run2.json").name),
                                      "mismatches": mism[:20]}, log=l2, **fields)


# --------------------------------------------------------------------------- format

def _mode_format(args, run_obj, s):
    if not s.python_vs or not s.ffmpeg_vs:
        run_obj.add_case("format.setup", "error", error="缺少 python_vs 或 ffmpeg_vs")
        return
    clip = Path(args.clip) if args.clip else s.clips.get("perf_ab")
    if not clip:
        run_obj.add_case("format.setup", "error", error="缺少测试片（--clip 或默认 perf_ab 测试片）")
        return
    frames = args.frames
    multi = args.multi
    expected = frames * multi - 2 * multi
    formats = args.formats or list(FORMATS)
    all_hashes = {}
    for fmt in formats:
        if fmt not in FORMATS:
            run_obj.add_case(f"format.{fmt}", "error", error=f"未知格式档位 {fmt}（可选：{', '.join(FORMATS)}）")
            continue
        fdef = FORMATS[fmt]
        jp = run_obj.path("raw", f"perf_fmt_{fmt}.json")
        cmd = [s.python_vs, str(s.root / "vk-interop" / "test" / "perf_fmt.py"),
               "--clip", str(clip), "--w", str(args.w or 1920), "--h", str(args.h or 1080),
               "--start", str(args.start), "--frames", str(frames), "--multi", str(multi),
               "--bits", str(fdef["bits"]), "--transfer", str(fdef["transfer"]),
               "--matrix", str(fdef["matrix"]), "--primaries", str(fdef["primaries"]),
               "--range", str(fdef["range"]), "--dovi", str(fdef["dovi"]),
               "--pipeline", str(args.pipeline), "--dir", str(s.plugins_dir),
               "--hash", "1", "--json", str(jp)]
        lp = run_obj.log(f"format_{fmt}")
        pr = run_proc(cmd, log_path=lp, timeout=args.timeout)
        fields = {"kind": "format", "format": fmt, "engine": "vdlssg", **fdef}
        if not jp.exists():
            run_obj.add_case(f"format.{fmt}", "error", error="perf_fmt 未产出 JSON（见日志）",
                             details={"rc": pr.rc, "tail": pr.tail(12)}, log=lp, **fields)
            continue
        data = json.loads(jp.read_text(encoding="utf-8"))
        hashes = data.get("hashes") or []
        all_hashes[fmt] = hashes
        err = data.get("error")
        frames_ok = data.get("frames_ok", len(hashes))
        ok = (not err) and frames_ok == expected
        metrics = {"frames_ok": frames_ok, "expected_frames": expected, "hashes": len(hashes),
                   "bits": fdef["bits"], "pipeline": args.pipeline}
        case_err = None
        if err:
            case_err = str(err)
        elif not ok:
            case_err = f"frames_ok={frames_ok} != expected={expected}"
        run_obj.add_case(f"format.{fmt}", "ok" if ok else "error", metrics=metrics,
                         details={"rc": pr.rc, "hashes_head": hashes[:1], "perf_fmt_json": str(jp.name)},
                         error=case_err, log=lp, **fields)
    # 跨格式对比：同一位深下改 metadata 不应改变输出 hash；不同位深按预期不同，仅报告
    if len(all_hashes) >= 2:
        names = list(all_hashes)
        same = []
        for i in range(len(names)):
            for j in range(i + 1, len(names)):
                a, b = all_hashes[names[i]], all_hashes[names[j]]
                if a and b and a == b:
                    same.append(f"{names[i]}=={names[j]}")
        run_obj.add_note("跨格式输出 hash 相同的组合（元数据/位深未改变实际输出）：" + ("; ".join(same) if same else "无"))


def run(args, run_obj):
    s = get_settings()
    run_obj.params = {
        "mode": args.mode, "a": args.a, "b": args.b, "width": args.width, "height": args.height,
        "raw_format": args.raw_format, "frames": args.frames, "multi": args.multi, "tolerance": args.tolerance,
        "engine": args.engine, "path": args.path, "engines": args.engines, "paths": args.paths,
        "formats": args.formats, "pipeline": args.pipeline, "clip": args.clip, "start": args.start,
    }
    if args.mode == "rawdiff":
        _mode_rawdiff(args, run_obj, s)
    elif args.mode == "hash":
        _mode_hash(args, run_obj, s)
    elif args.mode == "determinism":
        _mode_determinism(args, run_obj, s)
    elif args.mode == "format":
        _mode_format(args, run_obj, s)
    return run_obj.finish()
