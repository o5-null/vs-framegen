"""
进程/线程状态查询：NtQuerySystemInformation(SystemProcessInformation)。

一次调用拿到全系统所有进程的所有线程，含：
  - 线程状态 State（Running / Waiting / Ready …）
  - 等待原因 WaitReason（UserRequest / WrQueue / Suspended …）
  - 上下文切换累计次数 ContextSwitchCount（相邻差值 = 被调度频率）
  - 线程内核态/用户态时间

比 GetThreadTimes 或 QueryThreadCycleTime 多出的关键信息是"等待原因"，
这才能回答"这个线程这一刻在等什么"。
"""

import ctypes
import ctypes.wintypes as wt

ntdll = ctypes.WinDLL("ntdll", use_last_error=True)
ntdll.NtQuerySystemInformation.argtypes = [
    ctypes.c_ulong, ctypes.c_void_p, ctypes.c_ulong, ctypes.POINTER(ctypes.c_ulong)
]
ntdll.NtQuerySystemInformation.restype = ctypes.c_long

SYSTEM_PROCESS_INFORMATION_CLASS = 5

STATE_NAMES = {
    0: "Init",
    1: "Ready",
    2: "Running",
    3: "Standby",
    4: "Terminated",
    5: "Waiting",
    6: "Transition",
    7: "Deferred",
}

# KWAIT_REASON（Windows 完整枚举）。注意：用户态同步等待在多数情况下都报
# UserRequest(6)，所以这个字段只能粗分"等内核对象 / 等 I/O / 被挂起"，
# 不能区分"等事件"和"等互斥量" —— 真正区分要靠上下文切换率与 CPU 占用。
WAIT_NAMES = {
    0: "Executive",
    1: "FreePage",
    2: "PageIn",
    3: "PoolAllocation",
    4: "DelayExecution",
    5: "Suspended",
    6: "UserRequest",
    7: "WrExecutive",
    8: "WrFreePage",
    9: "WrPageIn",
    10: "WrPoolAllocation",
    11: "WrDelayExecution",
    12: "WrSuspended",
    13: "WrUserRequest",
    14: "WrEventPair",
    15: "WrQueue",
    16: "WrLpcReceive",
    17: "WrLpcReply",
    18: "WrVirtualMemory",
    19: "WrPageOut",
    20: "WrRendezvous",
    21: "WrKeyedEvent",
    22: "WrTerminated",
    23: "WrProcessInSwap",
    24: "WrCpuRateControl",
    25: "WrCalloutStack",
    26: "WrKernel",
    27: "WrResource",
    28: "WrPushLock",
    29: "WrMutex",
    30: "WrQuantumEnd",
    31: "WrDispatchInt",
    32: "WrPreempted",
    33: "WrYieldExecution",
    34: "WrFastMutex",
    35: "WrGuardedMutex",
    36: "WrRundown",
    37: "WrAlertByThreadId",
    38: "WrDeferredPreempt",
    39: "WrPhysicalFault",
    40: "WrIoRing",
    41: "WrMdlCache",
}


class UNICODE_STRING(ctypes.Structure):
    _fields_ = [
        ("Length", ctypes.c_ushort),
        ("MaximumLength", ctypes.c_ushort),
        ("Buffer", ctypes.c_void_p),
    ]


class CLIENT_ID(ctypes.Structure):
    _fields_ = [("UniqueProcess", ctypes.c_void_p),
                ("UniqueThread", ctypes.c_void_p)]


class SYSTEM_THREAD_INFORMATION(ctypes.Structure):
    _fields_ = [
        ("KernelTime", ctypes.c_int64),
        ("UserTime", ctypes.c_int64),
        ("CreateTime", ctypes.c_int64),
        ("WaitTime", ctypes.c_ulong),
        ("pad", ctypes.c_ulong),
        ("StartAddress", ctypes.c_void_p),
        ("ClientId", CLIENT_ID),
        ("Priority", ctypes.c_long),
        ("BasePriority", ctypes.c_long),
        ("ContextSwitchCount", ctypes.c_ulong),
        ("State", ctypes.c_ulong),
        ("WaitReason", ctypes.c_ulong),
    ]


class SYSTEM_PROCESS_INFORMATION(ctypes.Structure):
    _fields_ = [
        ("NextEntryOffset", ctypes.c_ulong),
        ("NumberOfThreads", ctypes.c_ulong),
        ("WorkingSetPrivateSize", ctypes.c_int64),
        ("HardFaultCount", ctypes.c_ulong),
        ("NumberOfThreadsHighWatermark", ctypes.c_ulong),
        ("CycleTime", ctypes.c_uint64),
        ("CreateTime", ctypes.c_int64),
        ("UserTime", ctypes.c_int64),
        ("KernelTime", ctypes.c_int64),
        ("ImageName", UNICODE_STRING),
        ("BasePriority", ctypes.c_long),
        ("pad0", ctypes.c_ulong),
        ("UniqueProcessId", ctypes.c_void_p),
        ("InheritedFromUniqueProcessId", ctypes.c_void_p),
        ("HandleCount", ctypes.c_ulong),
        ("SessionId", ctypes.c_ulong),
        ("UniqueProcessKey", ctypes.c_void_p),
        ("PeakVirtualSize", ctypes.c_size_t),
        ("VirtualSize", ctypes.c_size_t),
        ("PageFaultCount", ctypes.c_ulong),
        ("pad1", ctypes.c_ulong),
        ("PeakWorkingSetSize", ctypes.c_size_t),
        ("WorkingSetSize", ctypes.c_size_t),
        ("QuotaPeakPagedPoolUsage", ctypes.c_size_t),
        ("QuotaPagedPoolUsage", ctypes.c_size_t),
        ("QuotaPeakNonPagedPoolUsage", ctypes.c_size_t),
        ("QuotaNonPagedPoolUsage", ctypes.c_size_t),
        ("PagefileUsage", ctypes.c_size_t),
        ("PeakPagefileUsage", ctypes.c_size_t),
        ("PrivatePageCount", ctypes.c_size_t),
        ("ReadOperationCount", ctypes.c_int64),
        ("WriteOperationCount", ctypes.c_int64),
        ("OtherOperationCount", ctypes.c_int64),
        ("ReadTransferCount", ctypes.c_int64),
        ("WriteTransferCount", ctypes.c_int64),
        ("OtherTransferCount", ctypes.c_int64),
    ]


def _query_buffer():
    size = 1 << 20
    buf = ctypes.create_string_buffer(size)
    for _ in range(8):
        need = ctypes.c_ulong(0)
        st = ntdll.NtQuerySystemInformation(
            SYSTEM_PROCESS_INFORMATION_CLASS, buf, size, ctypes.byref(need))
        if st == 0:
            return buf
        # STATUS_INFO_LENGTH_MISMATCH = 0xC0000004
        if (st & 0xFFFFFFFF) != 0xC0000004:
            raise OSError(f"NtQuerySystemInformation 失败: 0x{st & 0xFFFFFFFF:08X}")
        size = max(need.value, size * 2)
        buf = ctypes.create_string_buffer(size)
    raise OSError("NtQuerySystemInformation 缓冲区一直不够")


def snapshot_threads(pid):
    """返回 {tid: dict(state, wait, ctx, kernel_us, user_us)}，只含指定进程。"""
    buf = _query_buffer()
    base = ctypes.addressof(buf)
    off = 0
    while True:
        p = SYSTEM_PROCESS_INFORMATION.from_address(base + off)
        if p.UniqueProcessId and int(p.UniqueProcessId) == pid:
            out = {}
            tbase = base + off + ctypes.sizeof(SYSTEM_PROCESS_INFORMATION)
            sz = ctypes.sizeof(SYSTEM_THREAD_INFORMATION)
            for i in range(p.NumberOfThreads):
                t = SYSTEM_THREAD_INFORMATION.from_address(tbase + i * sz)
                tid = int(t.ClientId.UniqueThread)
                out[tid] = {
                    "state": t.State,
                    "state_name": STATE_NAMES.get(t.State, str(t.State)),
                    "wait": t.WaitReason,
                    "wait_name": WAIT_NAMES.get(t.WaitReason, str(t.WaitReason)),
                    "ctx": t.ContextSwitchCount,
                    "kernel_us": t.KernelTime // 10,
                    "user_us": t.UserTime // 10,
                }
            return out
        if p.NextEntryOffset == 0:
            break
        off += p.NextEntryOffset
    return {}
