#!/usr/bin/env bash
# 97-dv-prop.sh — 读 mpv 的 dolby-vision-profile / level 属性（用快照 mpv）
#   --vo=null 纯解码，无窗口；按硬性要求仍加 --focus-on=never
set -u
ROOT=/e/code/dlssg-vfi/vk-interop
export PATH="/clang64/bin:/usr/bin:/bin:$PATH"
MPV="$ROOT/results/codecs/mpv-snap/mpv.exe"
D="$ROOT/results/codecs/dv"
MSG='DVPROP profile=${track-list/0/dolby-vision-profile} level=${track-list/0/dolby-vision-level}'
for f in "$D"/dovi-p5.mp4 "$D"/dovi-p7.mp4 "$D"/dovi-p81.mp4 "$D"/dovi-p7-hvce.mp4; do
    echo "===== $(basename "$f")"
    "$MPV" "$f" --no-config --no-audio --vo=null --frames=1 --focus-on=never \
        --term-playing-msg="$MSG" --msg-level=all=info 2>&1 | grep -a 'DVPROP'
done
