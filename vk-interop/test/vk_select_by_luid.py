# -*- coding: utf-8 -*-
"""Vulkan↔CUDA 选卡对齐探针。

用途：验证 k7sfunc 的 VPY_GPU_CHAIN 按 LUID 选卡后，Vulkan 设备是否与
CUDA/代理卡是同一张。需要包环境（vapoursynth + nvcuda 可用）：

    set VS_VULKAN_LUID=0x1555a
    set VS_VULKAN_VALIDATE=1
    vk-interop\dev\mpv-playkit-resident\python.exe vk-interop\test\vk_select_by_luid.py

无 VS_VULKAN_LUID 时只列出枚举，不改任何东西。
"""
import ctypes
import os
import sys

import vapoursynth as vs

core = vs.core
print("== Vulkan 枚举 ==")
devs = core.vulkan_devices
for d in devs:
    print("  idx=%d name=%r type=%s mem=%.1fMiB uuid=%s usable=%s" % (
        d["index"], d["name"], d["type"], d["device_memory"] / 2**20, d["uuid"], d["usable"]))

# LUID 只有 LUID 字段可用，pyx 的 vulkan_devices 不暴露 LUID；这里靠 CUDA 侧的 LUID->UUID 映射比对
cuda = ctypes.WinDLL("nvcuda.dll")
cuda.cuInit(0)
n = ctypes.c_int()
cuda.cuDeviceGetCount(ctypes.byref(n))
luid_to_uuid = {}
for i in range(n.value):
    dev = ctypes.c_int()
    cuda.cuDeviceGet(ctypes.byref(dev), i)
    luid = (ctypes.c_char * 8)()
    node = ctypes.c_uint()
    cuda.cuDeviceGetLuid(luid, ctypes.byref(node), dev)
    uuid = (ctypes.c_char * 16)()
    cuda.cuDeviceGetUuid(uuid, dev)
    lv = int.from_bytes(luid.raw, "little")
    luid_to_uuid[lv] = uuid.raw.hex()
    print("  cuda %d LUID=0x%016x uuid=%s" % (i, lv, uuid.raw.hex()))

want = os.environ.get("VS_VULKAN_LUID")
if not want:
    print("\nVS_VULKAN_LUID 未设置，只列举。")
    sys.exit(0)

target = int(want, 0)
want_uuid = luid_to_uuid.get(target)
print("\n目标 LUID=%r -> uuid=%s" % (hex(target), want_uuid))
if not want_uuid:
    print("错误：CUDA 里没有这个 LUID")
    sys.exit(2)
match = [d for d in devs if d["uuid"] == want_uuid]
if not match:
    print("错误：Vulkan 枚举里没有对应 UUID 的设备")
    sys.exit(3)

core.set_vulkan_device(match[0]["index"])
info = core.vulkan_device_info
print("set_vulkan_device(%d) -> %r" % (match[0]["index"], info))
ok = info["uuid"] == want_uuid
print("PASS" if ok else "FAIL")
sys.exit(0 if ok else 4)
