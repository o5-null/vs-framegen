"""子进程执行统一封装：捕获输出、写日志、超时处理。"""
from __future__ import annotations

import os
import shutil
import subprocess
import time
from dataclasses import dataclass
from pathlib import Path


@dataclass
class ProcResult:
    cmd: list
    rc: int
    out: str
    err: str
    elapsed: float
    timed_out: bool = False
    log_path: str | None = None

    @property
    def ok(self) -> bool:
        return self.rc == 0 and not self.timed_out

    def tail(self, n: int = 20) -> str:
        text = "\n".join(x for x in (self.out, self.err) if x)
        return "\n".join(text.splitlines()[-n:])


def run(cmd, *, cwd=None, env=None, timeout=None, log_path=None) -> ProcResult:
    """执行命令并捕获全部输出；log_path 给定时落盘完整命令行 + stdout + stderr。"""
    cmd = [str(c) for c in cmd]
    full_env = os.environ.copy()
    if env:
        for k, v in env.items():
            if v is None:
                full_env.pop(k, None)
            else:
                full_env[k] = str(v)
    t0 = time.perf_counter()
    timed_out = False
    try:
        r = subprocess.run(cmd, cwd=str(cwd) if cwd else None, env=full_env, timeout=timeout,
                           capture_output=True, text=True, encoding="utf-8", errors="replace")
        rc, out, err = r.returncode, r.stdout or "", r.stderr or ""
    except subprocess.TimeoutExpired as e:
        timed_out = True
        rc = 124
        out = e.stdout.decode("utf-8", "replace") if isinstance(e.stdout, bytes) else (e.stdout or "")
        err = (e.stderr.decode("utf-8", "replace") if isinstance(e.stderr, bytes) else (e.stderr or "")) + f"\n[TIMEOUT after {timeout}s]"
    except Exception as e:  # noqa: BLE001
        rc, out, err = 127, "", f"{type(e).__name__}: {e}"
    elapsed = time.perf_counter() - t0
    if log_path:
        lp = Path(log_path)
        lp.parent.mkdir(parents=True, exist_ok=True)
        lp.write_text(
            "$ " + " ".join(f'"{c}"' if " " in c else c for c in cmd) + f"\n[cwd={cwd}]\n"
            + f"[exit={rc} elapsed={elapsed:.2f}s]\n--- stdout ---\n{out}\n--- stderr ---\n{err}\n",
            encoding="utf-8",
        )
    return ProcResult(cmd, rc, out, err, elapsed, timed_out, str(log_path) if log_path else None)


def popen(cmd, *, cwd=None, env=None, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True):
    cmd = [str(c) for c in cmd]
    full_env = os.environ.copy()
    if env:
        for k, v in env.items():
            if v is None:
                full_env.pop(k, None)
            else:
                full_env[k] = str(v)
    return subprocess.Popen(cmd, cwd=str(cwd) if cwd else None, env=full_env,
                            stdout=stdout, stderr=stderr, text=text, encoding="utf-8" if text else None,
                            errors="replace" if text else None)


def which(name: str) -> str | None:
    return shutil.which(name)
