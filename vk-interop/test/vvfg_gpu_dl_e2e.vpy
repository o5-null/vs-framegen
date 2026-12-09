# 对照：同一 GPU 计算（resident=2）但输出前显式 GPUDownload，走 vf 的 CPU 边界。
# 与 vvfg_gpu_e2e.vpy 的唯一差别就是最后这一层下载/驻留，用于隔离 vsxexport 传输。
import os
import vapoursynth as vs

core = vs.core
up = getattr(core.std, "GPU" + "Upload")
gpu_in = up(video_in)
_kw = dict(multi=2, log=1, resident=2)
_proxy = os.environ.get("VVFG_PROXY_DIR")
if _proxy:
    _kw["proxy_dir"] = _proxy
out = core.vvfg.FrameGen(gpu_in, **_kw)
out = core.std.GPUDownload(out)
out.set_output()
