"""逐个场景校准 WaitReason：每个场景一个线程，用 SetThreadDescription 打标签后再采样。"""

import ctypes
import collections
import subprocess
import sys
import time

import ntquery

CODE = r'''
import ctypes, threading, time, os
k32 = ctypes.WinDLL("kernel32")
k32.SetThreadDescription.argtypes = [ctypes.c_void_p, ctypes.c_wchar_p]

def name(s):
    k32.SetThreadDescription(k32.GetCurrentThread(), s)

ev = threading.Event()
lk = threading.Lock()
lk.acquire()

def t_sleep():
    name("SLEEP"); time.sleep(30)

def t_event():
    name("EVENT"); ev.wait(30)

def t_mutex():
    name("MUTEX")
    with lk:
        time.sleep(30)

def t_pipe():
    name("PIPE")
    r, w = os.pipe()
    os.read(r, 1)

def t_join():
    name("JOIN")
    threading.Thread(target=time.sleep, args=(30,)).join()

for f in (t_sleep, t_event, t_mutex, t_pipe, t_join):
    threading.Thread(target=f, daemon=True).start()
time.sleep(25)
'''


def main():
    p = subprocess.Popen([sys.executable, "-c", CODE])
    time.sleep(2.0)
    import sampler

    names = {tid: sampler.thread_name(tid) for tid in sampler.list_threads(p.pid)}
    got = collections.defaultdict(collections.Counter)
    for _ in range(40):
        st = ntquery.snapshot_threads(p.pid)
        for tid, v in st.items():
            nm = names.get(tid) or "?"
            got[nm][(v["state_name"], v["wait"], v["wait_name"])] += 1
        time.sleep(0.02)
    p.kill()
    p.wait()
    for nm in sorted(got):
        print(f"{nm:<10}", got[nm].most_common(3))


if __name__ == "__main__":
    main()
