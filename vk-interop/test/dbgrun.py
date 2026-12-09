"""用最小调试器跑 minrepro_exit.py，打印异常地址落在哪个模块（定位退出阶段的 AV）。

用法：python dbgrun.py minrepro_exit.py 1
"""
import ctypes
import os
import sys
from ctypes import wintypes

k32 = ctypes.WinDLL("kernel32", use_last_error=True)

DEBUG_PROCESS = 0x00000001
EXCEPTION_DEBUG_EVENT = 1
CREATE_PROCESS_DEBUG_EVENT = 3
EXIT_PROCESS_DEBUG_EVENT = 5
DBG_CONTINUE = 0x00010002
DBG_EXCEPTION_NOT_HANDLED = 0x80010001


class STARTUPINFOW(ctypes.Structure):
    _fields_ = [("cb", wintypes.DWORD), ("lpReserved", wintypes.LPWSTR),
                ("lpDesktop", wintypes.LPWSTR), ("lpTitle", wintypes.LPWSTR),
                ("dwX", wintypes.DWORD), ("dwY", wintypes.DWORD),
                ("dwXSize", wintypes.DWORD), ("dwYSize", wintypes.DWORD),
                ("dwXCountChars", wintypes.DWORD), ("dwYCountChars", wintypes.DWORD),
                ("dwFillAttribute", wintypes.DWORD), ("dwFlags", wintypes.DWORD),
                ("wShowWindow", wintypes.WORD), ("cbReserved2", wintypes.WORD),
                ("lpReserved2", ctypes.c_void_p), ("hStdInput", wintypes.HANDLE),
                ("hStdOutput", wintypes.HANDLE), ("hStdError", wintypes.HANDLE)]


class PROCESS_INFORMATION(ctypes.Structure):
    _fields_ = [("hProcess", wintypes.HANDLE), ("hThread", wintypes.HANDLE),
                ("dwProcessId", wintypes.DWORD), ("dwThreadId", wintypes.DWORD)]


class EXCEPTION_RECORD(ctypes.Structure):
    _fields_ = [("ExceptionCode", wintypes.DWORD), ("ExceptionFlags", wintypes.DWORD),
                ("ExceptionRecord", ctypes.c_void_p), ("ExceptionAddress", ctypes.c_void_p),
                ("NumberParameters", wintypes.DWORD), ("ExceptionInformation", ctypes.c_size_t * 15)]


class EXCEPTION_DEBUG_INFO(ctypes.Structure):
    _fields_ = [("ExceptionRecord", EXCEPTION_RECORD), ("dwFirstChance", wintypes.DWORD)]


class DEBUG_EVENT(ctypes.Structure):
    _fields_ = [("dwDebugEventCode", wintypes.DWORD), ("dwProcessId", wintypes.DWORD),
                ("dwThreadId", wintypes.DWORD), ("pad", wintypes.DWORD),
                ("u", ctypes.c_byte * 160)]


class MBI(ctypes.Structure):
    _fields_ = [("BaseAddress", ctypes.c_void_p), ("AllocationBase", ctypes.c_void_p),
                ("AllocationProtect", wintypes.DWORD), ("a", wintypes.DWORD),
                ("RegionSize", ctypes.c_size_t), ("State", wintypes.DWORD),
                ("Protect", wintypes.DWORD), ("Type", wintypes.DWORD), ("b", wintypes.DWORD)]


def where(addr):
    mbi = MBI()
    if k32.VirtualQuery(ctypes.c_void_p(addr), ctypes.byref(mbi), ctypes.sizeof(mbi)) == 0:
        return "?"
    buf = ctypes.create_unicode_buffer(1024)
    k32.GetModuleFileNameW(ctypes.c_void_p(mbi.AllocationBase), buf, 1024)
    return "%s+0x%x" % (os.path.basename(buf.value), addr - (mbi.AllocationBase or 0))


def main():
    cmd = " ".join([sys.executable] + sys.argv[1:])
    si = STARTUPINFOW()
    si.cb = ctypes.sizeof(si)
    pi = PROCESS_INFORMATION()
    if not k32.CreateProcessW(None, ctypes.c_wchar_p(cmd), None, None, False,
                              DEBUG_PROCESS, None, os.getcwd(), ctypes.byref(si),
                              ctypes.byref(pi)):
        print("CreateProcess failed", ctypes.get_last_error())
        return 2
    ev = DEBUG_EVENT()
    while k32.WaitForDebugEvent(ctypes.byref(ev), 0xFFFFFFFF):
        code = 0
        if ev.dwDebugEventCode == EXCEPTION_DEBUG_EVENT:
            info = ctypes.cast(ctypes.byref(ev.u), ctypes.POINTER(EXCEPTION_DEBUG_INFO)).contents
            rec = info.ExceptionRecord
            if rec.ExceptionCode not in (0x80000003, 0x80000004):
                print("EXCEPTION %08x first=%d at %s" % (rec.ExceptionCode, info.dwFirstChance,
                                                         where(rec.ExceptionAddress)), flush=True)
            code = DBG_EXCEPTION_NOT_HANDLED
        else:
            code = DBG_CONTINUE
        k32.ContinueDebugEvent(ev.dwProcessId, ev.dwThreadId, code)
        if ev.dwDebugEventCode == EXIT_PROCESS_DEBUG_EVENT:
            break
    k32.CloseHandle(pi.hProcess)
    k32.CloseHandle(pi.hThread)
    return 0


if __name__ == "__main__":
    sys.exit(main())
