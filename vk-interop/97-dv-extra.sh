#!/usr/bin/env bash
# 97-dv-extra.sh — P7 增强层(enhancement-layer)对比 + DV 元数据相关日志摘录
set -u
ROOT=/e/code/dlssg-vfi/vk-interop
export PATH="/clang64/bin:/usr/bin:/bin:$PATH"
MPV="$ROOT/results/codecs/mpv-snap/mpv.exe"
D="$ROOT/results/codecs/dv"; OUT="$D/out"
WIN=(--focus-on=never --geometry=4000:3000 --no-border)

echo "===== p7-hvce: enhancement-layer=yes vs no"
for el in yes no; do
    png="$OUT/p7hvce.el-$el.png"; rm -f "$png"
    timeout 90 "$MPV" "$D/dovi-p7-hvce.mp4" --no-config --no-audio \
        --vo=gpu-next --gpu-api=vulkan --hwdec=no "${WIN[@]}" \
        --start=0.0 --pause --script="$ROOT/shot_pause.lua" \
        --screenshot-dir="$OUT" --screenshot-format=png --screenshot-template="p7hvce.el-$el" \
        --screenshot-sw=no --vf="format=enhancement-layer=$el" \
        --msg-level=all=warn --log-file="$OUT/p7hvce.el-$el.log" > "$OUT/p7hvce.el-$el.out" 2>&1
    echo "el=$el rc=$? md5=$(md5sum "$png" 2>/dev/null | cut -d' ' -f1)"
done

echo "===== 关键日志：gpu-next 侧 DV 处理"
grep -aiE 'dolby vision|dovi|dv profile|dolbyvision|rpu' "$OUT/dovi-p81.vulkan.log" | sed -E 's/^\[[^]]*\] ?//' | head -8
echo "===== dolbyvision=no 是否留下剥离日志"
grep -aicE 'dolby|dovi' "$OUT/dovi-p81.dv-no.log" | sed 's/^/lines=/'
grep -aiE 'dolby|dovi' "$OUT/dovi-p81.dv-no.log" | sed -E 's/^\[[^]]*\] ?//' | head -6
