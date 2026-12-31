### DLSS-G 补帧（直连 VapourSynth 插件，不经过 k7sfunc）
### 依赖：vs-plugins\vdlssg.dll + vs-plugins\dlss45\（引擎包，没有它就只能到 4×）
### 用法：vf set vapoursynth="~~/vs/VSFG_DLSSG.vpy"
### 特点：直接在相邻两帧之间插 Multi-1 张，输出帧率 = 源帧率 × Multi；另支持 DLSS 超分（Sr）
### 注意：k7sfunc 的对应模板叫 MEMC_DLSSG_NV.vpy；本脚本不做 k7 的参数面板/OSD 通道
### 参数：已接入插件支持的全部 vdlssg 选项

import os

import vapoursynth as vs

core = vs.core

############
# 用户选项 #
############

Multi = 3        # <1|2|3|4|5|6> 整数，帧率倍数；每对相邻源帧插 Multi-1 张；1 仅超分（需 Sr 非空）
Preset = "a"     # <a|c> DLSS-G 模型预设（a 默认模型 / c FG Lite），重建滤镜才换档
Provider = "sm86" # <sm86|mfg> DLSS-G 提供者：sm86 = 旧版 dlssg_for_sm86 代理（默认）；mfg = MFG-Unlocker 直连（Vulkan 默认 / VDLSSG_CHANNEL=d3d12 切回 D3D12，2-6×，需 Proxy 下有 nvngx_dlssg.dll）
Sr = ""          # 超分目标，"" 关闭 | "1080"/"h:1080"/"w:1920"/"1920x1080"/"2x"/"dlaa"；非空时自动转 RGBS
SrOrder = 1      # <0|1> 0 先超分后插帧 / 1 先插帧后超分；仅 Sr 非空且 Multi>1 时传入
SrPreset = "K"   # <K|M|L> DLSS SR 模型预设（默认 K，DLSS 4.5 默认）；超分/DLAA 时生效
SrSharp = 0.0    # 浮点 -1..1，DLSS SR 锐化强度，0 为运行时默认
Scene = 0.12     # 浮点，切镜阈值（两帧梯度方向直方图距离，与亮度无关），0 关闭
Dup = 0.005      # 浮点，重复帧阈值（32px 块内亮度最大差），低于它就复制前一帧；0 关闭
Cadence = 0.0    # 浮点 0..1，一拍二/拍三节奏阈值；>0 时改由组调度处理重复帧（Dup 失效），0 关闭
Force8 = False   # <True|False> 强制引擎按 8bit 处理
Gpu = None       # 整数，显卡序号，0 为排序一号；None 跟随插件默认
Pre_H = 0        # 整数，>0 时先把源预缩到这个高度再补帧
Proxy = ""       # 字符串，引擎包目录（sm86 的 version.dll 等）；留空按 vs-plugins\dlss45 找
Log = False      # <True|False> 每帧向 stderr 打一行 evaluate 耗时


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
    raise vs.Error("VSFG_DLSSG: 找不到 " + dll)


load_plugin("vdlssg")

clip = video_in
if Pre_H and clip.height > Pre_H:
    w = int(round(clip.width * Pre_H / clip.height / 2.0)) * 2
    clip = core.resize.Bilinear(clip, width=w, height=Pre_H)
if Sr and clip.format.id != vs.RGBS:
    # DLSS SR 只吃 RGBS；YUV 输入会被插件警告并跳过超分
    clip = core.resize.Bicubic(clip, format=vs.RGBS)

# GPU 帧链头：R82 支持时上传一次，FrameGen 按输入帧驻留自动走 GPU 路径；链尾由宿主边界决定回读。
if not Sr and clip.format.color_family == vs.YUV and hasattr(core.std, "GPUUpload"):
    clip = core.std.GPUUpload(clip)
    print("[VSFG_DLSSG] GPU frame chain enabled: engines=[vdlssg]", flush=True)


kw = {}
if Gpu is not None:
    kw["gpu"] = Gpu
if Proxy:
    kw["proxy_dir"] = Proxy
if Provider:
    kw["provider"] = Provider
if Sr:
    kw["sr"] = Sr
    if Multi > 1:
        kw["sr_order"] = SrOrder

out = core.vdlssg.FrameGen(
    clip,
    multi=Multi,
    scene_threshold=Scene,
    duplicate_threshold=Dup,
    cadence_threshold=Cadence,
    force8bit=1 if Force8 else 0,
    preset=Preset,
    sr_preset=SrPreset,
    sr_sharpness=SrSharp,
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