#!/usr/bin/env bash
# 96-fg-matrix.sh —— 优先级③：FrameGen 真实负载 × gpu-in 矩阵验收（单格）
# 用法: bash 96-fg-matrix.sh <clip> <engine> <cpu|gpu> [frames]
#   clip    matrix/ 下的文件名（可省略扩展名），如 h264_720p / av1_1080p
#   engine  dlssg（vs-dlssg/mpv/MEMC_DLSSG_NV.vpy）| vfg（MEMC_VFG_NV.vpy）
#   path    cpu（CPU 参考，无 gpu-in）| gpu（输入侧零拷贝）
# 每条命令只跑一格、上限 110 s（本机会 MCE 硬复位，别堆长命令）
set -u
source "$(dirname "$0")/env.sh"
set +e     # env.sh 开了 -e：mpv 退出段 segfault 会直接把脚本带走，结果行就打不出来
cd "$ROOT"
# prefix/bin 必须在 PATH 最前：mpv.exe 依赖它的 libva/ffmpeg dll
export PATH="$ROOT/prefix/bin:/c/msys64/clang64/bin:/usr/bin:/bin"
export VAPOURSYNTH_EXTRA_PLUGIN_PATH="$ROOT/vs-plugin"
# mpv 里的 VSScript 是 MSYS2 python3.14，k7sfunc 不在 site-packages，得给 PYTHONPATH
export PYTHONPATH="E:/code/dlssg-vfi/k7sfunc/src"
# 两个引擎统一 2×：4K 上 DLSSG 默认 3× 会爆显存，矩阵要同口径
export VDLSSG_MULTI=2 VVFG_MULTI=2
# log=1 让 k7sfunc 往 stderr 打 [vpy-debug]（含输出帧率与逐帧延迟）
export VDLSSG_LOG=1 VVFG_LOG=1

clip="$1"; engine="$2"; path="$3"; frames="${4:-60}"
case "$engine" in
    dlssg) vpy="E:/code/dlssg-vfi/vs-dlssg/mpv/MEMC_DLSSG_NV.vpy" ;;
    vfg)   vpy="E:/code/dlssg-vfi/vs-dlssg/mpv/MEMC_VFG_NV.vpy" ;;
    *) echo "unknown engine $engine"; exit 2 ;;
esac
file=$(ls "matrix/$clip.mkv" "matrix/$clip.webm" 2>/dev/null | head -1)
[ -n "$file" ] || { echo "SKIP missing clip $clip"; exit 3; }

out="$ROOT/results/matrix-fg"; mkdir -p "$out"
tag="$engine-$path-$clip"
gf=""; [ "$path" = gpu ] && gf=":gpu-in"
# UNTIMED=1：去掉播放时钟限制，测的是 FrameGen 链路真实吞吐（否则墙钟=播放时钟）
un=""
if [ "${UNTIMED:-0}" = 1 ]; then un="--untimed"; tag="$tag-untimed"; fi
t0=$(date +%s)
timeout 110 ./mpv-src/build-interop/mpv.exe "$file" --no-config --focus-on=never --no-audio \
    --vo=gpu-next --gpu-api=vulkan --hwdec=vulkan --frames="$frames" $un \
    --msg-level=all=info,vapoursynth=v,vf=v \
    --vf="vapoursynth=file=$vpy$gf" \
    --no-terminal --log-file="$out/$tag.log" > "$out/$tag.err" 2>&1
rc=$?
wall=$(( $(date +%s) - t0 ))
echo "$rc" > "$out/$tag.rc"

imp=$(grep -aoE 'gpu-in: [0-9]+ frames imported, [0-9]+ failed, [0-9.]+ ms/frame' "$out/$tag.log" | tail -1)
fb=$(grep -acE 'using CPU upload|GPU copy-out unavailable|output downloaded to CPU|could not import|decoder frame not ready|Disabling filter' "$out/$tag.log")
hw=$(grep -aoE 'Using hardware decoding \([a-z0-9_]+\)' "$out/$tag.log" | tail -1)
dev=$(grep -ac 'DEVICE_LOST\|device lost' "$out/$tag.log")
infs=$(grep -aoE '\([a-z0-9]+ [0-9]+x[0-9]+ [0-9.]+ fps\)' "$out/$tag.log" | tail -1)
cfg=$(grep -a 'config ' "$out/$tag.err" | tail -1)
# mpv 自己的时间轴（不含退出段 segfault 的收尾时间），以及构图时 FrameGen 节点的初始化耗时
eof=$(grep -a 'Exiting\.\.\.' "$out/$tag.log" | tail -1 | sed -E 's/^\[ *([0-9.]+)\].*/\1/')
init=$(grep -aoE 'framegen=[0-9.]+' "$out/$tag.err" | head -1)
echo "RESULT $tag rc=$rc wall=${wall}s eof=${eof}s ${init} fb=$fb dev=$dev | ${imp:-no-import-stats} | ${hw:-no-hwdec} | ${infs:-no-info} | ${cfg:0:120}"
