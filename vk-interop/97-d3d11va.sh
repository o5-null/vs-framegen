#!/usr/bin/env bash
# 97-d3d11va.sh — Windows 下 d3d11va 硬解旁证（最小化窗口对 D3D11 有效）
set -u
ROOT=/e/code/dlssg-vfi/vk-interop
export PATH="/clang64/bin:/usr/bin:/bin:$PATH"
MPV="$ROOT/results/codecs/mpv-snap/mpv.exe"
OUT="$ROOT/results/codecs/play"
for f in media/h264_nvenc_nv12.mp4 media/hevc_nvenc_p010.mp4 media/av1_1080p.webm; do
    case "$f" in *av1*) src="$ROOT/matrix/av1_1080p.webm"; tag=av1_1080p.webm ;;
                 *) src="$ROOT/results/codecs/$f"; tag=$(basename "$f") ;; esac
    log="$OUT/$tag.d3d11va.log"
    timeout 110 "$MPV" "$src" --no-config --no-audio --frames=48 \
        --vo=gpu-next --gpu-api=d3d11 --gpu-context=d3d11 --hwdec=d3d11va \
        --focus-on=never --window-minimized=yes \
        --msg-level=all=info,vd=v --log-file="$log" > "$OUT/$tag.d3d11va.out" 2>&1
    echo "$tag rc=$? $(grep -aoE 'Using (hardware|software) decoding[^)]*\)?' "$log" | tail -1) $(grep -aoE 'VO: \[gpu-next\][^ ]* [0-9]+x[0-9]+ [a-z0-9]+' "$log" | tail -1)"
done
