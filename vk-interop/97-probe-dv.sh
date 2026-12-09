#!/usr/bin/env bash
# 97-probe-dv.sh — 确认 DV 样本的 side_data（DOVI configuration record）
set -u
ROOT=/e/code/dlssg-vfi/vk-interop
export PATH="$ROOT/prefix/bin:/clang64/bin:/usr/bin:/bin"
D="$ROOT/results/codecs/dv"
for f in "$D"/*.mp4; do
    echo "===== $(basename "$f")"
    ffprobe -v error -select_streams v:0 \
        -show_entries stream=codec_name,profile,pix_fmt,width,height,nb_frames,r_frame_rate,color_transfer,color_primaries \
        -of default=nw=1 "$f"
    echo "-- side_data:"
    ffprobe -v error -select_streams v:0 -show_entries stream_side_data -of json "$f" \
        | grep -aiE 'dovi|dv_|profile|level|bl_signal|rpu|el_' | head -20
done
