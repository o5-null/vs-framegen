#!/usr/bin/env bash
# 97-dv-play.sh — Dolby Vision 样本播放矩阵 + 输出对比
#   1) 每个样本 × hwdec(no/nvdec/vulkan) 播 6 帧，记录 rc/decoder/DV 日志
#   2) p5 / p81 / p7-hvce：--vf=format:dolbyvision=yes|no 各截一帧比 md5
#
# 窗口策略：--focus-on=never --geometry=4000:3000 --no-border（离屏，不抢焦点）
#   --window-minimized=yes 会让 Vulkan VO 报 "Could not initialize video chain"，不可用。
set -u
ROOT=/e/code/dlssg-vfi/vk-interop
export PATH="/clang64/bin:/usr/bin:/bin:$PATH"
MPV="$ROOT/results/codecs/mpv-snap/mpv.exe"
D="$ROOT/results/codecs/dv"
OUT="$D/out"
mkdir -p "$OUT"
WIN=(--focus-on=never --geometry=4000:3000 --no-border)
SAMPLES=(dovi-p5 dovi-p7 dovi-p81 dovi-p7-hvce)
TAB="$D/dv-play.tsv"
printf 'sample\thwdec\trc\tdecoder\tdv_lines\tnote\n' > "$TAB"

for s in "${SAMPLES[@]}"; do
    f="$D/$s.mp4"
    for hw in no nvdec vulkan; do
        log="$OUT/$s.$hw.log"
        timeout 90 "$MPV" "$f" --no-config --no-audio --frames=6 \
            --vo=gpu-next --gpu-api=vulkan --hwdec="$hw" "${WIN[@]}" \
            --msg-level=all=v --log-file="$log" > "$OUT/$s.$hw.out" 2>&1
        rc=$?
        dec=$(grep -aoE 'Using (hardware|software) decoding[^)]*\)?' "$log" | tail -1)
        [ -z "$dec" ] && dec=$(grep -aoE 'vd: [^ ]+ [^ ]+' "$log" | tail -1)
        dvl=$(grep -aicE 'dolby|dovi|dv profile|dolbyvision' "$log")
        note=""
        grep -qa 'Could not initialize video chain' "$log" && note="$note vo-chain-fail"
        grep -qa 'Could not open/initialize' "$log" && note="$note init-fail"
        grep -qa 'device lost' "$log" && note="$note device-lost"
        printf '%s\t%s\t%s\t%s\t%s\t%s\n' "$s" "$hw" "$rc" "${dec:-?}" "$dvl" "${note# }" >> "$TAB"
    done
done
column -t -s $'\t' "$TAB" 2>/dev/null || cat "$TAB"

echo "===== screenshot: dolbyvision=yes vs no"
for s in dovi-p5 dovi-p81 dovi-p7-hvce; do
    for dv in yes no; do
        png="$OUT/$s.dv-$dv.png"
        rm -f "$png"
        timeout 90 "$MPV" "$D/$s.mp4" --no-config --no-audio \
            --vo=gpu-next --gpu-api=vulkan --hwdec=no "${WIN[@]}" \
            --start=0.0 --pause --script="$ROOT/shot_pause.lua" \
            --screenshot-dir="$OUT" --screenshot-format=png \
            --screenshot-template="$s.dv-$dv" --screenshot-sw=no \
            --vf="format=dolbyvision=$dv" \
            --msg-level=all=warn --log-file="$OUT/$s.dv-$dv.log" > "$OUT/$s.dv-$dv.out" 2>&1
        echo "$s dv=$dv rc=$? png=$( [ -f "$png" ] && md5sum "$png" | cut -d' ' -f1 || echo MISSING )"
    done
done
