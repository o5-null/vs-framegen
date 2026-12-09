"""显式加载 vs-framegen 插件（测试脚本共用）。

为什么不能靠 autoload：把 vdlssg.dll 放进 ``VAPOURSYNTH_EXTRA_PLUGIN_PATH`` 时，
NGX 的 sm86 代理会把 hook 打到错误的模块上，进程在 ``NVSDK_NGX_D3D12_Init`` 里
直接 AV（dev/mpv 与 interop 两个宿主都复现，12-03 旧 DLL 同样中招）。
``core.std.LoadPlugin`` 显式加载则稳定；产品侧 k7sfunc 也是显式加载。

用法::

    import _vfg_load as vfg
    vfg.load("vdlssg")           # 或 vfg.engine() 一次拿到引擎目录
    out = core.vdlssg.FrameGen(clip, proxy_dir=vfg.proxy_dir())
"""
import os
import sys

import vapoursynth as vs

core = vs.core

_IDENTITY = {"name": "", "dir": ""}


def _plugin_dirs():
    """候选目录：环境变量 > 仓库 dev/mpv/vs-plugins > 脚本旁 plugins/。"""
    env = os.environ.get("VDLSSG_PLUGIN_DIR")
    if env:
        yield env
    here = os.path.dirname(os.path.abspath(__file__))
    root = os.path.abspath(os.path.join(here, os.pardir, os.pardir, os.pardir))
    yield os.path.join(root, "dev", "mpv", "vs-plugins")
    yield os.path.join(here, os.pardir, "vs-plugins")
    yield os.path.join(here, "plugins")


def _guard_autoload(name):
    """脚本仍设着 EXTRA_PLUGIN_PATH 时，autoload 会先一步把插件装进核心，之后必崩。"""
    paths = os.environ.get("VAPOURSYNTH_EXTRA_PLUGIN_PATH", "")
    if not paths:
        return
    for d in paths.split(";"):
        d = d.strip()
        if d and os.path.exists(os.path.join(d, name + ".dll")):
            raise vs.Error(
                f"{name}.dll 在 VAPOURSYNTH_EXTRA_PLUGIN_PATH 里会被 autoload，"
                f"DLSS-G 随后在 NGX 初始化崩溃；请 unset VAPOURSYNTH_EXTRA_PLUGIN_PATH "
                f"并改用 VDLSSG_PLUGIN_DIR 或显式 LoadPlugin"
            )


def load(name):
    """加载 ``<name>.dll`` 并记住它的目录；已加载则直接返回。"""
    ns = name.replace("-", "_")
    # 先查 autoload：核心在脚本运行前就已经把插件装进来了，hasattr 会是 True，
    # 但那个实例正是会崩的那个，所以必须在这里就拦住。
    _guard_autoload(name)
    if hasattr(core, ns):
        return _IDENTITY["dir"]
    for d in _plugin_dirs():
        path = os.path.join(d, name + ".dll")
        if os.path.exists(path):
            core.std.LoadPlugin(path)
            _IDENTITY["name"] = name
            _IDENTITY["dir"] = os.path.abspath(d)
            return _IDENTITY["dir"]
    raise vs.Error(f"{name}.dll 未找到；设置 VDLSSG_PLUGIN_DIR 指向插件目录")


def engine(name="vdlssg", extra=("vsxexport",)):
    """加载引擎插件（可选一起装 vsxexport，interop 的 GPU 出口要用）。"""
    d = load(name)
    for other in extra:
        try:
            load(other)
        except vs.Error:
            pass
    return d


def proxy_dir():
    """引擎包目录：插件目录下的 dlss45（DLSS-G）/ 由插件自己找。"""
    d = _IDENTITY["dir"]
    if not d:
        return ""
    for sub in ("dlss45",):
        cand = os.path.join(d, sub)
        if os.path.isdir(cand):
            return cand
    return ""


if __name__ == "__main__":
    print("engine dir :", engine())
    print("proxy dir  :", proxy_dir())
    print("loaded     :", [k for k in ("vdlssg", "vvfg", "vxessfg", "vsxexport")
                          if hasattr(core, k)])
    sys.exit(0)
