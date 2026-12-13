# -*- coding: utf-8 -*-
"""验证：MPV_VULKAN_DEVICE=UUID（宿主 VO 的卡）能让 GPUUpload 落在同一张卡。不建引擎。"""
import os
import sys

sys.path.insert(0, r"E:\code\dlssg-vfi\k7sfunc\src")

import vapoursynth as vs
vs.log_message = lambda *a, **k: None

import k7sfunc.mod_vpy as mv

core = vs.core
devices = core.vulkan_devices
# 取一张真实卡作为「宿主 VO」：这里用 10G 卡（uuid 15c5…）
host_uuid = [d["uuid"] for d in devices if d["uuid"].startswith("15c5")][0]
os.environ["MPV_VULKAN_DEVICE"] = host_uuid

src = core.std.BlankClip(width=320, height=240, format=vs.YUV420P8, length=2, fpsnum=24, fpsden=1)
chain = mv.VPY_GPU_CHAIN(2)
head = chain.head(src, "vdlssg", "")
frame = head.get_frame(0)
info = core.vulkan_device_info
print("host uuid      =", host_uuid)
print("vulkan picked  =", info["uuid"], info["name"])
print("gpu_resident   =", getattr(frame, "gpu_resident", None))
print("PASS" if info["uuid"] == host_uuid else "FAIL")
