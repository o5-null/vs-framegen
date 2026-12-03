"""端到端自测：模拟 VS 插件与原生滤镜往命名管道写事件，验证
接收 → 分组 → 渲染这条链路的每一段。

不依赖 mpv / VapourSynth，单独跑：
  python tools/mpv_threadwatch/_e2e_trace.py

写出的 html 在 tools/mpv_threadwatch/out/e2e.html，可直接用浏览器打开看版式。
"""

import ctypes
import ctypes.wintypes as wintypes
import json
import os
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)

import lanes_model  # noqa: E402
import render_html    # noqa: E402
import vgtrace        # noqa: E402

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
    name = "mpv_threadwatch_e2e"
    pipe = vgtrace.TracePipe(name).start()
    time.sleep(0.1)

    h = k32.CreateFileW("\\\\.\\pipe\\" + name, 0x40000000, 0, None, 3, 0, None)
    if h == wintypes.HANDLE(-1).value or not h:
        raise SystemExit("连不上管道 " + pipe.pipe_name)

    freq = ctypes.c_longlong()
    k32.QueryPerformanceFrequency(ctypes.byref(freq))
    freq = freq.value

    def send(obj):
        data = (json.dumps(obj) + "\n").encode()
        wrote = wintypes.DWORD(0)
        k32.WriteFile(h, data, len(data), ctypes.byref(wrote), None)

    send({"ph": "M", "qpc_freq": freq, "pid": os.getpid()})
    base = qpc()
    ms = freq // 1000
    frame_ms = 41700 // 1000          # 41.7 ms 一帧（23.98 fps）

    # 10 帧，每帧：vfg generate(20ms) → pk submit(1.2ms) → pk wait(3ms) → pk pop(12.5ms) → emit(0.4ms)
    for i in range(10):
        t = base + i * frame_ms * ms
        send({"t": t, "tid": 100, "cat": "vfg", "name": "generate", "d": 20 * ms,
              "args": {"slot": i, "eval_ms": 15.0, "wall_ms": 20.0}})
        send({"t": t + 21 * ms, "tid": 200, "cat": "pk", "name": "submit", "d": 1 * ms,
              "args": {"pair": i, "slot": i % 2, "inflight": 2}})
        send({"t": t + 23 * ms, "tid": 200, "cat": "pk", "name": "wait", "d": 3 * ms,
              "args": {"pair": i, "ok": 1}})
        send({"t": t + 26 * ms, "tid": 200, "cat": "pk", "name": "pop", "d": 12 * ms,
              "args": {"pair": i, "wall_ms": 15.0, "gpu_ms": 11.0,
                       "eval_ms": 10.0, "frames": 2, "cut": 0, "out": 2, "inflight": 1}})
        send({"t": t + 38 * ms, "tid": 200, "cat": "pk", "name": "emit", "d": 1 * ms,
              "args": {"pair": i, "out": 2}})
        if i % 4 == 0:
            send({"t": t + 5 * ms, "tid": 100, "cat": "vfg", "name": "cut",
                  "args": {"n": i, "by": "ext", "next": 0.31}})
        time.sleep(0.005)

    time.sleep(0.3)
    s = pipe.summary(epoch_ns=None)
    pipe.close()

    ok = True
    if len(s["events"]) != 53:
        print(f"FAIL 事件数 {len(s['events'])} != 53（10×5 + 3 个 cut）")
        ok = False
    if s["bad_lines"]:
        print(f"FAIL 解析失败 {s['bad_lines']} 行")
        ok = False

    rows = lanes_model.build_trace(s, merge_parallel=False)
    seen = {(r["group"], r["name"]) for r in rows}
    print("分组结果:")
    for r in rows:
        print(f"  {r['group']:>7} {r['name']:<10} {r['count']:>3} 次  "
              f"中位 {r['median_ms']:6.2f} ms")
    for want in [("vfg", "generate"), ("vfg", "cut"), ("native", "submit"),
                 ("native", "wait"), ("native", "pop"), ("native", "emit")]:
        if want not in seen:
            print(f"FAIL 缺少分组 {want}")
            ok = False

    merged = lanes_model.build_trace(s, merge_parallel=True)
    names = [r["name"] for r in merged if r["group"] == "native"]
    print(f"同类合并后的原生滤镜行: {names}")
    # submit(1ms) 与 wait/pop 不重叠但在 10 帧里串行，合并后仍应是 4 行；
    # 关键断言是"合并没有丢事件"
    total = sum(r["count"] for r in merged if r["group"] == "native")
    if total != 40:
        print(f"FAIL 合并后原生滤镜事件数 {total} != 40")
        ok = False

    out = os.path.join(HERE, "out", "e2e.html")
    os.makedirs(os.path.dirname(out), exist_ok=True)
    render_html.render({"pid": os.getpid(), "samples": 1, "interval_ms": 41.7,
                        "dt": 0.0417, "wall_ms": 417.0, "cores": 1.0,
                        "ticks_per_ns": 3.0,
                        "lanes": [], "trace": s, "metrics": []},
                       out, title="e2e 打点链路", merge_parallel=False)
    print("html:", out)
    print("PASS" if ok else "FAIL")
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
