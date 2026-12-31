### LSFG 4.0 补帧·加速配置（直连 VapourSynth 插件，不经过 k7sfunc）—— 引擎包由用户自备
### 依赖：vs-plugins\vlsfg.dll + vs-plugins\lsfg\（Lossless Scaling 引擎包，lsfg-vk.dll 等）
### 用法：vf set vapoursynth="~~/vs/VSFG_LSFG_4.0.vpy"
### 加速：模型 4.0（官方 lsfg-vk 管线）+ 半精度着色器（LsfgFp16=1）；4.0 只有一套 quality 着色器，lsfg_perf 无效，保持 None
### 注意：k7sfunc 的对应模板叫 MEMC_LSFG.vpy；本脚本不做 k7 的参数面板/OSD 通道
### 参数：已接入插件支持的全部 vlsfg 选项（Lsfg* 为 None 时不下发，用引擎默认值）

import os

import vapoursynth as vs

core = vs.core

############
# 用户选项 #
############

Multi = 2                # 整数 2..8，帧率倍数；每对相邻源帧插 Multi-1 张
LsfgPerf = None          # 4.0 只有一套 quality 着色器，lsfg_perf 无效，保持 None
LsfgFp16 = None          # None 不传 | 0 fp32（默认）| 1 半精度着色器（需 Vulkan 1.2 shaderFloat16）
LsfgFlow = None          # None 不传 | 浮点 0.25..1.0，光流缩放（flow_scale，默认 1.0）
LsfgColorSpace = None    # None 不传 | "srgb"（默认）| "hdr10" | "scrgb" | "dcip3"
LsfgTransfer = None      # None 不传 | "srgb"（默认）| "linear" | "pq" | "hlg" | "scrgbnl" | "dcip3"
LsfgModel = "4.0"        # None 不传 | "3.1"（默认）| "4.0"（读 Lossless.dll 的 DXBC 着色器）
LsfgDll = None           # None 不传 | lsfg-vk.dll 路径（默认 <Proxy>\lsfg-vk.dll 或环境变量 VFG_LSFG_DLL）
LsfgLosslessDll = None   # None 不传 | Lossless.dll 路径
LsfgVkd3d = None         # None 不传 | vkd3d 相关路径
LsfgCacheDir = None      # None 不传 | 着色器缓存目录
Scene = 0.12             # 浮点，切镜阈值（两帧梯度方向直方图距离，与亮度无关），0 关闭
Dup = 0.005              # 浮点，重复帧阈值（32px 块内亮度最大差），低于它就复制前一帧；0 关闭
Cadence = 0.0            # 浮点 0..1，一拍二/拍三节奏阈值；>0 时改由组调度处理重复帧（Dup 失效），0 关闭
Force8 = False           # <True|False> 强制引擎按 8bit 处理
Gpu = None               # 整数，显卡序号，0 为排序一号；None 跟随引擎包默认
Pre_H = 0                # 整数，>0 时先把源预缩到这个高度再补帧
Proxy = ""               # 字符串，Lossless Scaling 安装目录（或 lsfg 包目录）；留空按 vs-plugins\lsfg 找
Log = False              # <True|False> 每帧向 stderr 打一行 evaluate 耗时


def load_plugin(name):
    """按 vs-plugins 布局显式 LoadPlugin；找不到就报错。"""
    here = os.path.dirname(os.path.abspath(os.fspath(__file__)))
    dll = name + ".dll"
    for cand in (
        os.path.join(here, os.pardir, os.pardir, "vs-plugins", dll),
        os.path.join(here, os.pardir, "vs-plugins", dll),
        os.path.join(here, dll),
    ):
        if os.path.isfile(cand):
            core.std.LoadPlugin(os.path.abspath(cand))
            return
    raise vs.Error("VSFG_LSFG: 找不到 " + dll)


load_plugin("vlsfg")

clip = video_in
if Pre_H and clip.height > Pre_H:
    w = int(round(clip.width * Pre_H / clip.height / 2.0)) * 2
    clip = core.resize.Bilinear(clip, width=w, height=Pre_H)

# GPU 帧链头：R82 支持时上传一次，FrameGen 按输入帧驻留自动走 GPU 路径；链尾由宿主边界决定回读。
if clip.format.color_family == vs.YUV and hasattr(core.std, "GPUUpload"):
    clip = core.std.GPUUpload(clip)
    print("[VSFG_LSFG_4.0] GPU frame chain enabled: engines=[vlsfg]", flush=True)


kw = {}
if Gpu is not None:
    kw["gpu"] = Gpu
if Proxy:
    kw["proxy_dir"] = Proxy
if LsfgPerf is not None:
    kw["lsfg_perf"] = LsfgPerf
if LsfgFp16 is not None:
    kw["lsfg_fp16"] = LsfgFp16
if LsfgFlow is not None:
    kw["lsfg_flow"] = LsfgFlow
if LsfgColorSpace is not None:
    kw["lsfg_color_space"] = str(LsfgColorSpace)
if LsfgTransfer is not None:
    kw["lsfg_transfer"] = str(LsfgTransfer)
if LsfgModel is not None:
    kw["lsfg_model"] = str(LsfgModel)
if LsfgDll is not None:
    kw["lsfg_dll"] = str(LsfgDll)
if LsfgLosslessDll is not None:
    kw["lsfg_lossless_dll"] = str(LsfgLosslessDll)
if LsfgVkd3d is not None:
    kw["lsfg_vkd3d"] = str(LsfgVkd3d)
if LsfgCacheDir is not None:
    kw["lsfg_cache_dir"] = str(LsfgCacheDir)

out = core.vlsfg.FrameGen(
    clip,
    multi=Multi,
    scene_threshold=Scene,
    duplicate_threshold=Dup,
    cadence_threshold=Cadence,
    force8bit=1 if Force8 else 0,
    log=1 if Log else 0,
    **kw,
)
# 输出帧率必须显式声明：互操作版 vf_vapoursynth 的帧请求窗口依赖输出帧率推算 pts，
# 未声明时 out_expected_pts() 始终返回未知，滤镜不会向 VS 请求任何帧（表现为播放卡住）。
fps_in = globals().get("container_fps", 0)
if fps_in and fps_in > 0:
    out = core.std.AssumeFPS(
        out,
        fpsnum=int(round(fps_in * 1000)) * Multi,
        fpsden=1000,
    )
out.set_output()