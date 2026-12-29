"""基准测试：统一调用 bench/src 既有 8 引擎流程，结果归档到运行目录。"""
from __future__ import annotations

import json
from pathlib import Path

from .config import get_settings
from .proc import run as run_proc

BENCH_SRC = "src"
BENCH_RESULTS = "results"


def _bench_env(s) -> dict:
    return {"VFI_ROOT": str(s.root), "VFI_DATA": str(s.data_dir / "engines")}


def _run_script(run_obj, s, name, argv, timeout, cwd_extra=None):
    if not s.python_bench:
        run_obj.add_case(name, "error", error="缺少 python_bench（numpy/cv2/matplotlib）")
        return None
    script = s.root / "bench" / BENCH_SRC / name
    if not script.exists():
        run_obj.add_case(name, "error", error=f"脚本不存在：{script}")
        return None
    cmd = [s.python_bench, str(script), *argv]
    lp = run_obj.log(name)
    pr = run_proc(cmd, cwd=s.root / "bench", env=_bench_env(s), timeout=timeout, log_path=lp)
    return pr, lp, cmd


def _run_throughput(run_obj, s, args):
    argv = []
    if args.engines:
        argv += list(args.engines)
    if args.res:
        argv += ["--res", ",".join(args.res)]
    if args.force:
        argv.append("--force")
    res = _run_script(run_obj, s, "run_throughput.py", argv, args.timeout)
    if not res:
        return
    pr, lp, cmd = res
    rp = s.root / "bench" / BENCH_RESULTS / "throughput.json"
    if pr.rc != 0:
        run_obj.add_case("benchmark.throughput", "error", error=f"run_throughput rc={pr.rc}: {pr.tail(8)[-600:]}",
                         details={"cmd": cmd}, log=lp)
        return
    if not rp.exists():
        run_obj.add_case("benchmark.throughput", "error", error=f"未生成 {rp}", log=lp)
        return
    data = json.loads(rp.read_text(encoding="utf-8"))
    runs = data.get("runs") or []
    engines = sorted({r.get("engine") for r in runs})
    best = min((r.get("ms_per_pair", 1e9) for r in runs), default=None)
    metrics = {"runs": len(runs), "engines": len(engines), "resolutions": len({r.get("res") for r in runs}),
               "best_ms_per_pair": round(best, 3) if best is not None else None}
    run_obj.add_case("benchmark.throughput", "ok", metrics=metrics,
                     details={"engines": engines, "meta": data.get("meta"), "cmd": cmd}, log=lp,
                     **{"kind": "benchmark"})
    run_obj.add_artifact("throughput.json", rp)
    # 同时把每个 (engine,res) 摘要成用例（数量随矩阵变化，供 compare）
    for r in runs:
        m = {"ms_per_pair": r.get("ms_per_pair"), "src_fps": round(1000.0 / r["ms_per_pair"], 2) if r.get("ms_per_pair") else None,
             "out_fps": round(2000.0 / r["ms_per_pair"], 2) if r.get("ms_per_pair") else None}
        run_obj.add_case(f"bench8.{r.get('engine')}.{r.get('res')}", "ok" if r.get("ms_per_pair") else "warn",
                         metrics={k: v for k, v in m.items() if v is not None},
                         details={"w": r.get("w"), "h": r.get("h"), "samples": r.get("samples"), "host": r.get("host")},
                         **{"kind": "bench8", "engine": r.get("engine"), "res": r.get("res")})


def _run_quality(run_obj, s, args):
    argv = []
    if args.engines:
        argv += list(args.engines)
    if args.force:
        argv.append("--force")
    res = _run_script(run_obj, s, "run_quality.py", argv, args.timeout)
    if not res:
        return
    pr, lp, cmd = res
    rp = s.root / "bench" / BENCH_RESULTS / "quality.json"
    if pr.rc != 0:
        run_obj.add_case("benchmark.quality", "error", error=f"run_quality rc={pr.rc}: {pr.tail(8)[-600:]}",
                         details={"cmd": cmd}, log=lp)
        return
    if not rp.exists():
        run_obj.add_case("benchmark.quality", "error", error=f"未生成 {rp}", log=lp)
        return
    data = json.loads(rp.read_text(encoding="utf-8"))
    pm = data.get("per_method") or {}
    for engine, m in pm.items():
        metrics = {k: v for k, v in m.items() if isinstance(v, (int, float)) and not isinstance(v, bool)}
        run_obj.add_case(f"quality.{engine}", "ok", metrics=metrics, **{"kind": "bench8_quality", "engine": engine})
    run_obj.add_artifact("quality.json", rp)
    run_obj.add_case("benchmark.quality", "ok", metrics={"engines": len(pm), "source": data.get("source", "")},
                     details={"cmd": cmd}, log=lp, **{"kind": "benchmark"})


def _run_simple(run_obj, s, args, script, name, argv=None):
    res = _run_script(run_obj, s, script, list(argv or []), args.timeout)
    if not res:
        return
    pr, lp, cmd = res
    run_obj.add_case(name, "ok" if pr.rc == 0 else "error",
                     metrics={"rc": pr.rc, "elapsed_s": round(pr.elapsed, 2)},
                     error=None if pr.rc == 0 else f"{script} rc={pr.rc}: {pr.tail(8)[-600:]}",
                     details={"cmd": cmd}, log=lp, **{"kind": "benchmark"})


def _status(run_obj, s):
    tp = s.root / "bench" / BENCH_RESULTS / "throughput.json"
    qp = s.root / "bench" / BENCH_RESULTS / "quality.json"
    if tp.exists():
        data = json.loads(tp.read_text(encoding="utf-8"))
        runs = data.get("runs") or []
        for r in runs:
            ms = r.get("ms_per_pair")
            run_obj.add_case(f"status.throughput.{r.get('engine')}.{r.get('res')}", "ok" if ms else "warn",
                             metrics={"ms_per_pair": ms, "src_fps": round(1000.0 / ms, 2) if ms else None,
                                      "out_fps": round(2000.0 / ms, 2) if ms else None},
                             details={"w": r.get("w"), "h": r.get("h"), "host": r.get("host")},
                             **{"kind": "bench8", "engine": r.get("engine"), "res": r.get("res")})
        run_obj.add_note(f"throughput.json：{len(runs)} 条 ({len({r.get('engine') for r in runs})} 引擎)")
    else:
        run_obj.add_case("status.throughput", "warn", error="results/throughput.json 不存在")
    if qp.exists():
        data = json.loads(qp.read_text(encoding="utf-8"))
        for engine, m in (data.get("per_method") or {}).items():
            run_obj.add_case(f"status.quality.{engine}", "ok",
                             metrics={k: v for k, v in m.items() if isinstance(v, (int, float)) and not isinstance(v, bool)},
                             **{"kind": "bench8_quality", "engine": engine})
    else:
        run_obj.add_case("status.quality", "warn", error="results/quality.json 不存在")


def run(args, run_obj):
    s = get_settings()
    run_obj.params = {"what": args.what, "engines": args.engines, "res": args.res, "force": args.force}
    what = args.what
    if what == "status":
        _status(run_obj, s)
        return run_obj.finish()
    if what in ("throughput", "all"):
        _run_throughput(run_obj, s, args)
    if what in ("quality", "all"):
        _run_quality(run_obj, s, args)
    if what in ("metrics", "all"):
        _run_simple(run_obj, s, args, "metrics.py", "benchmark.metrics")
        mp = s.root / "bench" / BENCH_RESULTS / "metrics.json"
        if mp.exists():
            run_obj.add_artifact("metrics.json", mp)
    if what in ("charts", "all"):
        _run_simple(run_obj, s, args, "make_charts.py", "benchmark.charts")
        cdir = s.root / "bench" / BENCH_RESULTS / "charts"
        if cdir.exists():
            for p in sorted(cdir.glob("*")):
                if p.is_file():
                    run_obj.add_artifact(p.name, p)
    if what in ("compare", "all"):
        _run_simple(run_obj, s, args, "make_compare.py", "benchmark.compare")
        for nm in ("compare.md", "compare.png"):
            p = s.root / "bench" / BENCH_RESULTS / nm
            if p.exists():
                run_obj.add_artifact(nm, p)
    if what == "pv_compare":
        argv = ["--force"] if args.force else []
        _run_simple(run_obj, s, args, "make_pv_compare.py", "benchmark.pv_compare", argv)
    return run_obj.finish()
