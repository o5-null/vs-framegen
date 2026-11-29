"""
命名管道打点接收器：把插件（vs-dlssg，vtrace.h）推来的 JSONL 事件收进来。

为什么能直接对齐到采样器的横轴：
  - 插件发的 t 是 QueryPerformanceCounter 的周期数，QPC 是系统级、自开机起算的计数器；
  - 本机 Python 的 time.perf_counter_ns() 在 Windows 上就是 QPC 换算成 ns。
两者是同一个时钟，只是刻度不同，所以只需要一次常数偏移（本文件测出来），
不需要任何"对齐"或"估计"。

管道是服务端：必须在本进程里先建好，插件才连得上。所以 watch.py 先起这个
接收器，再拉起 mpv。插件侧 20×10 ms 内重试连接，够覆盖这段启动顺序差。

一段连接断了（插件被卸载、进程退出）不会关掉接收器，会回到等待下一段连接，
这样重开一次播放也能继续收。
"""

import ctypes
import ctypes.wintypes as wintypes
import json
import statistics
import threading
import time

k32 = ctypes.WinDLL("kernel32", use_last_error=True)

PIPE_ACCESS_INBOUND = 0x00000001
PIPE_TYPE_BYTE = 0x00000000
PIPE_READMODE_BYTE = 0x00000000
PIPE_WAIT = 0x00000000
PIPE_REJECT_REMOTE_CLIENTS = 0x00000008

ERROR_PIPE_CONNECTED = 535
ERROR_BROKEN_PIPE = 109
ERROR_NO_DATA = 232

BUFSIZE = 1 << 16

k32.CreateNamedPipeW.argtypes = [
    wintypes.LPCWSTR, wintypes.DWORD, wintypes.DWORD, wintypes.DWORD,
    wintypes.DWORD, wintypes.DWORD, wintypes.DWORD, ctypes.c_void_p,
]
k32.CreateNamedPipeW.restype = wintypes.HANDLE
k32.ConnectNamedPipe.argtypes = [wintypes.HANDLE, ctypes.c_void_p]
k32.ConnectNamedPipe.restype = wintypes.BOOL
k32.DisconnectNamedPipe.argtypes = [wintypes.HANDLE]
k32.DisconnectNamedPipe.restype = wintypes.BOOL
k32.ReadFile.argtypes = [wintypes.HANDLE, ctypes.c_void_p, wintypes.DWORD,
                         ctypes.POINTER(wintypes.DWORD), ctypes.c_void_p]
k32.ReadFile.restype = wintypes.BOOL
k32.CloseHandle.argtypes = [wintypes.HANDLE]
k32.CloseHandle.restype = wintypes.BOOL
k32.QueryPerformanceCounter.argtypes = [ctypes.POINTER(ctypes.c_longlong)]
k32.QueryPerformanceCounter.restype = wintypes.BOOL
k32.QueryPerformanceFrequency.argtypes = [ctypes.POINTER(ctypes.c_longlong)]
k32.QueryPerformanceFrequency.restype = wintypes.BOOL
k32.GetLastError.restype = wintypes.DWORD


def _qpc_freq():
    v = ctypes.c_longlong()
    k32.QueryPerformanceFrequency(ctypes.byref(v))
    return v.value or 1


def _qpc():
    v = ctypes.c_longlong()
    k32.QueryPerformanceCounter(ctypes.byref(v))
    return v.value


def _clock_offset_ns(samples=7):
    """perf_counter_ns 与 QPC 的固定偏移，取中位数避开调度抖动。"""
    diffs = []
    for _ in range(samples):
        q = _qpc()
        p = time.perf_counter_ns()
        diffs.append(p - q * 1_000_000_000 // _qpc_freq())
        time.sleep(0.002)
    return statistics.median(diffs)


class TracePipe:
    """监听一个命名管道，把收到的每行 JSON 变成一条带绝对时间的记录。"""

    def __init__(self, name="mpv_threadwatch"):
        self.name = name
        self.pipe_name = name if name.startswith("\\\\") else "\\\\.\\pipe\\" + name
        self.events = []          # 原始事件，t 已换算成 perf_counter_ns 的绝对 ns
        self.connected = False
        self.connections = 0
        self.qpc_freq = _qpc_freq()
        self.pid = None
        self.bad_lines = 0
        self._offset_ns = 0
        self._lock = threading.Lock()
        self._stop = threading.Event()
        self._thr = None
        self._handle = None

    # ---- 生命周期 ----

    def start(self):
        self._offset_ns = _clock_offset_ns()
        self._thr = threading.Thread(target=self._serve, daemon=True,
                                     name="trace-pipe")
        self._thr.start()
        return self

    def close(self):
        self._stop.set()
        h = self._handle
        if h:
            # 唤醒阻塞中的 ConnectNamedPipe：连一个客户端再立刻断开
            try:
                c = k32.CreateFileW(self.pipe_name, 0x40000000, 0, None, 3, 0, None)
                if c and c != wintypes.HANDLE(-1).value:
                    k32.CloseHandle(c)
            except Exception:
                pass
        if self._thr:
            self._thr.join(timeout=1.5)

    # ---- 收 ----

    def clear(self):
        """丢掉已收的事件（换一次采样时用，避免上次运行/上一个进程的数据混进来）。

        连接数与 pid 都不清：它们是这个监听器的事实，不是事件数据。
        """
        with self._lock:
            self.events.clear()
            self.bad_lines = 0

    def _serve(self):
        while not self._stop.is_set():
            h = k32.CreateNamedPipeW(self.pipe_name, PIPE_ACCESS_INBOUND,
                                     PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT |
                                         PIPE_REJECT_REMOTE_CLIENTS,
                                     1, BUFSIZE, BUFSIZE, 0, None)
            if h is None or h == wintypes.HANDLE(-1).value:
                time.sleep(0.2)
                continue
            self._handle = h
            ok = k32.ConnectNamedPipe(h, None)
            if not ok and k32.GetLastError() != ERROR_PIPE_CONNECTED:
                k32.CloseHandle(h)
                self._handle = None
                continue
            self.connected = True
            self.connections += 1
            self._read_all(h)
            k32.DisconnectNamedPipe(h)
            k32.CloseHandle(h)
            self._handle = None
            self.connected = False

    def _read_all(self, h):
        buf = ctypes.create_string_buffer(BUFSIZE)
        read = wintypes.DWORD(0)
        pending = b""
        while not self._stop.is_set():
            ok = k32.ReadFile(h, buf, BUFSIZE, ctypes.byref(read), None)
            if not ok:
                err = k32.GetLastError()
                if err in (ERROR_BROKEN_PIPE, ERROR_NO_DATA):
                    break
                break
            if read.value == 0:
                break
            pending += buf.raw[:read.value]
            while b"\n" in pending:
                line, pending = pending.split(b"\n", 1)
                self._ingest(line)

    def _ingest(self, raw):
        raw = raw.strip()
        if not raw:
            return
        try:
            obj = json.loads(raw.decode("utf-8", "replace"))
        except Exception:
            self.bad_lines += 1
            return
        if obj.get("ph") == "M":
            self.pid = obj.get("pid")
            freq = obj.get("qpc_freq")
            if freq and int(freq) != self.qpc_freq:
                # 频率不同只可能是对端换了时钟源；以它为准重算偏移
                self.qpc_freq = int(freq)
                self._offset_ns = _clock_offset_ns()
            return
        t = obj.get("t")
        if t is None:
            self.bad_lines += 1
            return
        ns = int(t) * 1_000_000_000 // self.qpc_freq + self._offset_ns
        ev = {
            "t_ns": ns,
            "tid": obj.get("tid"),
            "cat": obj.get("cat", ""),
            "name": obj.get("name", ""),
            "dur_ns": (int(obj["d"]) * 1_000_000_000 // self.qpc_freq
                       if obj.get("d") is not None else None),
            "args": obj.get("args") or {},
        }
        with self._lock:
            self.events.append(ev)

    # ---- 汇总 ----

    def summary(self, epoch_ns=None):
        """转成相对采样起点的毫秒。

        epoch_ns 是采样器第一格的时间（perf_counter_ns）。没给就以第一条事件为 0。
        """
        with self._lock:
            evs = list(self.events)
        if epoch_ns is None:
            epoch_ns = evs[0]["t_ns"] if evs else 0

        out = []
        for e in evs:
            d = e.get("dur_ns")
            t_ms = (e["t_ns"] - epoch_ns) / 1e6
            dur_ms = (d / 1e6) if d is not None else 0.0
            # 起播那一两帧可能在采样开始前就已经跑起来了（尤其 --warmup 之后第一次
            # getFrame 卡了好几秒），整段落在窗口之前就直接丢掉，免得横轴被它拉歪。
            # 给 50 ms 容差，跨在起点上的事件照留。
            if t_ms + dur_ms < -50.0:
                continue
            out.append({
                "t_ms": t_ms,
                "dur_ms": dur_ms,
                # 没有 d 字段 = 瞬时点（cut/dup 这种一次性判定）
                "instant": d is None,
                "name": e["name"],
                "cat": e["cat"],
                "tid": e["tid"],
                "args": e["args"],
            })
        out.sort(key=lambda x: x["t_ms"])

        # 按事件名分组，每条一条泳道：顺序取首次出现的先后，便于图例稳定
        groups = {}
        for e in out:
            g = groups.setdefault(e["name"], [])
            g.append(e)
        lanes = []
        for name, evs2 in groups.items():
            durs = sorted(e["dur_ms"] for e in evs2 if e["dur_ms"] > 0)
            med = statistics.median(durs) if durs else 0.0
            lanes.append({
                "name": name,
                "cat": evs2[0]["cat"],
                "count": len(evs2),
                "median_ms": med,
                "total_ms": sum(durs),
                # 全是瞬时点（没有 d 字段）→ 前端画成标记带里的竖线，不占一行泳道
                "instant": all(e["instant"] for e in evs2),
                "tids": sorted({e["tid"] for e in evs2 if e["tid"] is not None}),
                "events": evs2,
            })
        return {
            "pipe": self.pipe_name,
            "connected": self.connected,
            "connections": self.connections,
            "pid": self.pid,
            "qpc_freq": self.qpc_freq,
            "bad_lines": self.bad_lines,
            "events": out,
            "lanes": lanes,
        }


def report(summary):
    """命令行里给人看的一小段。"""
    if not summary["events"]:
        return ("打点：没收到数据（插件没加载？没设 VDLSSG_TRACE？还是这段没有生成帧？）")
    lines = [f"打点：{len(summary['events'])} 条，来自 pid {summary['pid']}，"
             f"管线 {summary['connections']} 段连接"]
    for l in summary["lanes"]:
        if l.get("instant"):
            # 瞬时判定没有时长，中位/合计没有意义
            lines.append(f"  {l['name']:<10}{l['count']:5d} 次   （瞬时，画成标记带）")
            continue
        lines.append(f"  {l['name']:<10}{l['count']:5d} 次"
                     f"  中位 {l['median_ms']:7.2f} ms"
                     f"  合计 {l['total_ms'] / 1000:7.2f} s"
                     f"  线程 {len(l['tids'])}")
    if summary["bad_lines"]:
        lines.append(f"  （{summary['bad_lines']} 行解析失败）")
    return "\n".join(lines)
