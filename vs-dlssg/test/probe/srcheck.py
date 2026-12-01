"""Checks whether the sm86 pack can serve DLSS Super Resolution at all.

Run it after build_srprobe.bat. It tries every [SuperResolution] Mode the pack documents, reading the
NGX codes the probe prints, and then restores dlssg_sm86.ini to what it was. The proxy reads the INI
once at install, so each mode needs its own process - that is why this drives the probe rather than
setting the mode inside it.

Output per mode: Init code, SuperSampling.Available, CREATE_DLSS code, EVALUATE code, and the
mean |SR - bilinear| distance. 0xbad0000b on create means the NGX core has no super-resolution
snippet to create the feature with; a working create returns 0 and Evaluate then takes time.
"""
import os
import re
import shutil
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
PACK = r"E:\code\dlssg-vfi\vs-dlssg\bin\dlss45"
INI = os.path.join(PACK, "dlssg_sm86.ini")
PROBE = os.path.join(HERE, "srprobe.exe")
LOG = os.path.join(PACK, "dlssg_sm86", "logs", "dlssg_sm86.log")

MODES = sys.argv[1:] or ["M-INT8", "M-FP16", "L-INT8", "L-FP16"]


def set_mode(mode):
    text = open(INI, "rb").read().decode("utf-8")
    lines = text.splitlines(keepends=True)
    start = next(i for i, l in enumerate(lines) if l.strip() == "[SuperResolution]")
    for i in range(start + 1, len(lines)):
        if lines[i].startswith("["):
            break
        if lines[i].startswith("Mode="):
            lines[i] = "Mode=%s\n" % mode
            break
    open(INI, "wb").write("".join(lines).encode("utf-8"))


def log_size():
    try:
        return os.path.getsize(LOG)
    except OSError:
        return 0


def sr_log_lines(offset):
    """What the proxy decided about super resolution, after byte offset."""
    out = []
    try:
        with open(LOG, "r", encoding="utf-8", errors="replace") as f:
            f.seek(offset)
            for line in f:
                if re.search(r"super_resolution|super resolution|sr_|SuperResolution", line):
                    out.append(line.rstrip()[:400])
    except OSError:
        pass
    return out[-12:]


def main():
    if not os.path.exists(PROBE):
        print("srprobe.exe missing; run build_srprobe.bat first")
        return 1
    backup = INI + ".srmode.bak"
    shutil.copyfile(INI, backup)
    try:
        for mode in MODES:
            set_mode(mode)
            before = log_size()
            print("\n=== [SuperResolution] Mode=%s ===" % mode)
            p = subprocess.run([PROBE, "640", "360", "1280", "720", "0"], capture_output=True,
                               text=True, errors="replace", timeout=300)
            for line in p.stdout.splitlines():
                if any(k in line for k in ("Init", "Capability", "SuperSampling", "CREATE", "EVALUATE",
                                           "SR output", "=>", "adapter", "proxy")):
                    print("  ", line)
            for line in sr_log_lines(before):
                print("  log:", line)
    finally:
        shutil.copyfile(backup, INI)
        os.remove(backup)
        print("\ndlssg_sm86.ini restored")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
