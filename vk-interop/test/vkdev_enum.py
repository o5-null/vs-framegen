import sys, os
import vapoursynth as vs

core = vs.core
devs = core.vulkan_devices
for d in devs:
    print("idx=%d name=%r type=%s mem=%.1fMiB usable=%s uuid=%s reason=%s"
          % (d["index"], d["name"], d["type"], d["device_memory"] / 2**20,
             d["usable"], d["uuid"], d.get("reason", "")))

try:
    core.set_vulkan_device(-1)
    info = core.vulkan_device_info
    print("DEFAULT picked:", info)
except Exception as e:
    print("set -1 failed:", e)
