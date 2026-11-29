"""真机联调：起管道 → 拉起 mpv（带 VFG 插件 + IPC）→ 采一段 → 看 cut/dup 是否出现在打点里。

不做图形界面，只验证数据链路：插件能连上管道、事件带 n/args、块最大值对得上。
用法：python _livetest.py            正常阈值（切镜会命中）
      python _livetest.py dup        duplicate=1，每对都判重复
"""
import os
import subprocess
import sys
import time

ROOT = r"E:\code\dlssg-vfi"
TOOLS = os.path.join(ROOT, "tools", "mpv_threadwatch")
sys.path.insert(0, TOOLS)

import vgtrace  # noqa: E402
import mpvipc   # noqa: E402

MPV = os.path.join(ROOT, "dev", "mpv", "mpv.exe")
CFG = os.path.join(ROOT, "dev", "mpv", "portable_config")
CLIP = os.path.join(ROOT, "work", "bench_analysis", "ah_1080p.mkv")
VPY = "vs/MEMC_VFG_NV.vpy"
DUP = "dup" in sys.argv         # 传 duplicate=1 让每一对都算重复，单独验证 dup 打点

pipe = vgtrace.TracePipe().start()      # 打点管道用 vgtrace 自己的默认名
print("pipe up:", pipe.pipe_name)

env = dict(os.environ, VDLSSG_TRACE="1")
vf = f"vapoursynth={VPY}" + (":user-data=duplicate=1" if DUP else "")
argv = [MPV, CLIP, f"--vf={vf}",
        "--vo=gpu-next", "--hwdec=auto-safe",
        "--no-config", "--no-osc", "--mute",
        f"--input-ipc-server=\\\\.\\pipe\\{mpvipc.DEFAULT_PIPE}",
        "--loop-file=inf"]
log = open(os.path.join(os.environ["TEMP"], "mpv_live.log"), "wb")
p = subprocess.Popen(argv, cwd=CFG, env=env, stdout=log, stderr=log)
print("mpv pid", p.pid)
time.sleep(14)
s = pipe.summary()
print("kinds", {l["name"]: l["count"] for l in (s.get("lanes") or [])})
print("events", len(s.get("events") or []), "bad", s.get("bad_lines"))
for l in (s.get("lanes") or []):
    if l["name"] in ("cut", "dup"):
        print(l["name"], "instant=", l.get("instant"), "n=", l["count"])
        for e in l["events"][:3]:
            print("   t=%.1fms" % e["t_ms"], e["args"])
p.terminate()
log.close()

# 留一份汇总，供离线检查（不要覆盖 samples/vfg_trace.*，那是完整采样样例）
import json
out = os.path.join(os.environ.get("TEMP", "."), "vfg_trace_live.json")
with open(out, "w", encoding="utf-8") as f:
    json.dump(s, f, ensure_ascii=False, indent=1)
print("dumped", out)
