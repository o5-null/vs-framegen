# -*- coding: utf-8 -*-
"""列出每张 NVIDIA 卡的 (CUDA 序号, LUID, UUID)，与 Vulkan 枚举对照。
用于双 3080（device id 相同）时判断谁是“显卡 A / 显卡 B”。"""
import ctypes
from ctypes import wintypes

cuda = ctypes.WinDLL("nvcuda.dll")


def check(rc):
    if rc != 0:
        name = ctypes.c_char_p()
        cuda.cuGetErrorName(rc, ctypes.byref(name))
        raise RuntimeError("CUDA error %d (%s)" % (rc, name.value.decode() if name.value else "?"))


cuda.cuInit(0)
check(cuda.cuInit(0))
n = ctypes.c_int()
check(cuda.cuDeviceGetCount(ctypes.byref(n)))
print("CUDA devices:", n.value)
for i in range(n.value):
    dev = ctypes.c_int()
    check(cuda.cuDeviceGet(ctypes.byref(dev), i))
    name = ctypes.create_string_buffer(256)
    check(cuda.cuDeviceGetName(name, 256, dev))
    luid = (ctypes.c_char * 8)()
    node = ctypes.c_uint()
    check(cuda.cuDeviceGetLuid(luid, ctypes.byref(node), dev))
    uuid = (ctypes.c_char * 16)()
    check(cuda.cuDeviceGetUuid(uuid, dev))
    lv = int.from_bytes(luid.raw, "little")
    print("cuda %d  %-20s  LUID=0x%016x (low=0x%x)  node=%d  UUID=%s"
          % (i, name.value.decode(), lv, lv & 0xFFFFFFFF, node.value, uuid.raw.hex()))

# DXGI 顺序里的 LUID，确认 DXGI 序号 <-> 卡
import ctypes
from ctypes import wintypes

dxgi = ctypes.WinDLL("dxgi.dll")
class GUID(ctypes.Structure):
    _fields_ = [("d1", ctypes.c_uint32), ("d2", ctypes.c_uint16),
                ("d3", ctypes.c_uint16), ("d4", ctypes.c_ubyte * 8)]

class LUID(ctypes.Structure):
    _fields_ = [("LowPart", ctypes.c_ulong), ("HighPart", ctypes.c_long)]

class ADAPTER_DESC1(ctypes.Structure):
    _fields_ = [("Description", ctypes.c_wchar * 128), ("VendorId", ctypes.c_uint),
                ("DeviceId", ctypes.c_uint), ("SubSysId", ctypes.c_uint),
                ("Revision", ctypes.c_uint), ("DedicatedVideoMemory", ctypes.c_size_t),
                ("DedicatedSystemMemory", ctypes.c_size_t), ("SharedSystemMemory", ctypes.c_size_t),
                ("AdapterLuid", LUID), ("Flags", ctypes.c_uint)]

CreateDXGIFactory1 = dxgi.CreateDXGIFactory1
CreateDXGIFactory1.argtypes = [ctypes.POINTER(GUID), ctypes.POINTER(ctypes.c_void_p)]
iid = GUID(0x770aae78, 0xf26f, 0x4dba, (ctypes.c_ubyte * 8)(0xa8, 0x29, 0x25, 0x3c, 0x83, 0xd1, 0xb3, 0x87))
factory = ctypes.c_void_p()
check_hr = CreateDXGIFactory1(ctypes.byref(iid), ctypes.byref(factory))
print("CreateDXGIFactory1 hr=0x%08x" % (check_hr & 0xFFFFFFFF))

vtbl = ctypes.cast(factory, ctypes.POINTER(ctypes.POINTER(ctypes.c_void_p)))[0]
EnumAdapters1 = ctypes.WINFUNCTYPE(ctypes.c_long, ctypes.c_void_p, ctypes.c_uint,
                                   ctypes.POINTER(ctypes.c_void_p))(vtbl[12])
idx = 0
while True:
    ad = ctypes.c_void_p()
    hr = EnumAdapters1(factory, idx, ctypes.byref(ad))
    if hr != 0:
        break
    avt = ctypes.cast(ad, ctypes.POINTER(ctypes.POINTER(ctypes.c_void_p)))[0]
    GetDesc1 = ctypes.WINFUNCTYPE(ctypes.c_long, ctypes.c_void_p, ctypes.POINTER(ADAPTER_DESC1))(avt[10])
    desc = ADAPTER_DESC1()
    GetDesc1(ad, ctypes.byref(desc))
    lv = (desc.AdapterLuid.HighPart << 32) | (desc.AdapterLuid.LowPart & 0xFFFFFFFF)
    print("dxgi %d  %-24s vid=%04x did=%04x  LUID=0x%016x" %
          (idx, desc.Description, desc.VendorId, desc.DeviceId, lv))
    idx += 1
