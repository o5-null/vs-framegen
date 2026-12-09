#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
dbgwatch.py — 最小 Windows 用户态调试宿主（临时探针，不属于生产代码）。

目的：不依赖 cdb/lldb，抓 mpv 在 nvoglv64.dll 里的 0xC0000005，并把出故障线程
的栈按「模块 + 偏移」打印出来（x64 release 构建没有符号，模块名+偏移已足够定位
是谁在调驱动：nvoglv64 <- libmpv-2.dll / VapourSynth.dll / vsxexport.dll）。

用法：
    python dbgwatch.py --exe <path\\mpv.exe> [--log out.txt] -- <mpv args...>
    python dbgwatch.py --attach <pid> [--log out.txt]

实现要点：
  * CreateProcessW 带 DEBUG_ONLY_THIS_PROCESS（或 DebugActiveProcess 附加）；
  * WaitForDebugEvent 循环，遇 0xC0000005 记录异常地址、线程、CONTEXT；
  * 用 ReadProcessMemory 读该线程栈 [Rsp, Rsp+128K)，逐 8 字节扫描落在任何已加载
    模块 [Base, Base+SizeOfImage) 内的值，按栈上顺序当作调用链输出；
  * 抓完即 TerminateProcess，避免留下异常进程。
"""
import argparse
import ctypes
import ctypes.wintypes as wintypes
import os
import struct
import sys
import time

k32 = ctypes.WinDLL("kernel32", use_last_error=True)
psapi = ctypes.WinDLL("psapi", use_last_error=True)

# ---------------- 常量 ----------------
DEBUG_ONLY_THIS_PROCESS = 0x00000002
DEBUG_PROCESS = 0x00000001
EXCEPTION_DEBUG_EVENT = 1
CREATE_THREAD_DEBUG_EVENT = 2
CREATE_PROCESS_DEBUG_EVENT = 3
EXIT_THREAD_DEBUG_EVENT = 4
EXIT_PROCESS_DEBUG_EVENT = 5
LOAD_DLL_DEBUG_EVENT = 6
UNLOAD_DLL_DEBUG_EVENT = 7
OUTPUT_DEBUG_STRING_EVENT = 8
RIP_EVENT = 9

DBG_CONTINUE = 0x00010002
DBG_EXCEPTION_NOT_HANDLED = 0x80010001

EXCEPTION_ACCESS_VIOLATION = 0xC0000005
CONTEXT_AMD64 = 0x00100000
CONTEXT_FULL = 0x0000001F
CONTEXT_SIZE = 0x4D0          # sizeof(CONTEXT) on x64
CTX_FLAGS_OFF = 0x30
CTX_RSP_OFF = 0x98
CTX_RIP_OFF = 0xF8

STACK_SCAN_BYTES = 0x20000    # 128 KiB


# ---------------- 结构 ----------------
class EXCEPTION_RECORD(ctypes.Structure):
    _fields_ = [
        ("ExceptionCode", wintypes.DWORD),
        ("ExceptionFlags", wintypes.DWORD),
        ("ExceptionRecord", ctypes.c_void_p),
        ("ExceptionAddress", ctypes.c_void_p),
        ("NumberParameters", wintypes.DWORD),
        ("ExceptionInformation", ctypes.c_ulonglong * 15),
    ]


class EXCEPTION_DEBUG_INFO(ctypes.Structure):
    _fields_ = [("ExceptionRecord", EXCEPTION_RECORD),
                ("dwFirstChance", wintypes.DWORD)]


class CREATE_THREAD_DEBUG_INFO(ctypes.Structure):
    _fields_ = [("hThread", wintypes.HANDLE),
                ("lpThreadLocalBase", ctypes.c_void_p),
                ("lpStartAddress", ctypes.c_void_p)]


class CREATE_PROCESS_DEBUG_INFO(ctypes.Structure):
    _fields_ = [("hFile", wintypes.HANDLE),
                ("hProcess", wintypes.HANDLE),
                ("hThread", wintypes.HANDLE),
                ("lpBaseOfImage", ctypes.c_void_p),
                ("dwDebugInfoFileOffset", wintypes.DWORD),
                ("nDebugInfoSize", wintypes.DWORD),
                ("lpThreadLocalBase", ctypes.c_void_p),
                ("lpStartAddress", ctypes.c_void_p),
                ("lpImageName", ctypes.c_void_p),
                ("fUnicode", wintypes.WORD)]


class EXIT_THREAD_DEBUG_INFO(ctypes.Structure):
    _fields_ = [("dwExitCode", wintypes.DWORD)]


class EXIT_PROCESS_DEBUG_INFO(ctypes.Structure):
    _fields_ = [("dwExitCode", wintypes.DWORD)]


class LOAD_DLL_DEBUG_INFO(ctypes.Structure):
    _fields_ = [("hFile", wintypes.HANDLE),
                ("lpBaseOfDll", ctypes.c_void_p),
                ("dwDebugInfoFileOffset", wintypes.DWORD),
                ("nDebugInfoSize", wintypes.DWORD),
                ("lpImageName", ctypes.c_void_p),
                ("fUnicode", wintypes.WORD)]


class UNLOAD_DLL_DEBUG_INFO(ctypes.Structure):
    _fields_ = [("lpBaseOfDll", ctypes.c_void_p)]


class OUTPUT_DEBUG_STRING_INFO(ctypes.Structure):
    _fields_ = [("lpDebugStringData", ctypes.c_void_p),
                ("fUnicode", wintypes.WORD),
                ("nDebugStringLength", wintypes.WORD)]


class RIP_INFO(ctypes.Structure):
    _fields_ = [("dwError", wintypes.DWORD), ("dwType", wintypes.DWORD)]


class _U(ctypes.Union):
    _fields_ = [("Exception", EXCEPTION_DEBUG_INFO),
                ("CreateThread", CREATE_THREAD_DEBUG_INFO),
                ("CreateProcessInfo", CREATE_PROCESS_DEBUG_INFO),
                ("ExitThread", EXIT_THREAD_DEBUG_INFO),
                ("ExitProcess", EXIT_PROCESS_DEBUG_INFO),
                ("LoadDll", LOAD_DLL_DEBUG_INFO),
                ("UnloadDll", UNLOAD_DLL_DEBUG_INFO),
                ("DebugString", OUTPUT_DEBUG_STRING_INFO),
                ("RipInfo", RIP_INFO)]


class DEBUG_EVENT(ctypes.Structure):
    _anonymous_ = ("u",)
    _fields_ = [("dwDebugEventCode", wintypes.DWORD),
                ("dwProcessId", wintypes.DWORD),
                ("dwThreadId", wintypes.DWORD),
                ("u", _U)]


class STARTUPINFOW(ctypes.Structure):
    _fields_ = [("cb", wintypes.DWORD), ("lpReserved", wintypes.LPWSTR),
                ("lpDesktop", wintypes.LPWSTR), ("lpTitle", wintypes.LPWSTR),
                ("dwX", wintypes.DWORD), ("dwY", wintypes.DWORD),
                ("dwXSize", wintypes.DWORD), ("dwYSize", wintypes.DWORD),
                ("dwXCountChars", wintypes.DWORD), ("dwYCountChars", wintypes.DWORD),
                ("dwFillAttribute", wintypes.DWORD), ("dwFlags", wintypes.DWORD),
                ("wShowWindow", wintypes.WORD), ("cbReserved2", wintypes.WORD),
                ("lpReserved2", ctypes.c_void_p),
                ("hStdInput", wintypes.HANDLE), ("hStdOutput", wintypes.HANDLE),
                ("hStdError", wintypes.HANDLE)]


class PROCESS_INFORMATION(ctypes.Structure):
    _fields_ = [("hProcess", wintypes.HANDLE), ("hThread", wintypes.HANDLE),
                ("dwProcessId", wintypes.DWORD), ("dwThreadId", wintypes.DWORD)]


class MODULEINFO(ctypes.Structure):
    _fields_ = [("lpBaseOfDll", ctypes.c_void_p),
                ("SizeOfImage", wintypes.DWORD),
                ("EntryPoint", ctypes.c_void_p)]


k32.CreateProcessW.argtypes = [wintypes.LPCWSTR, wintypes.LPWSTR, ctypes.c_void_p,
                               ctypes.c_void_p, wintypes.BOOL, wintypes.DWORD,
                               ctypes.c_void_p, wintypes.LPCWSTR,
                               ctypes.POINTER(STARTUPINFOW),
                               ctypes.POINTER(PROCESS_INFORMATION)]
k32.CreateProcessW.restype = wintypes.BOOL
k32.WaitForDebugEvent.argtypes = [ctypes.POINTER(DEBUG_EVENT), wintypes.DWORD]
k32.ContinueDebugEvent.argtypes = [wintypes.DWORD, wintypes.DWORD, wintypes.DWORD]
k32.GetThreadContext.argtypes = [wintypes.HANDLE, ctypes.c_void_p]
k32.SetThreadContext.argtypes = [wintypes.HANDLE, ctypes.c_void_p]
k32.ReadProcessMemory.argtypes = [wintypes.HANDLE, ctypes.c_void_p, ctypes.c_void_p,
                                  ctypes.c_size_t, ctypes.POINTER(ctypes.c_size_t)]
k32.OpenThread.argtypes = [wintypes.DWORD, wintypes.BOOL, wintypes.DWORD]
k32.OpenThread.restype = wintypes.HANDLE
k32.DebugActiveProcess.argtypes = [wintypes.DWORD]
k32.DebugSetProcessKillOnExit.argtypes = [wintypes.BOOL]
psapi.EnumProcessModulesEx.argtypes = [wintypes.HANDLE, ctypes.c_void_p, wintypes.DWORD,
                                       ctypes.POINTER(wintypes.DWORD), wintypes.DWORD]
psapi.GetModuleInformation.argtypes = [wintypes.HANDLE, ctypes.c_void_p,
                                       ctypes.POINTER(MODULEINFO), wintypes.DWORD]
psapi.GetModuleBaseNameW.argtypes = [wintypes.HANDLE, ctypes.c_void_p, wintypes.LPWSTR,
                                     wintypes.DWORD]

THREAD_GET_CONTEXT = 0x0008
THREAD_QUERY_INFORMATION = 0x0040
LIST_MODULES_ALL = 0x03


def mod_name(h_proc, base):
    buf = ctypes.create_unicode_buffer(512)
    psapi.GetModuleBaseNameW(h_proc, base, buf, 512)
    return buf.value


class Watcher:
    def __init__(self, logf):
        self.logf = logf
        self.modules = {}       # base(int) -> (name, size)
        self.threads = {}       # tid -> hThread
        self.h_proc = None
        self.pid = None
        self.load_events = 0
        self.exception_count = {}   # code -> count
        self.first_av_logged = False

    def w(self, *a):
        line = " ".join(str(x) for x in a)
        print(line, flush=True)
        self.logf.write(line + "\n")
        self.logf.flush()

    # --- 模块表 ---
    def refresh_modules(self):
        need = wintypes.DWORD()
        arr = (ctypes.c_void_p * 1024)()
        if not psapi.EnumProcessModulesEx(self.h_proc, arr, ctypes.sizeof(arr),
                                          ctypes.byref(need), LIST_MODULES_ALL):
            return
        n = need.value // ctypes.sizeof(ctypes.c_void_p)
        mods = {}
        for i in range(n):
            base = arr[i]
            mi = MODULEINFO()
            if psapi.GetModuleInformation(self.h_proc, base, ctypes.byref(mi),
                                          ctypes.sizeof(mi)):
                mods[int(base)] = (mod_name(self.h_proc, base),
                                   mi.SizeOfImage, int(mi.EntryPoint or 0))
        self.modules = mods

    def resolve(self, addr):
        for base, (name, size, _) in self.modules.items():
            if base <= addr < base + size:
                return "%s+0x%x" % (name, addr - base)
        return None

    # --- 线程上下文 / 栈 ---
    def get_ctx(self, h_thread):
        buf = (ctypes.c_ubyte * CONTEXT_SIZE)()
        struct.pack_into("<I", buf, CTX_FLAGS_OFF, CONTEXT_AMD64 | CONTEXT_FULL)
        if not k32.GetThreadContext(h_thread, buf):
            return None
        rsp = struct.unpack_from("<Q", buf, CTX_RSP_OFF)[0]
        rip = struct.unpack_from("<Q", buf, CTX_RIP_OFF)[0]
        return rsp, rip

    def read_mem(self, addr, size):
        buf = (ctypes.c_char * size)()
        got = ctypes.c_size_t(0)
        if not k32.ReadProcessMemory(self.h_proc, ctypes.c_void_p(addr), buf, size,
                                     ctypes.byref(got)):
            if got.value == 0:
                return b""
        return buf.raw[:got.value]

    def dump_stack(self, tid, h_thread, why):
        ctx = self.get_ctx(h_thread)
        if not ctx:
            self.w("    [ctx] GetThreadContext failed err=%d" % ctypes.get_last_error())
            return
        rsp, rip = ctx
        self.w("    [%s] tid=%d RSP=0x%x RIP=0x%x -> %s" %
               (why, tid, rsp, rip, self.resolve(rip) or "?"))
        data = self.read_mem(rsp, STACK_SCAN_BYTES)
        if not data:
            self.w("    [stack] unreadable")
            return
        hits = 0
        self.w("    [stack scan from RSP, only values inside modules]")
        for off in range(0, len(data) - 8, 8):
            v = struct.unpack_from("<Q", data, off)[0]
            s = self.resolve(v)
            if s:
                hits += 1
                self.w("      +0x%05x  %016x  %s" % (off, v, s))
                if hits >= 40:
                    break

    def handle(self, ev):
        code = ev.dwDebugEventCode
        tid = ev.dwThreadId
        if code == CREATE_PROCESS_DEBUG_EVENT:
            self.h_proc = ev.CreateProcessInfo.hProcess
            self.threads[tid] = ev.CreateProcessInfo.hThread
            self.w("== process created pid=%d image=%s" %
                   (ev.dwProcessId, self.resolve(int(ev.CreateProcessInfo.lpBaseOfImage or 0))))
            self.refresh_modules()
        elif code == CREATE_THREAD_DEBUG_EVENT:
            self.threads[tid] = ev.CreateThread.hThread
        elif code == EXIT_THREAD_DEBUG_EVENT:
            h = self.threads.pop(tid, None)
            if h:
                k32.CloseHandle(h)
        elif code == LOAD_DLL_DEBUG_EVENT:
            self.load_events += 1
            if ev.LoadDll.hFile:
                k32.CloseHandle(ev.LoadDll.hFile)
            if self.load_events % 8 == 1:
                self.refresh_modules()
        elif code == EXCEPTION_DEBUG_EVENT:
            rec = ev.Exception.ExceptionRecord
            exc_code = rec.ExceptionCode & 0xFFFFFFFF
            addr = int(rec.ExceptionAddress or 0)
            self.exception_count[exc_code] = self.exception_count.get(exc_code, 0) + 1
            self.w("~~ exception 0x%08x at %s first=%d nparams=%d info0=0x%x info1=0x%x tid=%d" % (
                exc_code, self.resolve(addr) or ("0x%x" % addr),
                ev.Exception.dwFirstChance, rec.NumberParameters,
                rec.ExceptionInformation[0] if rec.NumberParameters > 0 else 0,
                rec.ExceptionInformation[1] if rec.NumberParameters > 1 else 0,
                tid))
            if exc_code == EXCEPTION_ACCESS_VIOLATION:
                # 只在第一次 AV（或非首次机会）详细打印，避免噪声
                first = ev.Exception.dwFirstChance
                if not self.first_av_logged or not first:
                    self.first_av_logged = True
                    rw = ""
                    if rec.NumberParameters >= 2:
                        rw = " op=%d target=0x%x" % (
                            rec.ExceptionInformation[0], rec.ExceptionInformation[1])
                    self.w("!! ACCESS_VIOLATION addr=%s (0x%x)%s first_chance=%d tid=%d" %
                           (self.resolve(addr) or "?", addr, rw, first, tid))
                    self.refresh_modules()
                    h = self.threads.get(tid)
                    if h:
                        self.dump_stack(tid, h, "faulting thread")
                    # 其它线程的栈也打印，便于看并发状态（限 6 个）
                    others = [t for t in self.threads if t != tid][:6]
                    for t in others:
                        self.dump_stack(t, self.threads[t], "other thread")
                    k32.TerminateProcess(self.h_proc, 0xC0000005)
                return DBG_EXCEPTION_NOT_HANDLED
            if exc_code in (0x406D1388, 0x80000003, 0x80000004, 0x40010006):
                return DBG_EXCEPTION_NOT_HANDLED
            if exc_code == 0xE24C4A02:
                # LuaJIT 外部展开用的自定义异常码：必须交回应用，否则 Lua 的
                # unwinder 不运行，状态被破坏（实测 mpv 直接 exit(1)）。
                return DBG_EXCEPTION_NOT_HANDLED
            if exc_code == 0xC0000409:
                # fast-fail：内核会反复重放，这里立刻记录并终止，避免死循环。
                h = self.threads.get(tid)
                if h:
                    self.dump_stack(tid, h, "fastfail")
                k32.TerminateProcess(self.h_proc, 0xC0000409)
                return DBG_CONTINUE
        return DBG_CONTINUE


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--exe")
    ap.add_argument("--attach", type=int)
    ap.add_argument("--log", default="results/dbgwatch.log")
    ap.add_argument("--timeout", type=float, default=600)
    ap.add_argument("--cwd", default=None)
    ap.add_argument("rest", nargs=argparse.REMAINDER)
    a = ap.parse_args()

    logf = open(os.path.abspath(a.log), "w", encoding="utf-8", buffering=1)
    w = Watcher(logf)

    if a.attach:
        if not k32.DebugActiveProcess(a.attach):
            w.w("DebugActiveProcess failed err=%d" % ctypes.get_last_error())
            return 2
        k32.DebugSetProcessKillOnExit(False)
        w.pid = a.attach
        w.h_proc = k32.OpenProcess(0x1F0FFF, False, a.attach)
        w.w("attached to pid=%d hproc=%s" % (a.attach, w.h_proc))
        w.refresh_modules()
    else:
        if not a.exe:
            w.w("need --exe or --attach")
            return 2
        args = [x for x in a.rest if x != "--"]
        cmdline = subprocess_list2cmdline([a.exe] + args)
        si = STARTUPINFOW()
        si.cb = ctypes.sizeof(si)
        pi = PROCESS_INFORMATION()
        if not k32.CreateProcessW(a.exe, cmdline, None, None, False,
                                  DEBUG_ONLY_THIS_PROCESS, None,
                                  a.cwd or os.path.dirname(a.exe),
                                  ctypes.byref(si), ctypes.byref(pi)):
            w.w("CreateProcessW failed err=%d" % ctypes.get_last_error())
            return 2
        w.pid = pi.dwProcessId
        w.h_proc = pi.hProcess
        w.w("== launched pid=%d: %s" % (pi.dwProcessId, cmdline))
        k32.CloseHandle(pi.hThread)

    ev = DEBUG_EVENT()
    t0 = time.time()
    exit_code = None
    while True:
        if not k32.WaitForDebugEvent(ctypes.byref(ev), 1000):
            if time.time() - t0 > a.timeout:
                w.w("!! timeout")
                k32.TerminateProcess(w.h_proc, 0xFFFFFFF0)
            continue
        cont = w.handle(ev)
        if ev.dwDebugEventCode == EXIT_PROCESS_DEBUG_EVENT:
            exit_code = ev.ExitProcess.dwExitCode
            k32.ContinueDebugEvent(ev.dwProcessId, ev.dwThreadId, DBG_CONTINUE)
            w.w("== process exited code=0x%x (%d)" % (exit_code & 0xFFFFFFFF,
                                                      exit_code if exit_code < 2**31 else exit_code - 2**32))
            break
        k32.ContinueDebugEvent(ev.dwProcessId, ev.dwThreadId, cont)
    w.w("== exceptions seen: " + ", ".join(
        "0x%x x%d" % (k, v) for k, v in sorted(w.exception_count.items())))
    logf.close()
    return 0


def subprocess_list2cmdline(args):
    out = []
    for a in args:
        if not a or any(c in a for c in ' \t"'):
            out.append('"' + a.replace('"', '\\"') + '"')
        else:
            out.append(a)
    return " ".join(out)


if __name__ == "__main__":
    sys.exit(main())
