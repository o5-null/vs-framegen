### DLSS-G 补帧（DLSS 4.5 · sm86 解锁引擎）—— N 卡专用
### 依赖：vs-plugins\vdlssg.dll + vs-plugins\dlss45\（引擎包，没有它就只能到 4×）
### 用法：vf set vapoursynth="~~/vs/MEMC_DLSSG_NV.vpy"
### 特点：直接在相邻两帧之间插 Multi-1 张，输出帧率 = 源帧率 × Multi
### 注意：真实 6× 没有真值可比，只有观感；4K 上 6× 显存放不下，跑不动

import vapoursynth as vs
import k7sfunc as k7f

core = vs.core          # mpv 的 VS 上下文不注入 core

############
# 用户选项 #
############

Multi = 3
Resident = 2     # <0|1|2> GPU 驻留：0 不驻留 / 1 链头 GPUUpload + 链尾 GPUDownload / 2 链头上传、链尾不回读（interop 宿主）
Scene = 0.12
Dup = 0.005
Sr = ""
Sr_Order = 0
Gpu = None
Pre_H = 0
Preset = "a"
Log = False
Stats = False
Debug = False
DebugColors = None
## <1|2|3|4|5|6> 整数，帧率倍数；每对相邻源帧插 Multi-1 张
##   1 = 只超分不插帧，必须同时给 Sr（超分目标）
## 浮点，切镜阈值（两帧梯度方向直方图距离，与亮度无关），0 关闭
##   闪光/曝光跳变不会误判；快节奏素材可调到 0.15~0.2
## 浮点，节奏阈值（一拍二/三，32px 块内亮度最大差）；驻留时传给 GPU_CADENCE，非驻留时传给插件内建检测；0 关闭
## 字符串，超分目标：2x / 1.5x / 1080p / 4k / 1920x1080；空 = 不超分
##   只放大不缩小，目标必须大于源；具体像素由模块按源尺寸折算
## 整数，超分位置：0 = 先超分再插帧（零拷贝）；1 = 先插帧再超分
##   Multi=1 时没有插帧，这一项不起作用，也不要给
## 整数，使用的显卡序号，0 为排序一号；None 跟随 sm86 代理在安装时选中的那张卡（多显卡机器推荐）
## 整数，>0 时先把源预缩到这个高度再补帧（4K 6× 显存吃紧时可填 1080）
## <a|c> DLSS-G 模型预设（插件进程内固定，只能重建滤镜才换档）
##   a = 默认模型（历史行为，与旧版本逐位一致）
##   c = FG Lite：每生成帧 GPU 时间约少 13%，静态画面与 a 逐像素相同，HUD/遮挡边缘略软
##   代价：插件会在装载代理前改写引擎包里的 <proxy_dir>\dlssg_sm86.ini，跑过 c 之后包里就停在 C
## <True|False> 每帧向 stderr 打一行 evaluate 耗时
## <True|False> 往 <本脚本>.k7f-stats.json 写耗时统计（OSD 常驻行读它，约 0.5s 一次）
## <True|False> 在帧右上角叠加调试文字：SRC/GEN/HOLD/DUP + CUT 累计/RUN1/2/3（背景色可配，调试专用，1080p GPU 约 +4 ms/帧）
## <dict|None> 调试叠加背景色：键 default/cut/run1/run2/run3，值 (R,G,B) 0..255；None 用内置颜色

#### OSD 参数通道 ####
# 前端脚本用 vf set 的 user-data 子参数传值，例如
#   vf set @VDLSSG:vapoursynth="~~/vs/MEMC_DLSSG_NV.vpy":user-data="multi=4;scene=0.12;duplicate=0.005"
# 优先级：字面量 < 环境变量（VDLSSG_*）< user_data；解析/插件定位/上行报告都在 k7f.FRAMEGEN_VPY 里

# 开头显式检查环境：R82 / API 4.3 才有 std.GPUUpload / std.GPUDownload（GPU 帧/互操作链的前提）；
# 只检查本进程 VS 核心能力，不越界检查宿主（interop mpv / vsxexport 由宿主负责）
_Gpu_Env = k7f.VPY_GPU_ENV()
# 驻留链头：经 k7f 而不是裸 std.GPUUpload，才能在上传前把 Vulkan 选到代理那张卡
# （双卡机器上默认「最强大设备」和代理卡常不是同一张，插件会报 different GPUs）
_Gpu_Chain = k7f.VPY_GPU_CHAIN(Resident, env=_Gpu_Env)
Resident = _Gpu_Chain.resident
# 色彩标识：在链最前面（CPU 帧、属性可写）把 primaries/transfer/matrix/range
# 钉到每一帧上，GPU 链与 vsxexport 导出会一路带到 VO；否则 VO 按 SDR 猜，
# 插帧开了画面却发灰/像没插。
# 色彩取值在构图期只取一次（源帧还在 CPU 上、属性可写），后面的 color_carrier 与
# FRAMEGEN_VPY 共用同一份：否则 RGB 转换那一步连取两回首帧，属性与 init 假帧撞车
_SrcColor = k7f.VPY_CLIP_COLOR(video_in) if hasattr(k7f, 'VPY_CLIP_COLOR') else None
video_in = k7f.color_carrier(video_in, values = _SrcColor) if _SrcColor else k7f.color_carrier(video_in)

clip = _Gpu_Chain.head(video_in, "vdlssg")
# 切镜检测：显式在这里跑，插件只读 _SceneChangeNext；失败会自动退回插件内建检测
clip = k7f.GPU_SCENE(clip, scene_threshold=Scene, script_file=__file__) if Resident else clip
# 节奏检测：一拍二 / 一拍三，插件据此跨组插值（帧数不变）
clip = k7f.GPU_CADENCE(clip, cadence_threshold=Dup, script_file=__file__) if Resident else clip

out = k7f.FRAMEGEN_VPY(
	clip, __file__, engine="vdlssg", fps_in=container_fps,
	user_data=globals().get("user_data"),
	multi=Multi, resident=Resident, scene=Scene, duplicate=0, cadence=Dup,
	preset=Preset, pre_h=Pre_H, gpu=Gpu, log=Log,
	sr=Sr, sr_order=Sr_Order, stats=Stats,
	stack=bool(Resident),
	color=_SrcColor,
)
out = _Gpu_Chain.tail(out)
# 调试叠加：右上角显示 SRC/GEN/HOLD/DUP + CUT/RUN；GPU 帧直接画，不打断驻留
out = k7f.VPY_DEBUG_OVERLAY(out, colors=DebugColors, gpu=bool(Resident == 2)) if Debug else out

out.set_output()
