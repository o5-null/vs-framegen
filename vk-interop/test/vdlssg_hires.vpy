# 高分辨率 / 高倍率验收：分辨率与 multi 由环境变量给，驻留模式同 82 脚本
#   VDLSSG_MULTI=2|3|4  VDLSSG_RESIDENT=2（interop 链尾不回读）
import os
import sys

import vapoursynth as vs

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import _vfg_load as vfg  # noqa: E402

core = vs.core
engine_dir = vfg.engine()
multi = int(os.environ.get("VDLSSG_MULTI", "2"))
resident = int(os.environ.get("VDLSSG_RESIDENT", "2"))

_up = getattr(core.std, "GPU" + "Upload", None) or getattr(core.std, "GPU" + "UpLoad")
gpu_in = _up(video_in)
_kw = dict(multi=multi, resident=resident, gpu=0, log=1)
if vfg.proxy_dir():
    _kw["proxy_dir"] = vfg.proxy_dir()
print("[hires] multi=%d resident=%d %dx%d" % (multi, resident, gpu_in.width, gpu_in.height))
out = core.vdlssg.FrameGen(gpu_in, **_kw)
out.set_output()
