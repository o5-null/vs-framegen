"""Starts a host suspended, loads interpose.dll into it and resumes (the launcher)."""
import ctypes
import os
import subprocess
import sys
from ctypes import wintypes

HERE = os.path.dirname(os.path.abspath(__file__))
DLL = os.path.join(HERE, "interpose.dll")
LOG = os.environ.get("INTERPOSE_LOG", os.path.join(HERE, "interpose.log"))

k32 = ctypes.WinDLL("kernel32", use_last_error=True)
CREATE_SUSPENDED = 0x4
MEM_COMMIT_RESERVE = 0x3000
PAGE_READWRITE = 0x04

k32.CreateProcessW.argtypes = [wintypes.LPCWSTR, wintypes.LPWSTR, ctypes.c_void_p, ctypes.c_void_p,
                               wintypes.BOOL, wintypes.DWORD, ctypes.c_void_p, wintypes.LPCWSTR,
                               ctypes.c_void_p, ctypes.c_void_p]
k32.GetModuleHandleW.argtypes = [wintypes.LPCWSTR]
k32.GetModuleHandleW.restype = ctypes.c_void_p
k32.GetProcAddress.argtypes = [ctypes.c_void_p, ctypes.c_char_p]
k32.GetProcAddress.restype = ctypes.c_void_p
k32.VirtualAllocEx.restype = ctypes.c_void_p
k32.VirtualAllocEx.argtypes = [wintypes.HANDLE, ctypes.c_void_p, ctypes.c_size_t, wintypes.DWORD,
                               wintypes.DWORD]
k32.WriteProcessMemory.argtypes = [wintypes.HANDLE, ctypes.c_void_p, ctypes.c_void_p,
                                   ctypes.c_size_t, ctypes.POINTER(ctypes.c_size_t)]
k32.CreateRemoteThread.argtypes = [wintypes.HANDLE, ctypes.c_void_p, ctypes.c_size_t,
                                   ctypes.c_void_p, ctypes.c_void_p, wintypes.DWORD,
                                   ctypes.c_void_p]
k32.CreateRemoteThread.restype = wintypes.HANDLE
k32.WaitForSingleObject.argtypes = [wintypes.HANDLE, wintypes.DWORD]
k32.GetExitCodeThread.argtypes = [wintypes.HANDLE, ctypes.POINTER(wintypes.DWORD)]
k32.GetExitCodeProcess.argtypes = [wintypes.HANDLE, ctypes.POINTER(wintypes.DWORD)]
k32.ResumeThread.argtypes = [wintypes.HANDLE]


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


def alloc_write(hp, data):
    remote = k32.VirtualAllocEx(hp, None, len(data), MEM_COMMIT_RESERVE, PAGE_READWRITE)
    if not remote:
        raise ctypes.WinError(ctypes.get_last_error())
    written = ctypes.c_size_t()
    buf = ctypes.create_string_buffer(data, len(data))
    if not k32.WriteProcessMemory(hp, ctypes.c_void_p(remote), buf, len(data),
                                  ctypes.byref(written)):
        raise ctypes.WinError(ctypes.get_last_error())
    return remote


def remote_call(hp, fn, arg):
    thread = k32.CreateRemoteThread(hp, None, 0, ctypes.c_void_p(fn),
                                    ctypes.c_void_p(arg) if arg else None, 0, None)
    if not thread:
        raise ctypes.WinError(ctypes.get_last_error())
    k32.WaitForSingleObject(thread, 30000)
    code = wintypes.DWORD()
    k32.GetExitCodeThread(thread, ctypes.byref(code))
    k32.CloseHandle(thread)
    return code.value


def main():
    script = sys.argv[1]
    args = sys.argv[2:]
    cmdline = subprocess.list2cmdline([sys.executable, "-u", os.path.join(HERE, script), *args])
    si = STARTUPINFOW()
    si.cb = ctypes.sizeof(si)
    pi = PROCESS_INFORMATION()
    os.environ["INTERPOSE_LOG"] = LOG
    if not k32.CreateProcessW(None, cmdline, None, None, True, CREATE_SUSPENDED,
                              ctypes.c_void_p(0), HERE, ctypes.byref(si), ctypes.byref(pi)):
        raise ctypes.WinError(ctypes.get_last_error())

    load_addr = k32.GetProcAddress(k32.GetModuleHandleW("kernel32.dll"), b"LoadLibraryW")
    remote_call(pi.hProcess, load_addr, alloc_write(pi.hProcess, (DLL + "\0").encode("utf-16-le")))
    loaded = None
    for _ in range(1):
        # The DLL was just loaded: find its base again by asking the target for the module.
        get_mod = k32.GetProcAddress(k32.GetModuleHandleW("kernel32.dll"), b"GetModuleHandleW")
        name = alloc_write(pi.hProcess, ("interpose.dll\0").encode("utf-16-le"))
        loaded = remote_call(pi.hProcess, get_mod, name)
    if not loaded:
        raise RuntimeError("interpose.dll did not load in the target")

    enable = k32.GetProcAddress(ctypes.c_void_p(loaded), b"InterposeEnable")
    remote_call(pi.hProcess, enable, alloc_write(pi.hProcess, (LOG + "\0").encode("ascii")))

    # The plugin has to be there before its imports can be watched; both dlls live in bin\.
    plugin = os.path.normpath(os.path.join(HERE, "..", "bin", "vdlssg.dll"))
    remote_call(pi.hProcess, load_addr, alloc_write(pi.hProcess, (plugin + "\0").encode("utf-16-le")))
    watch = k32.GetProcAddress(ctypes.c_void_p(loaded), b"InterposeWatch")
    print(f"watched {remote_call(pi.hProcess, watch, 0)} module(s)")

    k32.ResumeThread(pi.hThread)
    k32.WaitForSingleObject(pi.hProcess, 600000)
    code = wintypes.DWORD()
    k32.GetExitCodeProcess(pi.hProcess, ctypes.byref(code))
    print(f"host exit=0x{code.value:08X} log={LOG}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
