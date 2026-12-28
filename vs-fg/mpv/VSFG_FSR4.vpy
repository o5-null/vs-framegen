### AMD FSR4 补帧（直连 VapourSynth 插件，不经过 k7sfunc）—— 固定 2×
### 依赖：vs-plugins\vfsr4.dll + vs-plugins\fsr4\（引擎包）
### 用法：vf set vapoursynth="~~/vs/VSFG_FSR4.vpy"
### 特点：固定 2×，走 D3D12 后备缓冲 + Vulkan（vkd3d）共享纹理
### 注意：k7sfunc 的对应模板叫 MEMC_FSR4.vpy；本脚本不做 k7 的参数面板/OSD 通道
### 参数：已接入插件支持的全部 vfsr4 选项

import os

import vapoursynth as vs

core = vs.core

############
# 用户选项 #
############

Multi = 2        # 固定 2：FSR4 每次只生成一对相邻帧的中间帧
Camera = 0       # 整数，>0 时按该速度（像素/帧）叠加"相机运动"到运动矢量，0 关闭
Scene = 0.12     # 浮点，切镜阈值（两帧梯度方向直方图距离，与亮度无关），0 关闭
Dup = 0.005      # 浮点，重复帧阈值（32px 块内亮度最大差），低于它就复制前一帧；0 关闭
Cadence = 0.0    # 浮点 0..1，一拍二/拍三节奏阈值；>0 时改由组调度处理重复帧（Dup 失效），0 关闭
Force8 = False   # <True|False> 强制引擎按 8bit 处理
Gpu = None       # 整数，DXGI 显卡序号，0 为排序一号；None 用 0
Pre_H = 0        # 整数，>0 时先把源预缩到这个高度再补帧
Proxy = ""       # 字符串，引擎包目录；留空按 vs-plugins\fsr4 找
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
    raise vs.Error("VSFG_FSR4: 找不到 " + dll)


load_plugin("vfsr4")

clip = video_in
if Pre_H and clip.height > Pre_H:
    w = int(round(clip.width * Pre_H / clip.height / 2.0)) * 2
    clip = core.resize.Bilinear(clip, width=w, height=Pre_H)

kw = {}
if Gpu is not None:
    kw["gpu"] = Gpu
if Proxy:
    kw["proxy_dir"] = Proxy

out = core.vfsr4.FrameGen(
    clip,
    multi=Multi,
    scene_threshold=Scene,
    duplicate_threshold=Dup,
    cadence_threshold=Cadence,
    force8bit=1 if Force8 else 0,
    camera=Camera,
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