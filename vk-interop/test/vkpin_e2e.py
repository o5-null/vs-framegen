# -*- coding: utf-8 -*-
"""端到端：按代理日志选卡后，GPUUpload 出来的帧与代理卡同卡（不建引擎）。

    vk-interop\dev\mpv-playkit-resident\python.exe vk-interop\test\vkpin_e2e.py
"""
import os
import sys

sys.path.insert(0, r"E:\code\dlssg-vfi\k7sfunc\src")

import vapoursynth as vs
vs.log_message = lambda *a, **k: None

import k7sfunc.mod_vpy as mv

core = vs.core
src = core.std.BlankClip(width=320, height=240, format=vs.YUV420P8, length=2, fpsnum=24, fpsden=1)
chain = mv.VPY_GPU_CHAIN(2)
print("chain.resident =", chain.resident)
# 源树里引擎包在 vs-fg\bin\<engine>，显式传 proxy_dir（与 MEMC 脚本给插件 proxy_dir 的情形一致）
proxy_dir = r"E:\code\dlssg-vfi\vs-fg\bin\dlss45"
print("proxy_dir =", mv._framegen_proxy_dir("vdlssg", proxy_dir))
head = chain.head(src, "vdlssg", proxy_dir)
frame = head.get_frame(0)
print("gpu_resident =", getattr(frame, "gpu_resident", None))
info = core.vulkan_device_info
print("vulkan picked uuid =", info["uuid"], "name =", info["name"])
luid = mv._proxy_selected_luid(proxy_dir)
want = mv._cuda_luid_to_uuid(luid) if luid is not None else None
print("proxy luid =", hex(luid) if luid is not None else None, "-> uuid", want)
print("PASS" if want == info["uuid"] else "FAIL (落地卡与代理卡不同)")
