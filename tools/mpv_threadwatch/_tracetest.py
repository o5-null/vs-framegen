"""自测：模拟插件往管道里写事件，检查接收端的时间对齐与汇总。

不依赖 mpv / VapourSynth，单独跑：
  python tools/mpv_threadwatch/_tracetest.py
"""

import ctypes
import ctypes.wintypes as wintypes
import json
import os
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

import vgtrace  # noqa: E402

k32 = ctypes.WinDLL("kernel32", use_last_error=True)
k32.CreateFileW.restype = wintypes.HANDLE
k32.CreateFileW.argtypes = [wintypes.LPCWSTR, wintypes.DWORD, wintypes.DWORD,
                            ctypes.c_void_p, wintypes.DWORD, wintypes.DWORD,
                            ctypes.c_void_p]
k32.WriteFile.argtypes = [wintypes.HANDLE, ctypes.c_void_p, wintypes.DWORD,
                          ctypes.POINTER(wintypes.DWORD), ctypes.c_void_p]
k32.QueryPerformanceCounter.argtypes = [ctypes.POINTER(ctypes.c_longlong)]
k32.QueryPerformanceFrequency.argtypes = [ctypes.POINTER(ctypes.c_longlong)]


def qpc():
    v = ctypes.c_longlong()
    k32.QueryPerformanceCounter(ctypes.byref(v))
    return v.value


def main():
    name = "mpv_threadwatch_selftest"
    pipe = vgtrace.TracePipe(name).start()
    time.sleep(0.1)

    h = k32.CreateFileW("\\\\.\\pipe\\" + name, 0x40000000, 0, None, 3, 0, None)
    if h == wintypes.HANDLE(-1).value or not h:
        raise SystemExit("连不上管道" + pipe.pipe_name)

    freq = ctypes.c_longlong()
    k32.QueryPerformanceFrequency(ctypes.byref(freq))
    freq = freq.value

    def send(obj):
        data = (json.dumps(obj) + "\n").encode()
        wrote = wintypes.DWORD(0)
        k32.WriteFile(h, data, len(data), ctypes.byref(wrote), None)

    send({"ph": "M", "qpc_freq": freq, "pid": os.getpid()})
    base = qpc()
    for i in range(5):
        t0 = base + i * freq // 20          # 每 50 ms 一次
        d = freq * 3 // 1000                # 每次 3 ms
        send({"t": t0, "tid": 1234, "cat": "vfg", "name": "generate", "d": d,
              "args": {"slot": i, "eval_ms": 1.5}})
        time.sleep(0.01)
    time.sleep(0.3)

    s = pipe.summary(epoch_ns=None)
    pipe.close()

    ok = True
    if len(s["events"]) != 5:
        print(f"FAIL 事件数 {len(s['events'])} != 5")
        ok = False
    else:
        gaps = [round(s["events"][i + 1]["t_ms"] - s["events"][i]["t_ms"], 1)
                for i in range(4)]
        print(f"间隔 {gaps} ms（应为 50）")
        if any(abs(g - 50.0) > 1.0 for g in gaps):
            print("FAIL 间隔不符")
            ok = False
        durs = [round(e["dur_ms"], 3) for e in s["events"]]
        print(f"时长 {durs} ms（应为 3.0）")
        if any(abs(d - 3.0) > 0.05 for d in durs):
            print("FAIL 时长不符")
            ok = False
        print(f"分组 {[(l['name'], l['count'], round(l['median_ms'], 2)) for l in s['lanes']]}")
        if s["bad_lines"]:
            print(f"FAIL 解析失败 {s['bad_lines']} 行")
            ok = False

    print("PASS" if ok else "FAIL")
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
