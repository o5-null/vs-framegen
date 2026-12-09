#!/usr/bin/env bash
# 97-codec-play.sh — 逐个编码实测播放（mpv 快照，gpu-next/Vulkan）
#   media/ 下自产样本 + matrix/ 下无法自产的 AV1/VP9 样本（只读引用）
#   每个文件 × hwdec(no/nvdec/vulkan)，48 帧，抓 decoder/rc/实际帧数/错误串
#
# 窗口策略（硬性要求：不弹窗、不抢焦点）：
#   一律 --focus-on=never --geometry=4000:3000 --no-border
#   （--window-minimized=yes 会让 gpu-next/Vulkan 报 "Could not initialize video chain"，已实测弃用）
#   另：nvdec 只支持 OpenGL/Vulkan 后端，d3d11 下会退回软件，故不再做 d3d11 对照。
set -u
ROOT=/e/code/dlssg-vfi/vk-interop
export PATH="/clang64/bin:/usr/bin:/bin:$PATH"
MPV="$ROOT/results/codecs/mpv-snap/mpv.exe"
FC="$ROOT/results/codecs/97-framecount.lua"
OUT="$ROOT/results/codecs/play"
mkdir -p "$OUT"
TAB="$ROOT/results/codecs/play.tsv"
printf 'file\tcontainer\tcodec\tpix_fmt\thwdec\tapi\tdecoder\trc\tframes\tnote\n' > "$TAB"

WIN=(--focus-on=never --geometry=4000:3000 --no-border)

FILES=()
for f in "$ROOT"/results/codecs/media/*.mp4 "$ROOT"/results/codecs/media/*.mkv \
         "$ROOT"/results/codecs/media/*.mov "$ROOT"/results/codecs/media/*.mpg; do
    [ -s "$f" ] && FILES+=("$f")
done
# 无法自产的编码：直接引用既有矩阵样本（只读，不修改）
for f in av1_1080p.webm vp9_2160p.mkv vp9_2160p10bit.mkv hevc_1080p10bit.mkv; do
    [ -s "$ROOT/matrix/$f" ] && FILES+=("$ROOT/matrix/$f")
done

for f in "${FILES[@]}"; do
    base=$(basename "$f")
    info=$(ffprobe -v error -select_streams v:0 \
        -show_entries stream=codec_name,pix_fmt -of csv=p=0 "$f" 2>/dev/null | head -1)
    codec="${info%%,*}"; pix="${info##*,}"
    for hw in no nvdec vulkan; do
        tag="$base.$hw"
        log="$OUT/$tag.log"; fc="$OUT/$tag.fc"
        rm -f "$fc"
        # vd=v 才抓得到 "Using software decoding."（info 级以下）
        timeout 110 "$MPV" "$f" --no-config --no-audio --frames=48 \
            --vo=gpu-next --gpu-api=vulkan --hwdec="$hw" "${WIN[@]}" \
            --script="$FC" --script-opts="fc-out=$fc" \
            --msg-level=all=info,vd=v --log-file="$log" > "$OUT/$tag.out" 2>&1
        rc=$?
        dec=$(grep -aoE 'Using (hardware|software) decoding[^)]*\)?' "$log" | tail -1 \
              | sed 's/^Using //; s/\.$//')
        case "$dec" in
            *software*) dec="software" ;;
            *hardware*) dec="hwdec ${dec#hardware decoding }" ;;
        esac
        nf=$(sed -nE 's/^frames=([0-9-]+).*/\1/p' "$fc" 2>/dev/null); [ -z "$nf" ] && nf="?"
        note=""
        ac=$(grep -ac '\[autoconvert\]' "$log"); [ "$ac" -gt 0 ] && note="$note autoconvert=$ac"
        grep -qa 'Filter error' "$log" && note="$note filter-error"
        grep -qa 'Could not import' "$log" && note="$note import-fail"
        grep -qa 'Could not initialize video chain' "$log" && note="$note vo-chain-fail"
        grep -qa 'device lost' "$log" && note="$note device-lost"
        [ "$rc" -ne 0 ] && note="$note stderr=$(head -c 160 "$OUT/$tag.out" | tr '\n' ' ')"
        printf '%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\n' \
            "$base" "${base##*.}" "${codec:-?}" "${pix:-?}" "$hw" "$( [ "$hw" = vulkan ] && echo vulkan || echo vulkan )" \
            "${dec:-?}" "$rc" "$nf" "${note# }" >> "$TAB"
    done
done

column -t -s $'\t' "$TAB" 2>/dev/null || cat "$TAB"
