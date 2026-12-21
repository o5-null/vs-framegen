"""Uniform per-engine throughput benchmark: one engine per child process on one source clip.

每个引擎在独立子进程里跑同一段源（1080p sintel Trim 90..113，24 源帧）和多档 multi，
先用前 multi*2 帧预热（引擎装载/建会话不计入），再顺序拉完整个生成序列，记录墙钟每输出帧。

用法：python bench_all_engines.py [--multi 2,4,6] [--engine vvfg,vlsfg] [--best 2] [--json out.json]

引擎表：name -> (DLL 文件名, 默认 multi, 引擎包目录, proxy 目录覆盖)。
- vdlssg / vxessfg 共用 NGX，一个进程只能一种 Engine=，所以各自独立子进程。
- vlsfg 的 lsfg-vk.dll 是 Lossless Scaling 的附带文件，proxy 目录优先取环境变量
  VLSFG_PROXY，否则取 DEFAULT_LSFG_PROXY，目录不存在时该引擎直接报错跳过。
- 只有 vdlssg 支持 provider 参数，--provider 对其它引擎忽略并提示。
"""
import argparse
import json
import os
import subprocess
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
PKG = os.path.abspath(os.path.join(HERE, ".."))

# LSFG proxy 目录默认位置（可用环境变量 VLSFG_PROXY 或 --proxy 覆盖）
DEFAULT_LSFG_PROXY = r"E:\code\dlssg-vfi\dev\mpv\vs-plugins\lsfg"
# 支持 provider 参数的引擎（fg_create.cpp readProvider 只接受 vdlssg）
PROVIDER_ENGINES = {"vdlssg"}
TIMEOUT_S = 600

# name: (dll 文件名, 默认 multi, 引擎包目录, proxy 目录覆盖)
ENGINES = {
    "vdlssg": ("vdlssg", 6, "dlss45", None),
    "vxessfg": ("vxessfg", 4, "xessfg", None),
    "vvfg": ("vvfg", 4, "vfg", None),
    "vfsr4": ("vfsr4", 2, "fsr4", None),
    "vanr": ("vanr", 4, "anr", None),
    "vlsfg": ("vlsfg", 2, "lsfg", None),
    "vflyhigh": ("vflyhigh", 4, "flyhigh", None),
}

# 子进程脚本：在独立进程里装载一个引擎、预热、顺序拉取并回报 JSON。
CHILD = r'''
import json, os, sys, time
import vapoursynth as vs

core = vs.core
pkg = os.environ["VDLSSG_PKG"]
fn, multi, proxy = sys.argv[1], int(sys.argv[2]), sys.argv[3]
src_path = os.environ.get("BENCH_SRC") or os.path.join(pkg, "..", "media", "sintel_trailer_1080p.mp4")
a, b = [int(x) for x in os.environ.get("BENCH_TRIM", "90,113").split(",")]

core.std.LoadPlugin(path=os.path.join(pkg, "bin", fn + ".dll"))
src = core.ffms2.Source(src_path)
src = core.resize.Bicubic(src, format=vs.RGBS, matrix_in_s="709")
src = core.std.Trim(src, a, b)
kw = {}
provider = os.environ.get("BENCH_PROVIDER", "")
if provider:
    kw["provider"] = provider
if proxy:
    kw["proxy_dir"] = proxy
clip = getattr(core, fn).FrameGen(src, multi=multi, log=0, **kw)

for i in range(min(multi * 2, 8)):
    clip.get_frame(i)
t0 = time.perf_counter()
n = 0
for i in range(len(clip)):
    clip.get_frame(i)
    n += 1
dt = time.perf_counter() - t0
print("RESULT " + json.dumps({"n": n, "total_s": dt, "wall_ms": dt * 1000.0 / n}))
'''


def _run_child(cmd, env, timeout=TIMEOUT_S):
    """Run one child process; on timeout kill and reap it, then re-raise TimeoutExpired."""
    p = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                         text=True, env=env, cwd=PKG)
    try:
        out, err = p.communicate(timeout=timeout)
    except subprocess.TimeoutExpired:
        p.kill()
        p.communicate()
        raise
    return p.returncode, out, err


def resolve_proxy(name, proxy_override=""):
    """Resolve the engine's proxy_dir, returning (proxy, error)."""
    _, _, pkgdir, default_proxy = ENGINES[name]
    if name == "vlsfg":
        proxy = (proxy_override or os.environ.get("VLSFG_PROXY", "").strip()
                 or DEFAULT_LSFG_PROXY)
        if not os.path.isdir(proxy):
            return None, "lsfg proxy dir not found: %s (set VLSFG_PROXY or --proxy)" % proxy
        return proxy, ""
    return proxy_override or default_proxy or os.path.join(PKG, "bin", pkgdir), ""


def run_one(name, multi, best, provider="", proxy_override=""):
    fn, _, _, _ = ENGINES[name]
    proxy, proxy_err = resolve_proxy(name, proxy_override)
    if proxy_err:
        return {"engine": name, "multi": multi, "ok": False, "rc": None,
                "error": proxy_err, "process_s": 0.0}
    env = dict(os.environ, VDLSSG_PKG=PKG, BENCH_PROVIDER=provider)
    cmd = [sys.executable, "-c", CHILD, fn, str(multi), proxy]
    picks = []
    for _ in range(max(1, best)):
        t0 = time.perf_counter()
        try:
            rc, out, err_text = _run_child(cmd, env)
        except subprocess.TimeoutExpired:
            elapsed = time.perf_counter() - t0
            return {"engine": name, "multi": multi, "ok": False, "rc": None,
                    "error": "timeout", "process_s": elapsed}
        elapsed = time.perf_counter() - t0
        res = None
        for line in out.splitlines():
            if line.startswith("RESULT "):
                res = json.loads(line[7:])
        if res is None or rc != 0:
            err = (err_text.strip().splitlines() or [""])[-1][:240]
            if res is not None and rc != 0:
                err = ("returncode=%d %s" % (rc, err)).strip()
            return {"engine": name, "multi": multi, "ok": False, "rc": rc,
                    "error": err, "process_s": elapsed}
        res.update(engine=name, multi=multi, ok=True, rc=rc, process_s=elapsed)
        picks.append(res)
    return min(picks, key=lambda r: r["wall_ms"])


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--engine", default=",".join(ENGINES))
    ap.add_argument("--multi", default="")
    ap.add_argument("--max-multi", type=int, default=4)
    ap.add_argument("--best", type=int, default=1, help="每个 (引擎,multi) 重复跑几次取最快")
    ap.add_argument("--provider", default="", help="透传给 FrameGen 的 provider（如 mfg），仅 vdlssg 支持")
    ap.add_argument("--proxy", default="", help="覆盖 proxy_dir（provider=mfg 时指向含 nvngx_dlssg.dll 的目录）")
    ap.add_argument("--json", default="")
    a = ap.parse_args()
    names = [x for x in a.engine.split(",") if x]
    explicit = [int(x) for x in a.multi.split(",") if x]
    rows = []
    for name in names:
        if name not in ENGINES:
            print("unknown engine", name)
            continue
        if a.provider and name not in PROVIDER_ENGINES:
            print("note: --provider only applies to vdlssg; ignored for", name, flush=True)
        provider = a.provider if name in PROVIDER_ENGINES else ""
        multis = explicit or [m for m in (2, 3, 4, 5, 6, 7, 8) if m <= a.max_multi]
        for m in multis:
            r = run_one(name, m, a.best, provider, a.proxy)
            rows.append(r)
            if r["ok"]:
                print("%-9s multi=%d  n=%3d  %6.2f s  %6.2f ms/output" %
                      (name, m, r["n"], r["total_s"], r["wall_ms"]), flush=True)
            else:
                print("%-9s multi=%d  FAIL rc=%s %s" % (name, m, r["rc"], r["error"]), flush=True)
    if a.json:
        parent = os.path.dirname(os.path.abspath(a.json))
        if parent:
            os.makedirs(parent, exist_ok=True)
        with open(a.json, "w", encoding="utf-8") as f:
            json.dump(rows, f, indent=2)
        print("wrote", a.json)


if __name__ == "__main__":
    main()
