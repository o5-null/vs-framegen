"""统一测试运行结果：result.json + summary.md。

所有套件（throughput/quality/accuracy/analysis/benchmark）共用 Run。
"""
from __future__ import annotations

import json
import os
import platform
import re
import shutil
import subprocess
import time
from pathlib import Path

from . import SCHEMA, __version__
from .config import ROOT, get_settings


def slug(s: str) -> str:
    s = re.sub(r"[^A-Za-z0-9_.-]+", "_", str(s)).strip("_")
    return s[:60] or "run"


def _git_commit() -> str | None:
    try:
        r = subprocess.run(["git", "-C", str(ROOT), "rev-parse", "--short", "HEAD"], capture_output=True, text=True, timeout=5)
        return r.stdout.strip() if r.returncode == 0 else None
    except Exception:
        return None


def _gpus() -> list:
    smi = get_settings().nvidia_smi
    if not smi:
        return []
    try:
        r = subprocess.run([smi, "--query-gpu=name,driver_version,memory.total", "--format=csv,noheader"], capture_output=True, text=True, timeout=10)
        return [line.strip() for line in r.stdout.splitlines() if line.strip()] if r.returncode == 0 else []
    except Exception:
        return []


def host_info() -> dict:
    return {
        "platform": platform.platform(),
        "python": platform.python_version(),
        "cpus": os.cpu_count(),
        "git": _git_commit(),
        "gpus": _gpus(),
    }


def _fmt(v) -> str:
    if isinstance(v, bool):
        return "yes" if v else "no"
    if isinstance(v, float):
        if v != v:  # NaN
            return "nan"
        return f"{v:.4g}" if abs(v) >= 1e-3 else f"{v:.6f}"
    if isinstance(v, (dict, list)):
        return json.dumps(v, ensure_ascii=False)
    return str(v)


def render_markdown(payload: dict) -> str:
    lines = [f"# vfi-bench · {payload.get('suite')}" + (f" · {payload['tag']}" if payload.get("tag") else "")]
    host = payload.get("host") or {}
    lines.append("")
    lines.append(f"- 时间：{payload.get('started')}，耗时 {payload.get('elapsed_s', 0):.2f} s")
    lines.append(f"- 输出目录：`{payload.get('out_dir')}`")
    lines.append(f"- 主机：{host.get('platform')}，Python {host.get('python')}，CPU×{host.get('cpus')}，git {host.get('git')}")
    if host.get("gpus"):
        lines.append(f"- GPU：{' / '.join(host['gpus'])}")
    params = {k: v for k, v in (payload.get("params") or {}).items() if v not in (None, [], {}, "")}
    if params:
        lines.append("")
        lines.append("## 参数")
        lines.append("")
        lines.append("| 参数 | 值 |")
        lines.append("|---|---|")
        for k, v in params.items():
            lines.append(f"| {k} | {_fmt(v).replace('|', '/')} |")
    lines.append("")
    lines.append("## 用例")
    lines.append("")
    lines.append("| 用例 | 状态 | 指标 |")
    lines.append("|---|---|---|")
    for c in payload.get("cases", []):
        metrics = "; ".join(f"{k}={_fmt(v)}" for k, v in (c.get("metrics") or {}).items())
        if c.get("error"):
            metrics = (metrics + " " if metrics else "") + f"ERROR: {str(c['error']).splitlines()[0][:200]}"
        lines.append(f"| {c.get('name')} | {c.get('status')} | {metrics.replace('|', '/')} |")
    notes = payload.get("notes") or []
    if notes:
        lines.append("")
        lines.append("## 说明")
        for n in notes:
            lines.append(f"- {n}")
    arts = payload.get("artifacts") or {}
    if arts:
        lines.append("")
        lines.append("## 产物")
        for k, v in arts.items():
            lines.append(f"- {k}: `{v}`")
    lines.append("")
    return "\n".join(lines)


class Run:
    """一次测试运行。用法：run = Run("throughput", tag=...); run.add_case(...); run.finish()。"""

    def __init__(self, suite: str, tag: str = "", params: dict | None = None, out_dir: str | Path | None = None):
        self.suite = suite
        self.tag = tag or ""
        stamp = time.strftime("%Y%m%d-%H%M%S")
        self.id = f"{stamp}_{suite}" + (f"_{slug(tag)}" if tag else "")
        self.dir = Path(out_dir) if out_dir else get_settings().out_dir / self.id
        self.dir.mkdir(parents=True, exist_ok=True)
        self.started = time.strftime("%Y-%m-%d %H:%M:%S")
        self._t0 = time.perf_counter()
        self.params = params or {}
        self.cases: list[dict] = []
        self.notes: list[str] = []
        self.artifacts: dict[str, str] = {}
        self.host = host_info()

    def path(self, *parts) -> Path:
        p = self.dir.joinpath(*parts)
        p.parent.mkdir(parents=True, exist_ok=True)
        return p

    def log(self, name: str) -> Path:
        return self.path("logs", f"{slug(name)}.log")

    def add_case(self, name: str, status: str = "ok", metrics: dict | None = None, details=None,
                 error: str | None = None, log=None, **extra) -> dict:
        case = {"name": name, "status": status, "metrics": metrics or {}}
        if details is not None:
            case["details"] = details
        if error:
            case["error"] = str(error)[-4000:]
        if log:
            try:
                case["log"] = str(Path(log).resolve().relative_to(self.dir.resolve()))
            except Exception:
                case["log"] = str(log)
        case.update(extra)
        self.cases.append(case)
        return case

    def add_note(self, text: str):
        self.notes.append(text)

    def add_artifact(self, name: str, path: str | Path):
        src = Path(path)
        if not src.exists():
            return
        dst = self.path("artifacts", src.name if src.suffix else name)
        try:
            if src.resolve() != dst.resolve():
                shutil.copy2(src, dst)
            self.artifacts[name] = str(dst.relative_to(self.dir))
        except Exception:
            self.artifacts[name] = str(src)

    def payload(self) -> dict:
        return {
            "schema": SCHEMA, "tool": "vfi-bench", "version": __version__,
            "suite": self.suite, "tag": self.tag, "id": self.id,
            "started": self.started, "elapsed_s": round(time.perf_counter() - self._t0, 3),
            "out_dir": str(self.dir), "host": self.host, "params": self.params,
            "cases": self.cases, "notes": self.notes, "artifacts": self.artifacts,
        }

    def finish(self) -> tuple[dict, Path]:
        data = self.payload()
        (self.dir / "result.json").write_text(json.dumps(data, ensure_ascii=False, indent=2), encoding="utf-8")
        (self.dir / "summary.md").write_text(render_markdown(data), encoding="utf-8")
        return data, self.dir


def load_result(path: str | Path) -> dict:
    p = Path(path)
    if p.is_dir():
        p = p / "result.json"
    return json.loads(p.read_text(encoding="utf-8"))
