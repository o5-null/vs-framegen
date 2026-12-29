"""批量计划：按 JSON 计划批量执行多个 throughput 运行，并自动生成 A/B 对比。

替代一次性 PowerShell / Python 批量脚本（如 _scratch 下的 batch1.ps1）：
- 计划里声明 vars（可 --var KEY=VALUE 覆盖）、defaults.args/env、runs[{label,args,env}]；
- 每个 run 调用独立子进程 `vfi.py <suite> ... --out-dir runs/<label> --tag <label>`；
- plan.compare（省略时若恰好 2 个 run 自动两两对比）调用 analysis.compare_results
  生成 reply 级 `compare.md`，并把每个 run 的 rc/用例统计写入 result.json。
"""
from __future__ import annotations

import json
import re
import shlex
import subprocess
import sys
import time
from pathlib import Path

from .analysis import compare_results
from .config import ROOT
from .proc import run as run_proc
from .result import load_result, slug

_VAR_RE = re.compile(r"\$\{([A-Za-z_][A-Za-z0-9_]*)\}")


def _subst(value, variables: dict, where: str):
    if isinstance(value, str):
        def repl(m):
            k = m.group(1)
            if k not in variables:
                raise ValueError(f"计划变量未定义：{k}（位置：{where}；可用 vars 或 --var {k}=... 定义）")
            return str(variables[k])
        return _VAR_RE.sub(repl, value)
    if isinstance(value, list):
        return [_subst(v, variables, where) for v in value]
    if isinstance(value, dict):
        return {_subst(str(k), variables, where): _subst(v, variables, where) for k, v in value.items()}
    return value


def _as_args(value, where: str) -> list[str]:
    if value is None:
        return []
    if isinstance(value, str):
        return shlex.split(value)
    if isinstance(value, list):
        return [str(x) for x in value]
    raise ValueError(f"{where} 必须是字符串或字符串数组")


def _as_env(value, variables: dict, where: str) -> dict:
    if value is None:
        return {}
    if not isinstance(value, dict):
        raise ValueError(f"{where} 必须是对象（KEY: VALUE）")
    out = {}
    for k, v in value.items():
        key = _subst(str(k), variables, where)
        if v is None:
            out[key] = None
        else:
            out[key] = _subst(str(v), variables, where)
    return out


def load_plan(path: Path, cli_vars: dict | None = None) -> dict:
    """读取并校验计划 JSON，展开 vars / 默认值 / compare 配对。"""
    if not path.exists():
        raise FileNotFoundError(f"计划文件不存在：{path}")
    raw = json.loads(path.read_text(encoding="utf-8-sig"))
    if not isinstance(raw, dict):
        raise ValueError("计划根节点必须是 JSON 对象")
    plan_dir = path.resolve().parent
    variables = {"root": str(ROOT), "plan_dir": str(plan_dir)}
    for k, v in (raw.get("vars") or {}).items():
        variables[str(k)] = v
    for k, v in (cli_vars or {}).items():
        variables[str(k)] = "" if v is None else v

    suite = str(raw.get("suite") or "throughput")
    defaults = raw.get("defaults") or {}
    if not isinstance(defaults, dict):
        raise ValueError("defaults 必须是对象")
    default_args = _as_args(defaults.get("args"), "defaults.args")
    default_env = _as_env(defaults.get("env"), variables, "defaults.env")

    runs_raw = raw.get("runs")
    if not isinstance(runs_raw, list) or not runs_raw:
        raise ValueError("计划缺少非空 runs 数组")
    runs = []
    labels = []
    for i, item in enumerate(runs_raw):
        if not isinstance(item, dict):
            raise ValueError(f"runs[{i}] 必须是对象")
        label = str(item.get("label") or "").strip()
        if not label:
            raise ValueError(f"runs[{i}] 缺少 label")
        if label in labels:
            raise ValueError(f"runs 中 label 重复：{label}")
        labels.append(label)
        args = default_args + _as_args(item.get("args"), f"runs[{label}].args")
        env = {**default_env, **_as_env(item.get("env"), variables, f"runs[{label}].env")}
        runs.append({
            "label": label,
            "args": [_subst(a, variables, f"runs[{label}].args") for a in args],
            "env": env,
            "description": str(item.get("description") or ""),
            "out_dir": f"runs/{slug(label)}",
        })

    comps_raw = raw.get("compare")
    if comps_raw is None:
        comps_raw = []
        if len(labels) == 2:
            comps_raw = [{"a": labels[0], "b": labels[1], "label": f"{labels[0]}-to-{labels[1]}"}]
    comparisons = []
    for i, item in enumerate(comps_raw):
        if isinstance(item, (list, tuple)) and len(item) == 2:
            a, b, label = str(item[0]), str(item[1]), None
        elif isinstance(item, dict):
            a, b, label = str(item.get("a") or ""), str(item.get("b") or ""), item.get("label")
        else:
            raise ValueError(f"compare[{i}] 须为 [a,b] 或 {{a,b,label}}")
        if a not in labels or b not in labels:
            raise ValueError(f"compare[{i}] 引用了不存在的 label：a={a!r} b={b!r}（可用：{', '.join(labels)}）")
        comparisons.append({"a": a, "b": b, "label": str(label or f"{a}-to-{b}")})

    return {
        "path": str(path.resolve()),
        "name": str(raw.get("name") or path.stem),
        "suite": suite,
        "vars": variables,
        "runs": runs,
        "compare": comparisons,
    }


def _cmdline(cmd: list[str]) -> str:
    try:
        return subprocess.list2cmdline(cmd)
    except Exception:  # noqa: BLE001
        return " ".join(cmd)


def _build_cmd(plan: dict, run: dict, run_obj) -> tuple[list[str], Path]:
    sub_dir = run_obj.dir / run["out_dir"]
    sub_dir.mkdir(parents=True, exist_ok=True)
    cmd = [sys.executable, str(ROOT / "bench" / "vfi.py"), plan["suite"], *run["args"],
           "--out-dir", str(sub_dir), "--tag", run["label"]]
    return cmd, sub_dir


def run(args, run_obj):
    """执行 batch 计划（dry-run 只解析命令并按 run 落虚拟用例）。"""
    cli_vars = dict(getattr(args, "var", None) or [])
    plan = load_plan(Path(args.plan), cli_vars)
    dry = bool(getattr(args, "dry_run", False))
    run_obj.params = {
        "action": "batch", "plan": plan["path"], "plan_name": plan["name"],
        "suite": plan["suite"], "vars": {k: v for k, v in plan["vars"].items() if k not in ("root", "plan_dir")},
        "runs": [r["label"] for r in plan["runs"]], "dry_run": dry,
        "compare": plan["compare"],
    }
    results: dict[str, dict] = {}
    total = len(plan["runs"])
    for i, run in enumerate(plan["runs"], 1):
        label = run["label"]
        cmd, sub_dir = _build_cmd(plan, run, run_obj)
        env_desc = {k: v for k, v in run["env"].items()}
        if dry:
            print(f"[dry-run {i}/{total}] {label}: {_cmdline(cmd)}", flush=True)
            if env_desc:
                print("    env " + json.dumps(env_desc, ensure_ascii=False), flush=True)
            run_obj.add_case(f"run.{label}", "ok", metrics={"dry_run": 1},
                             details={"cmd": cmd, "env": env_desc, "out_dir": run["out_dir"]})
            continue

        print(f"[batch {i}/{total}] {label} ...", flush=True)
        lp = run_obj.log(f"batch_{label}")
        t0 = time.perf_counter()
        pr = run_proc(cmd, cwd=str(ROOT), env=run["env"] or None,
                      timeout=getattr(args, "timeout", 7200), log_path=lp)
        elapsed = round(time.perf_counter() - t0, 2)
        res_path = sub_dir / "result.json"
        if not res_path.exists() or not pr.ok:
            fail = run_obj.add_case(
                f"run.{label}", "error",
                metrics={"rc": pr.rc, "elapsed_s": elapsed, "timed_out": pr.timed_out},
                details={"cmd": cmd, "env": env_desc, "out_dir": run["out_dir"]},
                error=(pr.tail(12) if pr.rc != 0 or pr.timed_out else "子运行未产出 result.json"),
                log=lp,
            )
            print(f"    [ERR] rc={pr.rc} elapsed={elapsed}s", flush=True)
            continue
        payload = load_result(sub_dir)
        results[label] = payload
        cases = payload.get("cases") or []
        n_ok = sum(1 for c in cases if c.get("status") == "ok")
        n_warn = sum(1 for c in cases if c.get("status") == "warn")
        n_err = sum(1 for c in cases if c.get("status") == "error")
        err_names = [c.get("name") for c in cases if c.get("status") == "error"]
        status = "ok" if (pr.rc == 0 and n_err == 0) else "error"
        err_text = None
        if status == "error":
            err_text = (f"子运行 rc={pr.rc}，error 用例：" + ", ".join(str(x) for x in err_names[:8])) if err_names else f"子运行 rc={pr.rc}"
        run_obj.add_case(
            f"run.{label}", status,
            metrics={"rc": pr.rc, "elapsed_s": elapsed, "cases": len(cases),
                     "cases_ok": n_ok, "cases_warn": n_warn, "cases_error": n_err},
            details={"cmd": cmd, "env": env_desc, "out_dir": run["out_dir"],
                     "sub_result": str(res_path.relative_to(run_obj.dir)) if res_path.is_relative_to(run_obj.dir) else str(res_path)},
            error=err_text, log=lp,
        )
        print(f"    {status} cases={len(cases)} (ok={n_ok}, warn={n_warn}, err={n_err}) elapsed={elapsed}s", flush=True)

    # ---------------- 汇总对比
    sections = [f"# batch 对比汇总 · {plan['name']}", "",
                f"- 计划：`{plan['path']}`",
                f"- 子命令：`{plan['suite']}`，runs：{', '.join(r['label'] for r in plan['runs'])}", ""]
    have_compare = False
    for pair in plan["compare"]:
        a, b, label = pair["a"], pair["b"], pair["label"]
        if dry:
            continue
        if a not in results or b not in results:
            missing = [x for x in (a, b) if x not in results]
            run_obj.add_case(f"compare.{label}", "error",
                             error=f"缺少子运行结果：{', '.join(missing)}（对应 run 失败或未产出 result.json）")
            sections += [f"## {label}：{a} (A) → {b} (B)", "", f"缺少结果：{', '.join(missing)}", ""]
            have_compare = True
            continue
        part = compare_results(results[a], results[b], a, b)
        md_lines = part["markdown"].splitlines()
        # 跳过 compare_results 自带的一级标题（前两行），本节用二级标题
        body = "\n".join(md_lines[2:]).strip()
        sections += [f"## {label}：{a} (A) → {b} (B)", "", body, ""]
        run_obj.add_case(f"compare.{label}", "ok", metrics=dict(part["summary"]),
                         details={"a": a, "b": b, "only_in_a": part["only_a"][:30],
                                  "only_in_b": part["only_b"][:30], "rows": part["rows"]})
        print(f"[compare] {label}: matched={part['summary']['matched_cases']} "
              f"only_a={part['summary']['only_in_a']} only_b={part['summary']['only_in_b']}", flush=True)
        have_compare = True

    if not dry and have_compare:
        cmp_path = run_obj.dir / "compare.md"
        cmp_path.write_text("\n".join(sections).rstrip() + "\n", encoding="utf-8")
        run_obj.add_artifact("compare.md", cmp_path)
        run_obj.add_note("batch 对比 Markdown 见 artifacts/compare.md；每个子运行结果在 runs/<label>/。")
    elif dry:
        run_obj.add_note("dry-run：只解析计划并打印命令/环境变量，未执行任何子运行。")
    return run_obj.finish()
