# -*- coding: utf-8 -*-
"""验证 mod_vpy 的 LUID→UUID 选卡辅助 + 模板语法。只读，不改源文件。"""
import logging
import os
import sys

sys.path.insert(0, r"E:\code\dlssg-vfi\k7sfunc\src")
# 引擎加载路径：测试包自带可用插件与引擎，但这里只建到 GPUUpload，不建引擎
os.environ.setdefault("VDLSSG_PLUGIN_DIR", r"E:\code\dlssg-vfi\vk-interop\dev\mpv-playkit-resident\vs-plugins")

import vapoursynth as vs  # noqa: E402
vs.log_message = lambda *a, **k: None

import k7sfunc.mod_vpy as mv  # noqa: E402

print("== helpers ==")
print("Vulkan 枚举:")
for d in vs.core.vulkan_devices:
    print("  idx=%d uuid=%s name=%r" % (d["index"], d["uuid"], d["name"]))

# 用实测 LUID：0x1555a = cuda0 = uuid 15c5...（10G，代理卡）；0x18e04 = cuda1 = 51eb...（12G）
for luid in (0x1555a, 0x18e04):
    print("cuda_luid_to_uuid(%#x) ->" % luid, mv._cuda_luid_to_uuid(luid))

proxy = r"E:\code\dlssg-vfi\vs-fg\bin\dlss45"
print("proxy_selected_luid(%r) -> %r" % (proxy, mv._proxy_selected_luid(proxy)))
print("proxy_selected_luid(<none>) ->", mv._proxy_selected_luid(""))

print("== templates compile ==")
for path in [
    r"E:\code\dlssg-vfi\k7sfunc\mpv\portable_config\vs\MEMC_DLSSG_NV.vpy",
    r"E:\code\dlssg-vfi\vk-interop\dev\mpv-playkit-resident\portable_config\vs\MEMC_DLSSG_NV.vpy",
    r"E:\code\dlssg-vfi\k7sfunc\mpv\portable_config\vs\MIX_AJI.vpy",
    r"E:\code\dlssg-vfi\k7sfunc\ustatic\gpu_resident_check.py" if False else "",
]:
    if not path:
        continue
    src = open(path, encoding="utf-8").read()
    compile(src, path, "exec")
    print("  OK", os.path.basename(path))
