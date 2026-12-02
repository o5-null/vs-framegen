r"""ANR throughput driver: one fresh process per (resolution, multiplier).

Why: ANR's session degrades after ~20 acquire/release cycles inside one process
(multi=6 jumps from ~66 ms/pair to ~670 ms/pair at the 5th session).  bench's
eight-engine table measures a single reused engine instance, so comparable
numbers must come from a clean session.  Spawning a fresh python process per
combination keeps each measurement to 3 sessions (1 warm-up + 2 timed), well
below the degradation threshold.

Each child runs test/anr_speed.py with a single --res/--multi and writes a temp
json (--out); this driver collects the reports into 测试数据/results/anr_speed.json.
"""
import argparse
import json
import os
import subprocess
import sys
import time

ROOT = r"E:\code\dlssg-vfi"
RESULTS = os.path.join(ROOT, "测试数据", "results")
RESOLUTIONS = ["720p", "1080p", "1440p", "4k"]
MULTIS = [2, 3, 4, 6]
PASSES = 2   # 1 warm-up + 2 timed = 3 sessions per child (safe)
FRAMES = 40  # must exceed primed threshold (pushedFrames > 2)

ap = argparse.ArgumentParser()
ap.add_argument("--res", nargs="+", default=RESOLUTIONS,
                help="subset of resolutions to run (default: all)")
ap.add_argument("--multi", nargs="+", type=int, default=MULTIS,
                help="subset of multipliers to run (default: all)")
ap.add_argument("--out", default="anr_speed.json",
                help="output json filename under 测试数据/results")
args = ap.parse_args()


def main():
    all_reports = []
    for label in args.res:
        for m in args.multi:
            tmp = os.path.join(RESULTS, "_anr_speed_%s_%dx.json" % (label, m))
            cmd = [sys.executable, os.path.join(ROOT, "test", "anr_speed.py"),
                   "--res", label, "--multi", str(m),
                   "--passes", str(PASSES), "--frames", str(FRAMES),
                   "--out", tmp]
            print("RUN %-6s %dx" % (label, m), flush=True)
            t0 = time.perf_counter()
            r = subprocess.run(cmd, cwd=ROOT, capture_output=True, text=True)
            dt = time.perf_counter() - t0
            if r.returncode != 0:
                print("  FAIL rc=%d %s" % (r.returncode, r.stderr[-400:]), flush=True)
                continue
            with open(tmp, encoding="utf-8") as fh:
                data = json.load(fh)
            rep = data["reports"][0]
            print("  ms/pair=%s  fps=%s  (%.1fs)" %
                  (rep["ms_per_pair"], rep["out_fps"], dt), flush=True)
            all_reports.append(rep)
            os.remove(tmp)

    out = os.path.join(RESULTS, args.out)
    with open(out, "w", encoding="utf-8") as fh:
        json.dump({
            "method": "per-combination fresh process (avoids ANR session degradation)",
            "passes": PASSES, "frames": FRAMES,
            "note": "ms/pair advances one real-frame pair; out_fps=1000*multi/ms_pair. "
                    "Includes readback to host (SMV boundary). Not directly comparable "
                    "to bench's in-process SMV table.",
            "reports": all_reports,
        }, fh, indent=2, ensure_ascii=False)
    print("wrote", out, flush=True)


if __name__ == "__main__":
    main()
