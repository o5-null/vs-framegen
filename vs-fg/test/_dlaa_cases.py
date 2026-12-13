"""SR contract cases, one process each. Exit 0 means frames came out and the graph was torn down
cleanly (SLOWEXIT): 0xC0000374 here would be a release-time heap fault, 0xC0000005 an access fault.

Usage: python _dlaa_cases.py [-v]
"""
import os
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
PY = sys.executable
VERBOSE = "-v" in sys.argv
RUNS = int(os.environ.get("RUNS", "3"))
CASES = [
    ("", 0.5, {}, "DLAA refused next to the generator: warning, plain frames"),
    ("1080", 0.5, {}, "height cap 1080 -> 1920x1080"),
    ("w:1920", 0.5, {}, "width cap 1920 -> 1920x1080"),
    ("h:720,w:2560", 0.5, {}, "first cap reached wins -> 720x404"),
    ("h:360", 0.5, {}, "no gain over a 640x360 source: dropped, no DLAA"),
    ("dlaa", 0.5, {}, "DLAA refused next to the generator"),
    ("1080", 0.5, {"SR_ORDER": "1"}, "upscale after interpolation, at the height cap"),
    ("", 0.0, {}, "plain frame generation, no SR"),
]

for cap, sharp, env_extra, why in CASES:
    env = dict(os.environ)
    env.pop("SR_ORDER", None)
    env.pop("NOOSE", None)
    env.pop("NOCLEAN", None)
    if env_extra:
        env.update(env_extra)
    env["SLOWEXIT"] = "1"
    # Repeat runs double as the release-time probe: a heap fault only shows when the session is
    # actually released through the interpreter's teardown, so a run is grouped with a clean
    # process every time (see docs/sr-dlaa-release-fault.md).
    codes = []
    for _ in range(RUNS):
        proc = subprocess.run([PY, os.path.join(HERE, "new_sr.py"), cap, str(sharp)],
                              capture_output=True, text=True, env=env, timeout=600)
        codes.append(proc.returncode)
        last = proc
    tail = ""
    for line in last.stdout.splitlines():
        if line.startswith("sr="):
            tail = line
    if not tail:
        rest = [l for l in (last.stdout + last.stderr).splitlines() if l.strip()]
        tail = rest[-1] if rest else "(no output)"
    verdict = "clean" if all(c == 0 for c in codes) else "FAULT"
    print(f"[{cap!r:14} sharp={sharp}] {verdict} exits={codes} {tail}\n    {why}")
    if VERBOSE and verdict != "clean":
        for line in last.stdout.splitlines()[-8:]:
            print("    " + line)
