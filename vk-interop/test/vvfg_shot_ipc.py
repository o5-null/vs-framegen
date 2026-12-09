# vvfg 全驻留 e2e 截图取证：用 IPC 让 mpv 暂停、步进到指定输出帧号后截 PNG 再退出。
# 只依赖 mpv 的 --input-ipc-server（本构建无 lua），不需要改播放器源码。
import json
import os
import subprocess
import sys
import time

MPV = os.environ.get("MPV_EXE", r"E:\code\dlssg-vfi\work\vk-interop\mpv-src\build-interop\mpv.exe")
CLIP = os.environ.get("CLIP", r"E:\code\dlssg-vfi\work\vk-interop\matrix\fmt\nv12_bt709_tv.mkv")
VPY = os.environ.get("VPY")
TAG = os.environ.get("TAG", "shot")
TARGET = int(os.environ.get("TARGET", "41"))   # 要截的 mpv 输出帧号（frame-number）
SHOTS = int(os.environ.get("SHOTS", "1"))
START = os.environ.get("START", "1.0")
OUTDIR = os.environ.get("OUTDIR", r"E:\code\dlssg-vfi\work\vk-interop\results\vvfg-interop")
LOGFILE = os.path.join(OUTDIR, TAG + ".log")
PIPE = "\\\\.\\pipe\\vvfg-" + TAG + "-" + str(os.getpid())

argv = [
    MPV, CLIP, "--no-config", "--no-audio",
    "--start=" + START, "--pause",
    "--vo=gpu-next", "--gpu-api=vulkan", "--hwdec=no",
    "--vf=vapoursynth=file=" + VPY,
    "--focus-on=never", "--geometry=4000:3000", "--no-border",
    "--input-ipc-server=" + PIPE,
    "--screenshot-directory=" + OUTDIR, "--screenshot-template=" + TAG,
    "--screenshot-format=png", "--screenshot-sw=yes",
    "--msg-level=all=info,vapoursynth=v,vf=v",
    "--log-file=" + LOGFILE,
]
log = open(os.path.join(OUTDIR, TAG + ".stderr.txt"), "wb")
proc = subprocess.Popen(argv, stdout=log, stderr=subprocess.STDOUT)


def wait_for(needle, timeout=60.0):
    t0 = time.time()
    while time.time() - t0 < timeout:
        try:
            with open(os.path.join(OUTDIR, TAG + ".stderr.txt"), "rb") as f:
                if needle.encode() in f.read():
                    return True
        except OSError:
            pass
        if proc.poll() is not None:
            return False
        time.sleep(0.1)
    return False


def connect(timeout=30.0):
    t0 = time.time()
    while time.time() - t0 < timeout:
        try:
            return open(PIPE, "r+b", buffering=0)
        except OSError:
            if proc.poll() is not None:
                return None
            time.sleep(0.05)
    return None


class Ipc:
    def __init__(self, fh):
        self.fh = fh
        self.rid = 0
        self.buf = b""

    def request(self, cmd, timeout=30.0):
        self.rid += 1
        rid = self.rid
        self.fh.write((json.dumps({"command": cmd, "request_id": rid}) + "\n").encode())
        t0 = time.time()
        while time.time() - t0 < timeout:
            chunk = os.read(self.fh.fileno(), 65536)
            if not chunk:
                break
            self.buf += chunk
            *lines, self.buf = self.buf.split(b"\n")
            for line in lines:
                if not line.strip():
                    continue
                try:
                    msg = json.loads(line)
                except ValueError:
                    continue
                if msg.get("request_id") == rid:
                    return msg
        return None

    def get(self, name):
        r = self.request(["get_property", name])
        return None if not r else r.get("data")


try:
    if not wait_for("GPU path enabled") and not wait_for("output node residency"):
        print("FAIL: video chain never became ready")
        print(proc.wait(timeout=30))
        sys.exit(2)
    time.sleep(0.8)
    fh = connect()
    if not fh:
        print("FAIL: cannot connect IPC pipe")
        sys.exit(3)
    ipc = Ipc(fh)

    # 等到 seek 真正落到 --start（只等 "GPU path enabled" 时可能还在第 0 帧）
    t0 = time.time()
    while time.time() - t0 < 20:
        tp = ipc.get("time-pos")
        if tp is not None and tp + 0.02 >= float(START):
            break
        time.sleep(0.1)
    fn = ipc.get("estimated-frame-number")
    print("estimated-frame-number at pause:", fn, "time-pos:", ipc.get("time-pos"))
    guard = 0
    while TARGET >= 0 and fn is not None and fn != TARGET and guard < 300:
        ipc.request(["frame-step"] if fn < TARGET else ["frame-back-step"])
        time.sleep(0.12)
        fn = ipc.get("estimated-frame-number")
        guard += 1
    print("frame before shot:", fn, "time-pos:", ipc.get("time-pos"),
          "video-params:", json.dumps(ipc.get("video-params"))[:200])
    shots = []
    for i in range(SHOTS):
        path = os.path.join(OUTDIR, TAG + "-" + str(fn) + ".png")
        rep = None
        for _ in range(10):
            time.sleep(0.25)
            rep = ipc.request(["screenshot-to-file", path, "video"])
            if rep is not None and rep.get("error") == "success":
                break
        print("screenshot", path, "reply:", rep.get("error") if rep else None)
        if rep is not None and rep.get("error") == "success" and os.path.exists(path):
            shots.append(path)
        if i + 1 < SHOTS:
            ipc.request(["frame-step"])
            time.sleep(0.2)
            fn = ipc.get("estimated-frame-number")
            print("  stepped to", fn)
    ipc.request(["quit"])
    fh.close()
    rc = proc.wait(timeout=30)
    print("mpv exit:", rc)
    shots = [n for n in os.listdir(OUTDIR) if n.startswith(TAG) and n.endswith(".png")]
    print("png:", shots)
    ok = rep is not None and rep.get("error") == "success" and shots and (
        TARGET < 0 or fn == TARGET + SHOTS - 1)
    sys.exit(0 if ok else 4)
finally:
    if proc.poll() is None:
        proc.kill()
    log.close()
