# vdlssg 驻留路径的 mpv 端到端脚本：
# video_in -> std.GPUUpLoad -> vdlssg.FrameGen(resident=2) -> set_output
# 插件显式加载（走 autoload 会在 NGX 初始化崩溃，见 test/_vfg_load.py 的说明）。
import os
import sys

import vapoursynth as vs

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import _vfg_load as vfg  # noqa: E402

core = vs.core
engine_dir = vfg.engine()
print("[e2e] plugin dir:", engine_dir, "proxy:", vfg.proxy_dir())

_up = getattr(core.std, "GPU" + "Upload", None) or getattr(core.std, "GPU" + "UpLoad")
print("[e2e] std.GPUUpLoad:", hasattr(core.std, "GPUUpLoad"),
      "vdlssg.FrameGen:", hasattr(core.vdlssg, "FrameGen"),
      "vsxexport.Export:", hasattr(core.vsxexport, "Export"))

_kw = dict(multi=2, resident=2, gpu=0, log=1)
if vfg.proxy_dir():
    _kw["proxy_dir"] = vfg.proxy_dir()
gpu_in = _up(video_in)
out = core.vdlssg.FrameGen(gpu_in, **_kw)
out.set_output()
