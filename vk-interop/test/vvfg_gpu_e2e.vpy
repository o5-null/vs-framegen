# vvfg 全驻留链路：video_in -> std.GPUUpLoad -> vvfg.FrameGen(resident=2) -> set_output
# 依赖 VAPOURSYNTH_EXTRA_PLUGIN_PATH 指向同时含 vsxexport.dll 与 vvfg.dll(+cubin) 的目录。
import os
import vapoursynth as vs

core = vs.core

def _has(ns, fn):
    try:
        return hasattr(getattr(core, ns), fn)
    except Exception:
        return False

print("[e2e] core:", core.version_number() if callable(getattr(core, "version_number", None))
      else getattr(core, "version_number", "?"))
print("[e2e] std.GPUUpLoad:", _has("std", "GPUUpLoad"),
      "vvfg.FrameGen:", _has("vvfg", "FrameGen"),
      "vsxexport.Export:", _has("vsxexport", "Export"))

up = getattr(core.std, "GPU" + "Upload")
gpu_in = up(video_in)
# GPU 版的 VFG 引擎运行时（NVCVImage/NVVideoEffects/nvVFXVideoFrameGeneration.dll）不在
# 插件目录的同级 vfg/ 里，用 proxy_dir 直接指向它，避免复制 200 MB 的模型 DLL。
_kw = dict(multi=2, log=1, resident=2)
_proxy = os.environ.get("VVFG_PROXY_DIR")
if _proxy:
    _kw["proxy_dir"] = _proxy
out = core.vvfg.FrameGen(gpu_in, **_kw)
out.set_output()
