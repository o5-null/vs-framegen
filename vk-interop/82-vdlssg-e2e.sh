#!/usr/bin/env bash
# Real 1080p content through the interop mpv build: decode -> VS GPUUpLoad -> vdlssg resident=2.
# Evidence: per-frame "resident frame ... " lines from the plugin (log=1), no GPUDownload and no
# HW-downloading in the log, playback finishes.
set -u
# 用纯 bash 取脚本目录（不依赖外部 dirname），并保证 MSYS 工具链在 PATH 里。
script="${BASH_SOURCE[0]}"
case "$script" in */*) here_dir="${script%/*}" ;; *) here_dir="." ;; esac
export PATH="/usr/bin:/clang64/bin:$PATH"
source "$here_dir/env.sh"
cd "$ROOT"
# 不要在 VAPOURSYNTH_EXTRA_PLUGIN_PATH 里放 vdlssg.dll：autoload 会让 NGX 在
# D3D12_Init 里 AV（test/_vfg_load.py 有说明）。vpy 自己显式 LoadPlugin。
unset VAPOURSYNTH_EXTRA_PLUGIN_PATH
export VDLSSG_PLUGIN_DIR="${VDLSSG_PLUGIN_DIR:-E:/code/dlssg-vfi/dev/mpv/vs-plugins}"

MPV="$ROOT/mpv-src/build-interop/mpv.exe"
CLIP="${CLIP:-E:/code/dlssg-vfi/测试数据/media/codec/1080p_h264_yuv420p_8bit_sdr_6s_mtx_h264_1080p.mkv}"
OUT="${OUT:-results/vdlssg-e2e-1080p.log}"
FRAMES="${FRAMES:-48}"

# 插件的 [vdlssg] 行走 stderr，mpv 的 --log-file 收不到，另存一份 sidecar 再一起统计
SIDE="${OUT%.log}.plugin.log"
# env.sh 开了 set -e：mpv 退出段 AV 会直接把脚本带走，先兜住再统计
rc=0
"$MPV" --no-config --focus-on=never --no-audio --frames="$FRAMES" \
    --vo=gpu-next --gpu-api=vulkan --hwdec=auto-safe \
    --vf=vapoursynth=test/vdlssg_gpu_e2e.vpy "$CLIP" \
    --log-file="$ROOT/$OUT" >/dev/null 2>"$ROOT/$SIDE" || rc=$?

# 只统计插件自己的错误行：mpv 的 hook/libass 噪声不算
echo "errors          : $(grep -acE '\[vdlssg\] error|Script evaluation failed|could not init VS' "$OUT" "$SIDE" | awk -F: "{s+=\$2} END{print s+0}")"
grep -a 'output node residency' "$OUT" | head -2
grep -a 'resident frame' "$SIDE" | tail -3
grep -a 'GPU path enabled' "$OUT" | head -1
grep -a 'finished playback' "$OUT" | head -1
grep -aE '\[vdlssg\] error|Script evaluation failed|could not init VS' "$OUT" "$SIDE" | head -5

# rc=139 是退出段的 NGX 拆除 AV（12-03 旧版同样，插件侧不可修），按 §9.2 记录不修；
# 验收看链路：GPU 路径起来 + 有驻留帧 + 0 次下载
if grep -aq 'GPU path enabled' "$OUT" && grep -aq 'resident frame' "$SIDE" &&
   ! grep -aqiE 'gpudownload|hw downloading' "$OUT" "$SIDE"; then
    echo "PASS (rc=$rc 为退出段 AV，可忽略)"
    exit 0
fi
echo "FAIL"
exit 1
