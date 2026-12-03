"""
CPU / 内存 / 进程 IO 采样：普通泳道的数据源之一。

时间线现在以滤镜管线为主，但"CPU 内存占用"仍是必看项，所以单独成一条泳道
（group="metric"），值以 0..1 表示，渲染层按行内峰值归一化。

怎么做：
  - 进程 CPU：GetProcessTimes 的累计内核+用户时间，两次采样之差 / 墙钟 ——
    这条泳道就是"整机视角的 mpv 吃多少核"，不受线程归属影响；
  - 内存：GetProcessMemoryInfo 的 WorkingSetSize；
  - 磁盘 IO：GetProcessIoCounters 的 Read/WriteTransferCount 增量。

采样一次约 5 µs，与线程采样（10 ms 一格）同频调用即可，不需要独立线程。
"""

import ctypes
import ctypes.wintypes as wintypes

k32 = ctypes.WinDLL("kernel32", use_last_error=True)
psapi = ctypes.WinDLL("psapi", use_last_error=True)

PROCESS_QUERY_LIMITED_INFORMATION = 0x1000


class _FILETIME(ctypes.Structure):
    _fields_ = [("dwLowDateTime", wintypes.DWORD),
                ("dwHighDateTime", wintypes.DWORD)]


class _IO_COUNTERS(ctypes.Structure):
    _fields_ = [("ReadOperationCount", ctypes.c_ulonglong),
                ("WriteOperationCount", ctypes.c_ulonglong),
                ("OtherOperationCount", ctypes.c_ulonglong),
                ("ReadTransferCount", ctypes.c_ulonglong),
                ("WriteTransferCount", ctypes.c_ulonglong),
                ("OtherTransferCount", ctypes.c_ulonglong)]


class _PMC(ctypes.Structure):
    _fields_ = [("cb", wintypes.DWORD),
                ("PageFaultCount", wintypes.DWORD),
                ("PeakWorkingSetSize", ctypes.c_size_t),
                ("WorkingSetSize", ctypes.c_size_t),
                ("QuotaPeakPagedPoolUsage", ctypes.c_size_t),
                ("QuotaPagedPoolUsage", ctypes.c_size_t),
                ("QuotaPeakNonPagedPoolUsage", ctypes.c_size_t),
                ("QuotaNonPagedPoolUsage", ctypes.c_size_t),
                ("PagefileUsage", ctypes.c_size_t),
                ("PeakPagefileUsage", ctypes.c_size_t)]


k32.OpenProcess.argtypes = [wintypes.DWORD, wintypes.BOOL, wintypes.DWORD]
k32.OpenProcess.restype = wintypes.HANDLE
k32.CloseHandle.argtypes = [wintypes.HANDLE]
k32.GetProcessTimes.argtypes = [wintypes.HANDLE] + [ctypes.POINTER(_FILETIME)] * 4
k32.GetProcessTimes.restype = wintypes.BOOL
k32.GetProcessIoCounters.argtypes = [wintypes.HANDLE, ctypes.POINTER(_IO_COUNTERS)]
k32.GetProcessIoCounters.restype = wintypes.BOOL
psapi.GetProcessMemoryInfo.argtypes = [wintypes.HANDLE, ctypes.POINTER(_PMC),
                                       wintypes.DWORD]
psapi.GetProcessMemoryInfo.restype = wintypes.BOOL


def _ft(v: _FILETIME) -> int:
    """FILETIME -> 100 ns 单位整数。"""
    return (v.dwHighDateTime << 32) | v.dwLowDateTime


class ProcStats:
    """进程 CPU / 内存 / IO 的逐格采样。第一次 step() 只做基准，返回 None。"""

    def __init__(self, pid: int):
        self.pid = int(pid)
        self.h = k32.OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, False, self.pid)
        self._prev_cpu = None
        self._prev_io = None

    def close(self):
        if self.h:
            k32.CloseHandle(self.h)
            self.h = None

    def step(self, wall_ms: float):
        """wall_ms = 本格墙钟毫秒。返回 dict 或 None（首次/失败）。"""
        if not self.h:
            return None
        ct, xt, _c, _e = (_FILETIME() for _ in range(4))
        if not k32.GetProcessTimes(self.h, ctypes.byref(ct), ctypes.byref(xt),
                                   ctypes.byref(_c), ctypes.byref(_e)):
            return None
        cpu = _ft(ct) + _ft(xt)                      # 100 ns
        io = _IO_COUNTERS()
        have_io = bool(k32.GetProcessIoCounters(self.h, ctypes.byref(io)))
        pmc = _PMC()
        pmc.cb = ctypes.sizeof(_PMC)
        have_mem = bool(psapi.GetProcessMemoryInfo(self.h, ctypes.byref(pmc),
                                                   pmc.cb))

        prev_cpu, prev_io = self._prev_cpu, self._prev_io
        self._prev_cpu = cpu
        if have_io:
            self._prev_io = (io.ReadTransferCount, io.WriteTransferCount)
        if prev_cpu is None or wall_ms <= 0:
            return None

        cpu_frac = (cpu - prev_cpu) / 1e4 / wall_ms          # 1.0 = 一核满载
        out = {"cpu": max(0.0, cpu_frac)}
        if have_mem:
            out["rss_mb"] = pmc.WorkingSetSize / (1 << 20)
        if have_io and prev_io:
            rd = (io.ReadTransferCount - prev_io[0]) / wall_ms / 1024.0   # MB/s
            wr = (io.WriteTransferCount - prev_io[1]) / wall_ms / 1024.0
            if rd >= 0:
                out["io_r_mbs"] = rd
            if wr >= 0:
                out["io_w_mbs"] = wr
        return out
