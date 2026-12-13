# -*- coding: utf-8 -*-
"""对照：mpv 当前在用的卡（mpv --gpu-info） vs Vulkan 默认选卡。只读。"""
import json
import os
import subprocess
import sys

MPV = r"E:\code\dlssg-vfi\vk-interop\dev\mpv-playkit-resident\mpv.exe"
out = subprocess.run([MPV, "--no-config", "--gpu-api=vulkan", "--gpu-info"], capture_output=True,
                     text=True, encoding="utf-8", errors="ignore")
print("--gpu-api=vulkan 段：")
text = (out.stdout or "") + (out.stderr or "")
# 只打印原生段
section = text
start = text.find("gpu-api=vulkan")
if start >= 0:
    section = text[start:]
end = section.find("gpu-api=d3d11")
if end > 0:
    section = section[:end]
print(section[:3000])
