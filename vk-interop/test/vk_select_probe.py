import vapoursynth as vs
import os
name = os.environ.get("VLU", "vdlssg")
with open(os.environ.get("TMPOUT", r"E:\code\dlssg-vfi\vk-interop\results\vlu.log"), "w") as f:
    def w(s):
        f.write(s + "\n"); f.flush()
        try: print(s, flush=True)
        except Exception: pass
    c = vs.core
    devs = c.vulkan_devices
    for d in devs:
        w("idx=%d name=%r type=%s mem=%.1fMiB usable=%s uuid=%s reason=%s" % (
            d["index"], d["name"], d["type"], d["device_memory"] / 2**20, d["usable"], d["uuid"], d.get("reason", "")))
    idx_env = os.environ.get("VKIDX")
    idx = int(idx_env) if idx_env is not None else -1
    c.set_vulkan_device(idx)
    w("picked idx=%d info=%r" % (idx, c.vulkan_device_info))
    w("core api=%s" % ".".join(map(str, c.version_number if hasattr(c, "version_number") else ())))
