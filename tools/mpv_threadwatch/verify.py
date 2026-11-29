"""交叉校验：本采样器算出的各线程 CPU 之和，应与 GetProcessTimes 的进程 CPU 时间接近。

用法：python verify.py
"""

import ctypes
import ctypes.wintypes as w
import subprocess
import sys
import time

import sampler

k32 = ctypes.WinDLL("kernel32", use_last_error=True)


class FILETIME(ctypes.Structure):
    _fields_ = [("dwLowDateTime", w.DWORD), ("dwHighDateTime", w.DWORD)]


process_times = {}


def get_process_cpu_sec(pid):
    PROCESS_QUERY_LIMITED_INFORMATION = 0x1000
    h = k32.OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, False, pid)
    if not h:
        return None
    try:
        c, e, k, u = FILETIME(), FILETIME(), FILETIME(), FILETIME()
        if not k32.GetProcessTimes(h, ctypes.byref(c), ctypes.byref(e),
                                   ctypes.byref(k), ctypes.byref(u)):
            return None
        f = lambda t: (t.dwHighDateTime << 32) | t.dwLowDateTime
        return (f(k) + f(u)) * 100 / 1e9   # 100ns 单位 → 秒
    finally:
        k32.CloseHandle(h)


def main():
    dur = 6.0
    child = subprocess.Popen([sys.executable, "_selftest.py", str(dur)])
    time.sleep(0.4)          # 等它把线程都建起来
    s = sampler.Sampler(child.pid, 20).prepare()
    cpu0 = get_process_cpu_sec(child.pid)   # 取在 prepare 之后：TSC 校准期间子进程在烧 CPU，不算进采样窗口
    s.run(dur - 1.2)
    cpu1 = get_process_cpu_sec(child.pid)
    child.wait()

    mine = sum(l["total_busy_ms"] for l in s.lanes()) / 1000.0
    ref = (cpu1 or 0) - (cpu0 or 0)
    print(f"采样窗口 {s.samples * 20} ms")
    print(f"本采样器各线程之和 : {mine:.3f} s")
    print(f"GetProcessTimes 差  : {ref:.3f} s")
    if ref > 0:
        print(f"比值                : {mine / ref:.3f}  (1.0 表示一致)")
        ok = 0.9 < mine / ref < 1.1
        print("结论:", "PASS" if ok else "注意：偏差 >10%，可能是窗口未对齐或线程退出")
    else:
        print("结论: 参考值太小，无法比较")
    print("\n各线程：")
    for l in s.lanes():
        print(f"  {l['name']:<12} {l['total_busy_ms'] / 1000:6.3f}s  "
              f"ctx {l['total_ctx']:5.0f}  wait {l['wait_profile']}")


if __name__ == "__main__":
    main()
