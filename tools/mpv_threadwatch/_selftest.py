"""自测用负载：2 个 CPU 密集线程 + 1 个周期性睡眠线程 + 1 个锁竞争线程。

用法：python _selftest.py [秒数]
"""

import sys
import threading
import time

DUR = float(sys.argv[1]) if len(sys.argv) > 1 else 6.0
end = time.time() + DUR
lock = threading.Lock()


def spin(name):
    x = 0
    while time.time() < end:
        for _ in range(20000):
            x += 1


def ticker():
    while time.time() < end:
        time.sleep(0.004)


def contended():
    while time.time() < end:
        with lock:
            time.sleep(0.001)


threads = [
    threading.Thread(target=spin, args=("a",), name="spin-a", daemon=True),
    threading.Thread(target=spin, args=("b",), name="spin-b", daemon=True),
    threading.Thread(target=ticker, name="ticker", daemon=True),
    threading.Thread(target=contended, name="locker", daemon=True),
]
for t in threads:
    t.start()
for t in threads:
    t.join()
