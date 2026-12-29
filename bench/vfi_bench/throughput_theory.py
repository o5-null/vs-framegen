"""吞吐 · 理论性能：VS 端到端（perf_ab）、原始传输（gpu_xfer_4k）与插件 breakdown。"""
from __future__ import annotations

import json
import re
import statistics
from pathlib import Path

from .config import get_settings
from .proc import run as run_proc
from .sampling import analyze_samples, samples_from_pairs, write_samples_csv

ENGINES = ("vdlssg", "vvfg", "vxessfg")
PATHS = ("cpu", "gpu")

# 插件日志：vvfg 新格式（每帧一行 kv），vdlssg 旧格式（只有总 ms）
_KV_MULTI = re.compile(r"\b(eval|up|rb|gpu|cp|wall)_ms=([0-9.]+)")
_OLD_MS = re.compile(r"\[(?:vdlssg|vvfg|vxessfg)\]\s+frame\s+\d+.*?:\s*([0-9.]+)\s*ms")


def parse_plugin_log(text: str) -> dict | None:
    """从 perf_ab --log 1 的 stderr 中提取各段 ms 中位数。"""
    rows = []
    for line in text.splitlines():
        pairs = _KV_MULTI.findall(line)
        if pairs:
            rows.append({k: float(v) for k, v in pairs})
            continue
        m = _OLD_MS.search(line)
        if m:
            rows.append({"total": float(m.group(1))})
    if not rows:
        return None
    out = {}
    for key in rows[0]:
        vals = [r[key] for r in rows if key in r]
        if vals:
            out[f"{key}_ms_median"] = round(statistics.median(vals), 3)
            out[f"{key}_ms_min"] = round(min(vals), 3)
    out["log_frames"] = len(rows)
    if "eval_ms_median" in out and out["eval_ms_median"] > 0:
        out["engine_only_gen_fps"] = round(1000.0 / out["eval_ms_median"], 2)
    return out


def normalize_ab(result: dict, multi: int) -> dict:
    """把 perf_ab 的 JSON 折算成统一指标（每生成帧 / 每对 / 输出 fps / 源 fps）。"""
    mean = float(result.get("ms_per_frame") or 0.0)
    median = float(result.get("ms_per_generated") or 0.0)
    pas = result.get("passthru") or {}
    pas_mean = float(pas.get("mean") or 0.0) if pas else 0.0
    pair = (multi - 1) * mean + pas_mean
    if pair <= 0:
        pair = mean * max(1, multi - 1) or mean
    out_fps = (1000.0 * multi / pair) if pair > 0 else 0.0
    src_fps = (1000.0 / pair) if pair > 0 else 0.0
    metrics = {
        "ms_per_gen_mean": round(mean, 3),
        "ms_per_gen_median": round(median, 3),
        "ms_per_pair": round(pair, 3),
        "out_fps": round(out_fps, 2),
        "src_fps": round(src_fps, 2),
        "first_ms": round(float(result.get("first_ms") or 0.0), 2),
        "x_src_24fps": round(out_fps / 24.0, 2),
    }
    if pas:
        metrics["passthru_ms"] = round(pas_mean, 3)
    return metrics


def _attach_samples(run_obj, metrics, details, stem, data, multi):
    """把 worker/perf_ab 的 100ms 采样序列落成 CSV，并追加预热/稳态指标。"""
    pairs = data.get("samples") if isinstance(data, dict) else None
    if not pairs:
        return
    series = samples_from_pairs(pairs)
    if not series:
        return
    an = analyze_samples(series, multi)
    for k in ("samples_n", "duration_s", "total_out_frames", "overall_out_fps",
              "warmup_s", "warmup_frames", "steady_s", "steady_frames",
              "steady_out_fps", "steady_src_fps", "settled"):
        if an.get(k) is not None:
            metrics[k] = an[k]
    csvp = run_obj.path("raw", f"{stem}_samples.csv")
    write_samples_csv(csvp, series)
    details["samples"] = (str(csvp.relative_to(run_obj.dir))
                          if csvp.is_relative_to(run_obj.dir) else str(csvp))


def _engine_case(run_obj, s, args, engine, path, multi, log_on, repeat_idx=0):
    r_suf = f".r{repeat_idx}" if repeat_idx else ""
    name = (f"vs.{engine}.{path}" if multi == 2 else f"vs.{engine}.{path}.m{multi}") + r_suf
    jp = run_obj.path("raw", f"perf_ab_{engine}_{path}{'' if multi == 2 else '_m%d' % multi}{'_r%d' % repeat_idx if repeat_idx else ''}.json")
    cmd = [s.python_vs, str(s.root / "vk-interop" / "test" / "perf_ab.py"),
           engine, path, str(args.frames), str(s.plugins_dir),
           "--multi", str(multi), "--json", str(jp), "--log", "1" if log_on else "0"]
    if args.w:
        cmd += ["--w", str(args.w)]
    if args.h:
        cmd += ["--h", str(args.h)]
    if args.clip:
        cl = Path(args.clip)
        if not cl.exists() and args.clip in s.clips:
            cl = s.clips[args.clip]
        if cl.exists():
            cmd += ["--clip", str(cl)]
    elif "perf_ab" in s.clips:
        cmd += ["--clip", str(s.clips["perf_ab"])]
    if args.start:
        cmd += ["--start", str(args.start)]
    if args.lanes is not None and engine == "vvfg":
        cmd += ["--lanes", str(args.lanes)]
    if args.tag:
        cmd += ["--tag", str(args.tag)]
    lp = run_obj.log(name)
    env_over = getattr(args, "env_overrides", None) or None
    res = run_proc(cmd, timeout=args.timeout, log_path=lp, env=env_over)
    data = None
    if jp.exists():
        try:
            data = json.loads(jp.read_text(encoding="utf-8"))
        except Exception as e:  # noqa: BLE001
            run_obj.add_case(name, "error", details={"stage": "json"}, error=f"解析 perf_ab JSON 失败: {e}", log=lp, **{"engine": engine, "path": path, "multi": multi})
            return
    if data is None:
        err = res.err or res.out or f"rc={res.rc}"
        run_obj.add_case(name, "error", details={"rc": res.rc, "elapsed": round(res.elapsed, 2)},
                         error=f"perf_ab 未产出 JSON：{err[-800:]}", log=lp,
                         **{"engine": engine, "path": path, "multi": multi})
        return
    metrics = normalize_ab(data, multi)
    if log_on:
        parsed = parse_plugin_log(res.err + "\n" + res.out)
        if parsed:
            metrics.update(parsed)
    status = "ok" if res.rc in (0,) else "warn"
    details = {"rc": res.rc, "elapsed_s": round(res.elapsed, 2), "size": data.get("size"),
               "cli": cmd[2:],
               "env": {k: v for k, v in (env_over or {}).items() if v is not None},
               "json": str(jp.relative_to(run_obj.dir)) if jp.is_relative_to(run_obj.dir) else str(jp)}
    _attach_samples(run_obj, metrics, details, f"{engine}_{path}" + (f"_m{multi}" if multi != 2 else "")
                    + (f"_r{repeat_idx}" if repeat_idx else ""),
                    data, multi)
    run_obj.add_case(name, status=status, metrics=metrics, details=details,
                     log=lp, **{"engine": engine, "path": path, "multi": multi, "size": data.get("size")})


def _steady_case(run_obj, s, args, engine, path, multi, repeat_idx=0):
    """定长稳态吞吐：调用 workers/steady_bench.py（目前仅 vvfg），`--steady-seconds > 0` 时使用。

    与 perf_ab 相同的源帧构造/预热口径（首帧 + 2 对预热），之后用 std.Loop 的长 clip
    连续请求 fram度满 `--steady-seconds` 秒，取热稳态统计；可指定 `--plugins-dir` 对比
    新旧 DLL、`--pix yuv10` 测 10-bit 源。
    """
    name = f"vs.{engine}.{path}.steady" if multi == 2 else f"vs.{engine}.{path}.steady.m{multi}"
    if repeat_idx:
        name += f".r{repeat_idx}"
    if engine != "vvfg":
        run_obj.add_case(name, "error", error="稳态模式当前仅支持 vvfg", **{"engine": engine, "path": path, "multi": multi})
        return
    worker = s.root / "bench" / "vfi_bench" / "workers" / "steady_bench.py"
    suf = "" if multi == 2 else "_m%d" % multi
    suf += "_r%d" % repeat_idx if repeat_idx else ""
    jp = run_obj.path("raw", f"steady_{engine}_{path}{suf}.json")
    dp = run_obj.path("raw", f"steady_{engine}_{path}{suf}_dump.json")
    cmd = [s.python_vs, str(worker), path, str(s.plugins_dir),
           "--pix", str(getattr(args, "pix", "yuv8")), "--multi", str(multi),
           "--seconds", str(getattr(args, "steady_seconds", 60.0)),
           "--json", str(jp), "--dump", str(dp)]
    if args.w:
        cmd += ["--w", str(args.w)]
    if args.h:
        cmd += ["--h", str(args.h)]
    if args.clip:
        cl = Path(args.clip)
        if not cl.exists() and args.clip in s.clips:
            cl = s.clips[args.clip]
        if cl.exists():
            cmd += ["--clip", str(cl)]
    elif "perf_ab" in s.clips:
        cmd += ["--clip", str(s.clips["perf_ab"])]
    if args.start:
        cmd += ["--start", str(args.start)]
    if args.lanes is not None:
        cmd += ["--lanes", str(args.lanes)]
    if args.tag:
        cmd += ["--tag", str(args.tag)]
    lp = run_obj.log(name)
    env_over = getattr(args, "env_overrides", None) or None
    res = run_proc(cmd, timeout=args.timeout, log_path=lp, env=env_over)
    data = None
    if jp.exists():
        try:
            data = json.loads(jp.read_text(encoding="utf-8"))
        except Exception as e:  # noqa: BLE001
            run_obj.add_case(name, "error", details={"stage": "json"}, error=f"解析 steady JSON 失败: {e}", log=lp,
                             **{"engine": engine, "path": path, "multi": multi})
            return
    if data is None:
        err = res.err or res.out or f"rc={res.rc}"
        run_obj.add_case(name, "error", details={"rc": res.rc, "elapsed": round(res.elapsed, 2)},
                         error=f"steady_bench 未产出 JSON：{err[-800:]}", log=lp,
                         **{"engine": engine, "path": path, "multi": multi})
        return
    pair_mean = float(data.get("ms_pair_mean") or 0.0)
    out_fps = float(data.get("out_fps") or 0.0)
    metrics = {
        "ms_per_gen_mean": round(float(data.get("ms_per_gen_mean") or 0.0), 3),
        "ms_per_gen_median": round(float(data.get("ms_per_gen_median") or 0.0), 3),
        "ms_per_pair": round(pair_mean, 3),
        "ms_pair_mean": round(pair_mean, 3),
        "ms_pair_median": round(float(data.get("ms_pair_median") or 0.0), 3),
        "ms_pair_p95": round(float(data.get("ms_pair_p95") or 0.0), 3),
        "out_fps": round(out_fps, 2),
        "src_fps": round(1000.0 / pair_mean, 2) if pair_mean > 0 else 0.0,
        "x_src_24fps": round(out_fps / 24.0, 2),
        "first_ms": round(float(data.get("first_ms") or 0.0), 2),
        "steady_seconds": data.get("seconds_actual"),
        "pairs_n": data.get("pairs_n"),
    }
    if data.get("passthru_ms_mean") is not None:
        metrics["passthru_ms"] = round(float(data["passthru_ms_mean"]), 3)
    if data.get("after5s_out_fps") is not None:
        metrics["after5s_out_fps"] = round(float(data["after5s_out_fps"]), 2)
    status = "ok" if res.rc in (0,) else "warn"
    details = {"rc": res.rc, "elapsed_s": round(res.elapsed, 2), "size": data.get("size"),
               "pix": data.get("pix"), "steady_seconds_target": data.get("seconds_target"),
               "segments_10s": data.get("segments_10s"),
               "cli": cmd[2:],
               "env": {k: v for k, v in (env_over or {}).items() if v is not None},
               "json": str(jp.relative_to(run_obj.dir)) if jp.is_relative_to(run_obj.dir) else str(jp)}
    _attach_samples(run_obj, metrics, details,
                    f"steady_{engine}_{path}" + (f"_m{multi}" if multi != 2 else "")
                    + (f"_r{repeat_idx}" if repeat_idx else ""),
                    data, multi)
    run_obj.add_case(name, status=status, metrics=metrics, details=details,
                     log=lp, **{"engine": engine, "path": path, "multi": multi, "size": data.get("size")})


def _transfer_case(run_obj, s, args):
    script = s.root / "vk-interop" / "test" / "gpu_xfer_4k.py"
    if not s.python_vs or not script.exists():
        run_obj.add_case("transfer", "error", error="缺少 python_vs 或 vk-interop/test/gpu_xfer_4k.py")
        return
    w, h = (int(x) for x in args.transfer_size.lower().split("x"))
    clip = None
    if args.transfer_clip:
        clip = Path(args.transfer_clip)
    else:
        for cand in ("2160p_vp9_yuv420p_8bit_sdr_189s_mtx_vp9_2160p.mkv",):
            p = s.data_dir / "media" / "codec" / cand
            if p.exists():
                clip = p
                break
        if clip is None:
            clip = s.clips.get("perf_ab")
    if clip is None:
        run_obj.add_case("transfer", "error", error="没有可用的传输测试片")
        return
    cmd = [s.python_vs, str(script), str(w), str(h), str(args.transfer_frames), str(clip), str(args.transfer_start)]
    lp = run_obj.log("transfer")
    res = run_proc(cmd, timeout=args.timeout, log_path=lp)
    text = res.out + "\n" + res.err
    rows = re.findall(r"^(\S+)\s+mean\s+([\d.]+)\s+median\s+([\d.]+)\s+min\s+([\d.]+)\s+max\s+([\d.]+)\s+ms/frame", text, re.M)
    derived = re.search(r"derived:\s*upload-only\s*~\s*(-?[\d.]+)\s*ms,\s*download-only\s*~\s*(-?[\d.]+)\s*ms,\s*blur-only\s*~\s*(-?[\d.]+)\s*ms", text)
    if not rows:
        run_obj.add_case("transfer", "error", details={"rc": res.rc, "tail": res.tail(15)},
                         error="gpu_xfer_4k 没有输出可解析的时延行", log=lp, **{"kind": "transfer", "size": f"{w}x{h}"})
        return
    metrics = {}
    mean_by = {}
    for lead, mean, median, _mn, _mx in rows:
        key = re.sub(r"[^0-9A-Za-z]+", "_", lead).strip("_")
        metrics[f"{key}_mean_ms"] = round(float(mean), 3)
        metrics[f"{key}_median_ms"] = round(float(median), 3)
        mean_by[lead] = float(mean)
    if derived:
        up, down, blur = (float(x) for x in derived.groups())
        metrics.update({"upload_only_ms": round(up, 3), "download_only_ms": round(down, 3), "blur_only_ms": round(blur, 3)})
        frame_bytes = w * h * 3 // 2  # yuv420p 8bit
        for k, ms in (("upload", up), ("download", down)):
            if ms > 0:
                metrics[f"{k}_gbps"] = round(frame_bytes / (ms / 1000.0) / 1e9, 3)
    metrics["frames"] = args.transfer_frames
    run_obj.add_case("transfer", "ok" if res.rc == 0 else "warn", metrics=metrics,
                     details={"rc": res.rc, "size": f"{w}x{h}", "clip": str(clip), "cli": cmd[2:]},
                     log=lp, **{"kind": "transfer", "size": f"{w}x{h}"})


def execute(args, run_obj):
    """执行理论吞吐用例（不落盘），供 throughput --mode both 合并结果。"""
    s = get_settings()
    steady_s = float(getattr(args, "steady_seconds", 0.0) or 0.0)
    repeats = max(1, int(getattr(args, "repeat", 1) or 1))
    pd = getattr(args, "plugins_dir", None)
    if pd:
        s.plugins_dir = Path(pd).resolve()
    env_over = getattr(args, "env_overrides", None) or {}
    run_obj.params = {
        "mode": "theory", "backend": args.backend, "engines": args.engines, "paths": args.paths,
        "frames": args.frames, "multi": args.multi, "w": args.w, "h": args.h, "lanes": args.lanes,
        "log_split": args.log_split, "transfer_size": args.transfer_size,
        "steady_seconds": steady_s, "pix": getattr(args, "pix", "yuv8"), "repeat": repeats,
        "plugins_dir": str(s.plugins_dir),
        "env": {k: v for k, v in env_over.items() if v is not None},
    }
    if args.backend in ("vs", "all"):
        if not s.python_vs:
            run_obj.add_case("vs", "error", error="缺少带 VapourSynth 的 python（VFI_PY_VS 或 .venv）")
        else:
            n_rep = repeats
            for r_i in range(n_rep):
                idx = (r_i + 1) if n_rep > 1 else 0
                for engine in args.engines:
                    for path in args.paths:
                        if steady_s > 0 and engine == "vvfg":
                            _steady_case(run_obj, s, args, engine, path, args.multi, idx)
                        else:
                            _engine_case(run_obj, s, args, engine, path, args.multi, args.log_split, idx)
    if args.backend in ("transfer", "all"):
        _transfer_case(run_obj, s, args)


def run(args, run_obj):
    execute(args, run_obj)
    return run_obj.finish()
