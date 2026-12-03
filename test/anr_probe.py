"""Pinpoint where ANR per-pair time goes: fetch / alloc / gen / tail.

Runs one 1080p, multi=6 pass with VFG_TIMING=1 (fg_filter getFrame prints a
per-frame split to stderr) plus log=True (generate() prints the up/rb/gpu/cp/wall
split). Aggregates the steady-state tail by slot so we can see whether the
~96 ms/pair is spent inside generate() or in the host-side fetch/alloc/tail.
"""

import os
import re
import sys
import time

ROOT = r"E:\code\dlssg-vfi"
RES = "1080p"
MULTI = 6
FRAMES = 40
PASSES = 1

errpath = os.path.join(ROOT, "测试数据", "results", "anr_probe.err")
os.makedirs(os.path.dirname(errpath), exist_ok=True)

# Save real stderr, then redirect fd 2 into a file to capture the DLL/plugin logs.
orig_stderr = os.dup(2)
log_fd = os.open(errpath, os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o644)
os.dup2(log_fd, 2)
os.close(log_fd)
os.environ["VFG_TIMING"] = "1"

import vapoursynth as vs  # noqa: E402
from PIL import Image  # noqa: E402

core = vs.core
core.std.LoadPlugin(path=os.path.join(ROOT, "vs-dlssg", "bin", "vanr.dll"))

res_map = {
    "720p": (1280, 720),
    "1080p": (1920, 1080),
    "1440p": (2560, 1440),
    "4k": (3840, 2160),
}
W, H = res_map[RES]
stagedir = os.path.join(ROOT, "测试数据", "results", "anr_probe_frames")
os.makedirs(stagedir, exist_ok=True)
srcp = os.path.join(ROOT, "测试数据", "1080p")
names = sorted(n for n in os.listdir(srcp) if n.lower().endswith(".png"))[:FRAMES]
for i, n in enumerate(names):
    Image.open(os.path.join(srcp, n)).convert("RGB").resize((W, H)).save(
        os.path.join(stagedir, "src_%05d.png" % i)
    )
pat = os.path.join(stagedir, "src_%05d.png")
src = core.imwri.Read(pat)
src = core.resize.Point(src, format=vs.RGBS)
src = core.std.AssumeFPS(src, fpsnum=30, fpsden=1)
mv = core.std.BlankClip(width=src.width, height=src.height, format=vs.RGBS,
                        length=src.num_frames, fpsnum=30, fpsden=1)
mv = core.std.Expr(mv, expr=["-8.0", "0.0", "0.0"])

for p in range(PASSES + 1):
    out = core.vanr.FrameGen(src, multi=MULTI, mv=mv, scene_threshold=0.0,
                             duplicate_threshold=0.0)
    t0 = time.perf_counter()
    for i in range(out.num_frames):
        out.get_frame(i)
    dt = (time.perf_counter() - t0) * 1000
    os.write(orig_stderr, ("RESULT pass=%d total_ms=%.1f ms/pair=%.2f\n"
                           % (p, dt, dt / (src.num_frames - 1))).encode())
    del out

os.dup2(orig_stderr, 2)
os.close(orig_stderr)

# Parse the VFG_TIMING lines: "[vvfg] frame slot=3 fetch=1.2 alloc=0.5 gen=2.0 tail=0.3 total=4.0 ms"
tline = re.compile(
    r"\[vvfg\] frame slot=(\d+) fetch=([\d.]+) alloc=([\d.]+) gen=([\d.]+) "
    r"tail=([\d.]+) total=([\d.]+)"
)
by_slot = {}
with open(errpath, "r", encoding="utf-8", errors="replace") as f:
    for line in f:
        m = tline.search(line)
        if not m:
            continue
        slot = int(m.group(1))
        vals = [float(m.group(k)) for k in range(2, 7)]
        by_slot.setdefault(slot, []).append(vals)

print("=== VFG_TIMING per-slot (fetch, alloc, gen, tail, total) in ms ===")
# Drop the first pair (cold) by averaging only the latter half of each slot's samples.
for slot in sorted(by_slot):
    rows = by_slot[slot]
    tail = rows[len(rows) // 2:] if len(rows) >= 4 else rows
    avg = [sum(r[k] for r in tail) / len(tail) for k in range(5)]
    print("slot %d (n=%d): fetch=%.2f alloc=%.2f gen=%.2f tail=%.2f total=%.2f"
          % (slot, len(tail), *avg))

# Per-pair = sum of every slot's steady-state total.
per_pair = 0.0
for slot in sorted(by_slot):
    rows = by_slot[slot]
    tail = rows[len(rows) // 2:] if len(rows) >= 4 else rows
    per_pair += sum(r[4] for r in tail) / len(tail)
print("per-pair (sum of steady slots) = %.2f ms" % per_pair)
