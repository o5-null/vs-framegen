"""
线程归属探查：把线程入口地址映射到所属 DLL，回答"这个线程是谁创建的"。

NtQueryInformationThread(SystemProcessInformation) 里的 StartAddress 在
Windows 10/11 上恒为 0（内核不再暴露），必须改用
NtQueryInformationThread(ThreadQuerySetWin32StartAddress=9) 逐个线程取。
这一步需要 THREAD_QUERY_INFORMATION（同一进程也能开）。

用法：
    python _whois3.py <pid>
"""

import ctypes
import ctypes.wintypes as wt
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import ntquery

k32 = ctypes.WinDLL("kernel32", use_last_error=True)
psapi = ctypes.WinDLL("psapi", use_last_error=True)
ntdll = ctypes.WinDLL("ntdll")

k32.OpenProcess.argtypes = [wt.DWORD, wt.BOOL, wt.DWORD]
k32.OpenProcess.restype = wt.HANDLE
k32.OpenThread.argtypes = [wt.DWORD, wt.BOOL, wt.DWORD]
k32.OpenThread.restype = wt.HANDLE
k32.CloseHandle.argtypes = [wt.HANDLE]
psapi.EnumProcessModulesEx.argtypes = [
    wt.HANDLE, ctypes.c_void_p, wt.DWORD, ctypes.POINTER(wt.DWORD), wt.DWORD]
psapi.GetModuleBaseNameW.argtypes = [wt.HANDLE, wt.HMODULE, wt.LPWSTR, wt.DWORD]
psapi.GetModuleInformation.argtypes = [wt.HANDLE, wt.HMODULE, ctypes.c_void_p, wt.DWORD]
ntdll.NtQueryInformationThread.argtypes = [
    wt.HANDLE, ctypes.c_int, ctypes.c_void_p, ctypes.c_ulong, ctypes.POINTER(ctypes.c_ulong)]
ntdll.NtQueryInformationThread.restype = ctypes.c_long

PROCESS_QUERY_INFORMATION = 0x0400
PROCESS_VM_READ = 0x0010
THREAD_QUERY_INFORMATION = 0x0040
LIST_MODULES_ALL = 0x03
ThreadQuerySetWin32StartAddress = 9


class MODULEINFO(ctypes.Structure):
    _fields_ = [("lpBaseOfDll", ctypes.c_void_p),
                ("SizeOfImage", wt.DWORD),
                ("EntryPoint", ctypes.c_void_p)]


def list_modules(pid):
    h = k32.OpenProcess(PROCESS_QUERY_INFORMATION | PROCESS_VM_READ, False, pid)
    if not h:
        raise OSError(f"OpenProcess({pid}) 失败: {ctypes.get_last_error()}")
    try:
        need = wt.DWORD(0)
        psapi.EnumProcessModulesEx(h, None, 0, ctypes.byref(need), LIST_MODULES_ALL)
        cnt = need.value // ctypes.sizeof(wt.HMODULE)
        arr = (wt.HMODULE * cnt)()
        if not psapi.EnumProcessModulesEx(h, arr, need.value,
                                          ctypes.byref(need), LIST_MODULES_ALL):
            raise OSError("EnumProcessModulesEx 失败")
        out = []
        for i in range(cnt):
            mi = MODULEINFO()
            if not psapi.GetModuleInformation(h, arr[i], ctypes.byref(mi),
                                              ctypes.sizeof(mi)):
                continue
            buf = ctypes.create_unicode_buffer(260)
            psapi.GetModuleBaseNameW(h, arr[i], buf, 260)
            if buf.value:
                out.append((mi.lpBaseOfDll or 0, mi.SizeOfImage, buf.value))
        return out
    finally:
        k32.CloseHandle(h)


def thread_start_address(tid):
    """ThreadQuerySetWin32StartAddress；开不了句柄返回 None。"""
    h = k32.OpenThread(THREAD_QUERY_INFORMATION, False, tid)
    if not h:
        return None
    try:
        addr = ctypes.c_void_p(0)
        ret = ctypes.c_ulong(0)
        st = ntdll.NtQueryInformationThread(
            h, ThreadQuerySetWin32StartAddress,
            ctypes.byref(addr), ctypes.sizeof(addr), ctypes.byref(ret))
        return addr.value if st == 0 else None
    finally:
        k32.CloseHandle(h)


def owner_module(addr, mods):
    for base, size, name in mods:
        if base <= addr < base + size:
            return f"{name}+0x{addr - base:X}"
    return "?"


def main():
    if len(sys.argv) < 2:
        raise SystemExit("用法: python _whois3.py <pid>")
    pid = int(sys.argv[1])
    mods = list_modules(pid)
    snaps = ntquery.snapshot_threads(pid)

    print(f"{'tid':>7}  {'CPU(s)':>8}  {'入口地址':<16} {'所属模块':<34} "
          f"{'状态':<9} {'等待原因':<18} ctx")
    for tid, s in snaps.items():
        addr = thread_start_address(tid)
        cpu = (s["kernel_us"] + s["user_us"]) / 1e6
        if addr:
            print(f"{tid:>7}  {cpu:8.3f}  0x{addr:012X}   "
                  f"{owner_module(addr, mods):<34} {s['state_name']:<9} "
                  f"{s['wait_name']:<18} {s['ctx']}")
        else:
            print(f"{tid:>7}  {cpu:8.3f}  {'打不开':<16} "
                  f"{'?':<34} {s['state_name']:<9} {s['wait_name']:<18} {s['ctx']}")


if __name__ == "__main__":
    main()
