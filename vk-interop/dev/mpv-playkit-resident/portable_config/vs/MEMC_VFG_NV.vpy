### NVIDIA Video Frame Generation 补帧（NVVFG 模型）—— N 卡专用
### 依赖：vs-plugins\vvfg.dll + vs-plugins\bin\vfg\（引擎包：nvVFXVideoFrameGeneration.dll 等）
### 用法：vf set vapoursynth="~~/vs/MEMC_VFG_NV.vpy"
### 特点：2×~8× 可调；单个 CUDA context 连续出帧（模型权重只加载一份）
### 特点：模型档位 low/medium/high 可调，默认 medium（与 high 只差 0.4 dB PSNR-Y，快一倍多）
### 注意：medium 档 1080p 每张内插约 3 ms、整套模型约 0.7 GB 显存；high 档约 30 ms / 1.4 GB
### 注意：4K 8× 显存已可容纳（high 8× 约 1.6 GB 占用），但吞吐受 GPU 限制；倍数越高真实输出越低
### 注意：NGX 路径的 DLSS-G/XeSS-FG 与本引擎不要加载进同一个进程

import vapoursynth as vs
import k7sfunc as k7f

core = vs.core          # mpv 的 VS 上下文不注入 core

############
# 用户选项 #
############

Multi = 2
Resident = 2     # <0|1|2> GPU 驻留：0 不驻留 / 1 链头 GPUUpload + 链尾 GPUDownload / 2 链头上传、链尾不回读（interop 宿主）
Mode = 1
Scene = 0.12
Dup = 0.005
Gpu = None
Pre_H = 0
Log = False
Stats = False
Debug = False
DebugColors = None
## 整数 2..8：输出倍数。插件用单个 CUDA context 连续出帧（模型只加载一份），
##   vfg 模型本身能连续内插，不需要"只填中点"；越界会被钳回 2..8
## 整数 0..2：模型档位，0 低 / 1 中（默认）/ 2 高。medium 已接近 high 的画质，
##   却快一倍多；high 留给静态画面/画质优先的场景。越界会被钳回 0..2
## 浮点，切镜阈值（两帧梯度方向直方图距离，与亮度无关），0 关闭
##   闪光/曝光跳变不会误判；快节奏素材可调到 0.15~0.2
## 浮点，节奏阈值（一拍二/三，32px 块内亮度最大差）；驻留时传给 GPU_CADENCE，非驻留时传给插件内建检测；0 关闭
## 整数，DXGI 显卡序号，0 为排序一号；None 用 0（本引擎不经过 sm86 代理，没有"跟随代理"这回事）
## 整数，>0 时先把源预缩到这个高度再补帧
## <True|False> 每帧向 stderr 打一行 evaluate 耗时
## <True|False> 往 <本脚本>.k7f-stats.json 写耗时统计（OSD 常驻行读它，约 0.5s 一次）
## <True|False> 在帧右上角叠加调试文字：SRC/GEN/HOLD/DUP + CUT 累计/RUN1/2/3（背景色可配，调试专用，1080p GPU 约 +4 ms/帧）
## <dict|None> 调试叠加背景色：键 default/cut/run1/run2/run3，值 (R,G,B) 0..255；None 用内置颜色

#### OSD 参数通道 ####
# 前端脚本用 vf set 的 user-data 子参数传值，例如
#   vf set @VVFG:vapoursynth="~~/vs/MEMC_VFG_NV.vpy":user-data="scene=0.12;duplicate=0.005;gpu=0"
# 优先级：字面量 < 环境变量（VVFG_*）< user_data；解析/插件定位/上行报告都在 k7f.FRAMEGEN_VPY 里

# 色彩标识：在链最前面（CPU 帧、属性可写）把 primaries/transfer/matrix/range
# 钉到每一帧上，GPU 链与 vsxexport 导出会一路带到 VO；否则 VO 按 SDR 猜，
# 插帧开了画面却发灰/像没插。
video_in = k7f.color_carrier(video_in)

# 开头显式检查环境：R82 / API 4.3 才有 std.GPUUpload / std.GPUDownload（GPU 帧/互操作链的前提）；
# 只检查本进程 VS 核心能力，不越界检查宿主（interop mpv / vsxexport 由宿主负责）
_Gpu_Env = k7f.VPY_GPU_ENV()
_Gpu_Chain = k7f.VPY_GPU_CHAIN(Resident, env=_Gpu_Env)
Resident = _Gpu_Chain.resident
clip = _Gpu_Chain.head(video_in, "vvfg")
# 切镜检测：显式在这里跑，插件只读 _SceneChangeNext；失败会自动退回插件内建检测
clip = k7f.GPU_SCENE(clip, scene_threshold=Scene, script_file=__file__) if Resident else clip
# 节奏检测：一拍二 / 一拍三，插件据此跨组插值（帧数不变）
clip = k7f.GPU_CADENCE(clip, cadence_threshold=Dup, script_file=__file__) if Resident else clip

out = k7f.FRAMEGEN_VPY(
	clip, __file__, engine="vvfg", fps_in=container_fps,
	user_data=globals().get("user_data"),
	multi=Multi, resident=Resident, mode=Mode, scene=Scene,
	duplicate=0, cadence=Dup, pre_h=Pre_H, gpu=Gpu, log=Log,
	stats=Stats, stack=bool(Resident),
)
out = _Gpu_Chain.tail(out)
# 调试叠加：右上角显示 SRC/GEN/HOLD/DUP + CUT/RUN；GPU 帧直接画，不打断驻留
out = k7f.VPY_DEBUG_OVERLAY(out, colors=DebugColors, gpu=bool(Resident == 2)) if Debug else out

out.set_output()
