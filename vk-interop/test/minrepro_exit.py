"""最小复现 + 崩溃点定位：把未处理异常写进文件（退出阶段 stderr 可能已关闭）。

用法：python minrepro_exit.py 1   # 1 帧；0 = 只建节点
崩溃点写在 %TEMP%\\opencode\\crash.txt（模块名+偏移）。
"""
import ctypes
import os
import sys
from ctypes import wintypes

import vapoursynth as vs

log = os.path.join(os.environ.get("TEMP", "."), "opencode", "crash.txt")
fd = os.open(log, os.O_WRONLY | os.O_CREAT | os.O_TRUNC)

k32 = ctypes.WinDLL("kernel32", use_last_error=True)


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


EXC = ctypes.CFUNCTYPE(ctypes.c_long, ctypes.c_void_p)


def handler(info):
    p = ctypes.cast(info, ctypes.POINTER(ctypes.c_void_p))
    code = p[0] & 0xFFFFFFFF
    addr = p[2]
    os.write(fd, ("UNHANDLED code=%08x at %s\n" % (code, where(addr))).encode())
    return 0


cb = EXC(handler)
k32.SetUnhandledExceptionFilter(ctypes.cast(cb, ctypes.c_void_p))

core = vs.core
core.std.LoadPlugin(r"E:/code/dlssg-vfi/vs-dlssg/bin/vdlssg.dll")

n = int(sys.argv[1]) if len(sys.argv) > 1 else 1
parts = [core.std.BlankClip(width=640, height=360, length=1, format=vs.YUV420P8,
                            color=[v, 128, 128]) for v in (20, 60, 100, 140, 180, 220, 200, 160)]
src = core.std.Splice(parts)
out = core.vdlssg.FrameGen(src, multi=2, gpu=0)
vals = [int(out.get_frame(i)[0][0, 320]) for i in range(n)]
print("n=%d vals=%s" % (n, vals), flush=True)
