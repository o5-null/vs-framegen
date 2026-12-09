# 探测 VS 帧属性是否会以 vf-metadata 暴露（用于确定暂停时显示的确切帧号）。
import json
import os
import subprocess
import time

MPV = r"E:\code\dlssg-vfi\work\vk-interop\mpv-src\build-interop\mpv.exe"
CLIP = r"E:\code\dlssg-vfi\work\vk-interop\matrix\fmt\nv12_bt709_tv.mkv"
VPY = r"E:/code/dlssg-vfi/work/vk-interop/test/vvfg_gpu_e2e.vpy"
OUT = r"E:\code\dlssg-vfi\work\vk-interop\results\vvfg-interop\meta-probe"
PIPE = r"\\.\pipe\vvfg-meta-" + str(os.getpid())

log = open(OUT + ".log", "wb")
p = subprocess.Popen([MPV, CLIP, "--no-config", "--no-audio", "--start=1.0", "--pause",
                      "--vo=gpu-next", "--gpu-api=vulkan", "--hwdec=no",
                      "--vf=vapoursynth=file=" + VPY,
                      "--focus-on=never", "--geometry=4000:3000", "--no-border",
                      "--input-ipc-server=" + PIPE, "--msg-level=all=warn"],
                     stdin=subprocess.DEVNULL, stdout=log, stderr=subprocess.STDOUT)
fh = None
for _ in range(600):
    try:
        fh = open(PIPE, "r+b", buffering=0)
        break
    except OSError:
        time.sleep(0.05)
print("connected", fh is not None, flush=True)
if not fh:
    p.kill()
    raise SystemExit(1)


def req(cmd, rid):
    fh.write((json.dumps({"command": cmd, "request_id": rid}) + "\n").encode())
    buf = b""
    while True:
        ch = os.read(fh.fileno(), 65536)
        if not ch:
            return {"eof": 1}
        buf += ch
        *lines, rest = buf.split(b"\n")
        buf = rest
        for l in lines:
            if not l.strip():
                continue
            m = json.loads(l)
            if m.get("request_id") == rid:
                return m


time.sleep(1.5)
for i, prop in enumerate(["vf-metadata", "metadata", "estimated-frame-number", "time-pos"]):
    print(prop, "=>", json.dumps(req(["get_property", prop], i + 1))[:700], flush=True)
req(["frame-step"], 10)
time.sleep(0.6)
for i, prop in enumerate(["vf-metadata", "estimated-frame-number", "time-pos"]):
    print("after step", prop, "=>", json.dumps(req(["get_property", prop], 20 + i))[:700], flush=True)
req(["quit"], 99)
fh.close()
p.wait(timeout=30)
log.close()
