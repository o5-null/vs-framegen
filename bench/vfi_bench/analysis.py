"""性能分析：nvidia-smi GPU 采样、Nsight Systems 剖析、mpv 线程流水线巡检、结果对比。"""
from __future__ import annotations

import json
import os
import re
import statistics
import subprocess
import sys
import threading
import time
from pathlib import Path

from .config import get_settings
from .proc import run as run_proc
from .result import load_result, slug

SMI_QUERY = "timestamp,utilization.gpu,memory.used,power.draw,clocks.sm,temperature.gpu"


def _stats(vals: list[float]) -> dict:
    if not vals:
        return {}
    s = sorted(vals)
    return {
        "mean": round(sum(s) / len(s), 3),
        "median": round(statistics.median(s), 3),
        "min": round(s[0], 3),
        "max": round(s[-1], 3),
        "p95": round(s[min(len(s) - 1, int(len(s) * 0.95))], 3),
    }


def _clean_cmd(cmd: list[str]) -> list[str]:
    if cmd and cmd[0] == "--":
        cmd = cmd[1:]
    return cmd


# --------------------------------------------------------------------------- gpu-sample

def _run_gpu_sample(args, run_obj, s):
    name = args.out_name or "gpu-sample"
    if not s.nvidia_smi:
        run_obj.add_case(name, "error", error="找不到 nvidia-smi")
        return
    cmd = _clean_cmd(args.cmd)
    if not cmd:
        run_obj.add_case(name, "error", error="没有要给 gpu-sample 包裹的命令（写在 -- 之后）")
        return
    smi_cmd = [s.nvidia_smi, "-lms", str(args.interval), "--query-gpu=" + SMI_QUERY,
               "--format=csv,noheader,nounits"]
    lines: list[str] = []
    stop = threading.Event()

    def reader(proc):
        for line in proc.stdout:
            lines.append(line.rstrip("\n"))

    try:
        smi = subprocess.Popen(smi_cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True,
                               encoding="utf-8", errors="replace")
    except Exception as e:  # noqa: BLE001
        run_obj.add_case(name, "error", error=f"启动 nvidia-smi 失败：{e}")
        return
    th = threading.Thread(target=reader, args=(smi,), daemon=True)
    th.start()
    time.sleep(0.35)
    child_log = run_obj.log(f"{name}_command")
    t0 = time.perf_counter()
    rc = None
    try:
        with open(child_log, "w", encoding="utf-8") as lf:
            cp = subprocess.Popen(cmd, stdout=lf, stderr=subprocess.STDOUT, cwd=os.getcwd())
            try:
                rc = cp.wait(timeout=args.timeout)
            except subprocess.TimeoutExpired:
                cp.kill()
                rc = 124
    except Exception as e:  # noqa: BLE001
        rc = 127
        with open(child_log, "a", encoding="utf-8") as lf:
            lf.write(f"\n[启动命令失败] {type(e).__name__}: {e}\n")
    elapsed = time.perf_counter() - t0
    time.sleep(0.2)
    try:
        smi.terminate()
        smi.wait(timeout=5)
    except Exception:
        try:
            smi.kill()
        except Exception:
            pass
    th.join(timeout=2)
    # 解析采样
    rows = []
    for line in lines:
        parts = [p.strip() for p in line.split(",")]
        if len(parts) < 6:
            continue
        try:
            util = float(parts[1]); mem = float(parts[2]); power = float(parts[3])
            clk = float(parts[4]); temp = float(parts[5])
        except ValueError:
            continue
        rows.append({"timestamp": parts[0], "util_gpu": util, "mem_used_mb": mem,
                     "power_w": power, "clk_sm_mhz": clk, "temp_c": temp})
    csv_path = run_obj.path("gpu_samples.csv")
    with open(csv_path, "w", encoding="utf-8") as f:
        f.write("timestamp,util_gpu,mem_used_mb,power_w,clk_sm_mhz,temp_c\n")
        for r in rows:
            f.write(f"{r['timestamp']},{r['util_gpu']},{r['mem_used_mb']},{r['power_w']},{r['clk_sm_mhz']},{r['temp_c']}\n")
    summary = {}
    for key in ("util_gpu", "mem_used_mb", "power_w", "clk_sm_mhz", "temp_c"):
        summary[key] = _stats([r[key] for r in rows])
    metrics = {"rc": rc, "elapsed_s": round(elapsed, 2), "samples": len(rows),
               "interval_ms": args.interval}
    for key, st in summary.items():
        for stat in ("mean", "max", "p95"):
            if stat in st:
                metrics[f"{key}_{stat}"] = st[stat]
    if not rows:
        run_obj.add_case(name, "warn", metrics=metrics, error="没有解析到 nvidia-smi 采样（驱动/查询异常）",
                         details={"smi_cmd": smi_cmd, "smi_lines": len(lines)}, log=child_log)
        return
    run_obj.add_artifact("gpu_samples.csv", csv_path)
    run_obj.add_case(name, "ok" if rc == 0 else "warn", metrics=metrics,
                     details={"cmd": cmd, "smi_cmd": smi_cmd, "summary": summary},
                     log=child_log)


# --------------------------------------------------------------------------- nsys

def _run_nsys(args, run_obj, s):
    name = args.out_name or "nsys"
    if not s.nsys:
        run_obj.add_case(name, "error", error="找不到 nsys（设置 VFI_NSYS 或安装 Nsight Systems）")
        return
    cmd = _clean_cmd(args.cmd)
    if not cmd:
        run_obj.add_case(name, "error", error="没有要给 nsys 包裹的命令（写在 -- 之后）")
        return
    base = run_obj.dir / f"{slug(name)}"
    lp = run_obj.log(name)
    prof_cmd = [s.nsys, "profile", "--trace=cuda", "--force-overwrite=true", "-o", str(base), "--", *cmd]
    pr = run_proc(prof_cmd, cwd=run_obj.dir, timeout=args.timeout, log_path=lp)
    rep = base.with_suffix(".nsys-rep")
    stats_csv = base.with_suffix(".stats.csv")
    metrics = {"rc": pr.rc, "elapsed_s": round(pr.elapsed, 2), "rep_exists": rep.exists()}
    details = {"profile_cmd": prof_cmd, "trace": "cuda"}
    stats_ok = False
    if rep.exists():
        scmd = [s.nsys, "stats", "--report", "cuda_api_sum,cuda_gpu_kern_sum", "--format", "csv",
                "--output", str(stats_csv), str(rep)]
        sp = run_proc(scmd, cwd=run_obj.dir, timeout=max(60, args.timeout or 300),
                      log_path=run_obj.log(f"{name}_stats"))
        stats_ok = sp.rc == 0 and stats_csv.exists()
        metrics["stats_ok"] = stats_ok
        details["stats_cmd"] = scmd
        if stats_csv.exists():
            run_obj.add_artifact(stats_csv.name, stats_csv)
        run_obj.add_artifact(rep.name, rep)
    err = None
    if pr.rc != 0:
        err = f"nsys profile rc={pr.rc}: {pr.tail(6)[-500:]}"
    elif not rep.exists():
        err = "nsys profile 未生成 .nsys-rep"
    elif not stats_ok:
        err = "nsys stats 未生成统计 CSV"
    run_obj.add_case(name, "ok" if err is None else "error", metrics=metrics, details=details, error=err, log=lp)


# --------------------------------------------------------------------------- threadwatch

def _run_threadwatch(args, run_obj, s):
    name = args.out_name or "threadwatch"
    watch = s.root / "tools" / "mpv_threadwatch" / "watch.py"
    py = s.python_vs or sys.executable
    if not watch.exists():
        run_obj.add_case(name, "error", error=f"找不到 {watch}")
        return
    cmd = _clean_cmd(args.cmd)
    if not cmd:
        run_obj.add_case(name, "error", error="没有要给 threadwatch 包裹的命令（写在 -- 之后）")
        return
    out_png = run_obj.path(f"{name}.png")
    out_json = run_obj.path(f"{name}.json")
    out_html = run_obj.path(f"{name}.html")
    wcmd = [py, str(watch), "-t", str(args.seconds), "--warmup", str(args.warmup),
            "-i", str(args.interval), "-o", str(out_png), "--json", str(out_json),
            "--html", str(out_html)]
    if args.title:
        wcmd += ["--title", args.title]
    wcmd += ["--", *cmd]
    lp = run_obj.log(name)
    timeout = args.timeout or (args.seconds + args.warmup + 180)
    pr = run_proc(wcmd, timeout=timeout, log_path=lp)
    artifacts = {}
    for key, p in (("png", out_png), ("json", out_json), ("html", out_html)):
        if p.exists():
            artifacts[key] = p.name
            run_obj.add_artifact(p.name, p)
    metrics = {"rc": pr.rc, "elapsed_s": round(pr.elapsed, 2), "seconds": args.seconds}
    err = None
    if pr.rc != 0:
        err = f"threadwatch rc={pr.rc}: {pr.tail(10)[-700:]}"
    elif not artifacts:
        err = "threadwatch 未产出任何结果文件"
    run_obj.add_case(name, "ok" if err is None else "error", metrics=metrics,
                     details={"cmd": wcmd, "artifacts": artifacts}, error=err, log=lp)


# --------------------------------------------------------------------------- compare

def _numeric(v) -> bool:
    return isinstance(v, (int, float)) and not isinstance(v, bool)


def compare_results(ra: dict, rb: dict, a_label: str = "A", b_label: str = "B") -> dict:
    """比较两份 result payload，返回 markdown、逐用例 delta 行与 matched/only 统计。

    单独抽出供 `analysis --action compare` 与 `batch` 计划复用。
    """
    ma = {}
    for c in ra.get("cases", []):
        ma.setdefault(c.get("name"), []).append(c)
    mb = {}
    for c in rb.get("cases", []):
        mb.setdefault(c.get("name"), []).append(c)
    names = [n for n in ma if n in mb]
    only_a = [n for n in ma if n not in mb]
    only_b = [n for n in mb if n not in ma]
    md = [f"# 对比：{a_label} (A) → {b_label} (B)", "",
          "| 用例 | 指标 | A | B | Δ | Δ% |", "|---|---|---|---|---|---|"]
    rows = []
    for n in names:
        ca_list, cb_list = ma[n], mb[n]
        for idx in range(min(len(ca_list), len(cb_list))):
            ca, cb = ca_list[idx], cb_list[idx]
            A, B = ca.get("metrics") or {}, cb.get("metrics") or {}
            out_metrics = {}
            rows_n = []
            for k in sorted(set(A) & set(B)):
                if not (_numeric(A[k]) and _numeric(B[k])):
                    continue
                delta = round(B[k] - A[k], 4)
                pct = round((B[k] - A[k]) / abs(A[k]) * 100.0, 2) if A[k] else None
                out_metrics[f"{k}_delta"] = delta
                out_metrics[f"{k}_pct"] = pct
                rows_n.append((k, A[k], B[k], delta, pct))
                md.append(f"| {n} | {k} | {A[k]} | {B[k]} | {delta:+} | " + (f"{pct:+.2f}%" if pct is not None else "n/a") + " |")
            if rows_n:
                name_c = n if idx == 0 else f"{n}#{idx+1}"
                rows.append({"name": name_c, "metrics": out_metrics, "rows": rows_n})
    if only_a or only_b:
        md.append("")
        md.append(f"仅在 A：{', '.join(only_a) or '无'}；仅在 B：{', '.join(only_b) or '无'}")
    return {
        "markdown": "\n".join(md) + "\n",
        "summary": {"matched_cases": len(names), "only_in_a": len(only_a), "only_in_b": len(only_b)},
        "only_a": only_a,
        "only_b": only_b,
        "rows": rows,
    }


def _run_compare(args, run_obj, s):
    if not args.a or not args.b:
        run_obj.add_case("compare", "error", error="compare 需要 --a 和 --b（result.json 或结果目录）")
        return
    try:
        ra = load_result(args.a)
        rb = load_result(args.b)
    except Exception as e:  # noqa: BLE001
        run_obj.add_case("compare", "error", error=f"读取结果失败：{e}")
        return
    cmp = compare_results(ra, rb, Path(args.a).name, Path(args.b).name)
    run_obj.params = {"mode": "compare", "a": str(args.a), "b": str(args.b)}
    run_obj.add_case("compare.summary", "ok",
                     metrics=cmp["summary"],
                     details={"only_in_a": cmp["only_a"][:30], "only_in_b": cmp["only_b"][:30]})
    for r in cmp["rows"]:
        run_obj.add_case(r["name"], "ok", metrics=r["metrics"])
    (run_obj.dir / "compare.md").write_text(cmp["markdown"], encoding="utf-8")
    run_obj.add_artifact("compare.md", run_obj.dir / "compare.md")
    run_obj.add_note("Δ% = (B-A)/|A|*100；对比只统计两边都存在的数值指标。")


def run(args, run_obj):
    s = get_settings()
    run_obj.params = {"action": args.action, "out_name": args.out_name, "cmd": args.cmd}
    if args.action == "gpu-sample":
        _run_gpu_sample(args, run_obj, s)
    elif args.action == "nsys":
        _run_nsys(args, run_obj, s)
    elif args.action == "threadwatch":
        _run_threadwatch(args, run_obj, s)
    elif args.action == "compare":
        _run_compare(args, run_obj, s)
    else:
        run_obj.add_case("analysis", "error", error=f"未知 action: {args.action}")
    return run_obj.finish()
