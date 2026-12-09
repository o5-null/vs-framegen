# 探测 mpv IPC 可用属性（验证能在暂停状态下定位"当前显示帧"）。
import json
import os
import subprocess
import sys
import time

MPV = r"E:\code\dlssg-vfi\work\vk-interop\mpv-src\build-interop\mpv.exe"
CLIP = r"E:\code\dlssg-vfi\work\vk-interop\matrix\fmt\nv12_bt709_tv.mkv"
OUT = r"E:\code\dlssg-vfi\work\vk-interop\results\vvfg-interop\ipc-probe"
PIPE = r"\\.\pipe\vvfg-probe-" + str(os.getpid())
log = open(OUT + ".log", "wb")
p = subprocess.Popen([MPV, CLIP, "--no-config", "--no-audio", "--start=1.0", "--pause",
                      "--vo=gpu-next", "--gpu-api=vulkan", "--hwdec=no",
                      "--input-ipc-server=" + PIPE,
                      "--focus-on=never", "--geometry=4000:3000", "--no-border",
                      "--msg-level=all=warn"],
                     stdout=log, stderr=subprocess.STDOUT)
fh = None
for _ in range(600):
    try:
        fh = open(PIPE, "r+b", buffering=0)
        break
    except OSError:
        time.sleep(0.05)
print("connected:", fh is not None, "rc:", p.poll(), flush=True)
if fh:
    def req(cmd, rid):
        fh.write((json.dumps({"command": cmd, "request_id": rid}) + "\n").encode())
        buf = b""
        while True:
            ch = os.read(fh.fileno(), 65536)
            if not ch:
                return {"eof": True}
            buf += ch
            *lines, rest = buf.split(b"\n")
            buf = rest
            for l in lines:
                if not l.strip():
                    continue
                m = json.loads(l)
                if m.get("request_id") == rid:
                    return m
    time.sleep(1.0)
    for i, prop in enumerate(["frame-number", "estimated-frame-number", "time-pos",
                              "video-pts", "playback-time", "container-fps",
                              "video-frame-info", "current-tracks/video"]):
        print(prop, "=>", json.dumps(req(["get_property", prop], i + 1))[:240], flush=True)
    req(["quit"], 99)
    fh.close()
p.wait(timeout=30)
log.close()
print("done rc", p.returncode)
