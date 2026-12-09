# vvfg CPU 参考链路：video_in -> FrameGen(resident=1) -> set_output（不与 GPU 驻留混用）
import os
import vapoursynth as vs

core = vs.core
_kw = dict(multi=2, log=1, resident=1)
_proxy = os.environ.get("VVFG_PROXY_DIR")
if _proxy:
    _kw["proxy_dir"] = _proxy
out = core.vvfg.FrameGen(video_in, **_kw)
out.set_output()
