#!/usr/bin/env bash
# 97-gen-media.sh — 自产编码样本（720p / 2s / 30fps / 带运动与多色）
# 用法: bash 97-gen-media.sh
# 每条编码命令独立执行，失败只记录错误串并继续；成功则用 ffprobe 记录实际 pix_fmt/codec。
set -u
ROOT=/e/code/dlssg-vfi/vk-interop
export PATH="$ROOT/prefix/bin:/clang64/bin:/usr/bin:/bin"
OUT="$ROOT/results/codecs/media"
GLOG="$ROOT/results/codecs/gen.log"
mkdir -p "$OUT"
: > "$GLOG"

# 两路 lavfi：testsrc2（运动）+ smptebars（纯色块），average 混合后颜色丰富且有位移
SRC=(-f lavfi -i "testsrc2=size=1280x720:rate=30:duration=2"
     -f lavfi -i "smptebars=size=1280x720:rate=30:duration=2")

F_SDR='[0:v][1:v]blend=all_mode=average,format=yuv420p[v]'
F_P010='[0:v][1:v]blend=all_mode=average,format=p010le[v]'
F_GBRP='[0:v][1:v]blend=all_mode=average,format=gbrp[v]'
F_444P10='[0:v][1:v]blend=all_mode=average,format=yuv444p10le[v]'
F_422P10='[0:v][1:v]blend=all_mode=average,format=yuv422p10le[v]'
F_VK_NV12='[0:v][1:v]blend=all_mode=average,format=nv12,hwupload[v]'
F_VK_GBRP='[0:v][1:v]blend=all_mode=average,format=gbrp,hwupload[v]'

ok=0; fail=0
run() { # run <name> <ext> <filter> <ffargs...>
    local name="$1" ext="$2" filt="$3"; shift 3
    local f="$OUT/$name.$ext" l="$OUT/$name.log"
    rm -f "$f"
    local t0=$SECONDS
    ffmpeg -hide_banner -y -nostdin "${SRC[@]}" -filter_complex "$filt" -map '[v]' "$@" "$f" > "$l" 2>&1
    local rc=$? dur=$((SECONDS-t0))
    if [ $rc -eq 0 ] && [ -s "$f" ]; then
        ffprobe -v error -show_entries \
          stream=codec_name,profile,pix_fmt,width,height,r_frame_rate,nb_frames,color_primaries,color_transfer,color_space,color_range \
          -of default=nw=1 "$f" > "$OUT/$name.probe.txt" 2>&1
        ok=$((ok+1))
        printf 'OK   %-24s %8sB %3ss | %s\n' "$name.$ext" "$(stat -c%s "$f")" "$dur" \
          "$(tr '\n' ' ' < "$OUT/$name.probe.txt")"
    else
        fail=$((fail+1))
        printf 'FAIL %-24s rc=%s %3ss | %s\n' "$name.$ext" "$rc" "$dur" \
          "$(grep -aiE 'error|invalid|failed|could not|unsupported|no capable|not supported' "$l" | tail -3 | tr '\n' ' ' | cut -c1-400)"
    fi
    { echo "### $name.$ext rc=$rc ${dur}s"; cat "$l"; } >> "$GLOG"
}

# ---- 软件/NVENC 有损 ----
run h264_nvenc_nv12        mp4 "$F_SDR"    -c:v h264_nvenc -preset p4 -rc vbr -cq 23 -b:v 0
run hevc_nvenc_nv12        mp4 "$F_SDR"    -c:v hevc_nvenc -preset p4 -cq 26 -b:v 0 -tag:v hvc1
run hevc_nvenc_p010        mp4 "$F_P010"   -c:v hevc_nvenc -preset p4 -cq 26 -b:v 0 -profile:v main10 -pix_fmt p010le -tag:v hvc1
run av1_nvenc_nv12         mkv "$F_SDR"    -c:v av1_nvenc -preset p4 -rc vbr -cq 30 -b:v 0
run av1_nvenc_p010         mkv "$F_P010"   -c:v av1_nvenc -preset p4 -rc vbr -cq 32 -b:v 0 -profile:v main10 -pix_fmt p010le

# ---- Vulkan 编码（需要 hwupload 到 vulkan frames）----
run h264_vulkan            mp4 "$F_VK_NV12" -init_hw_device vulkan=vk:0 -filter_hw_device vk -c:v h264_vulkan -qp 20
run hevc_vulkan            mp4 "$F_VK_NV12" -init_hw_device vulkan=vk:0 -filter_hw_device vk -c:v hevc_vulkan -qp 22
run av1_vulkan             mkv "$F_VK_NV12" -init_hw_device vulkan=vk:0 -filter_hw_device vk -c:v av1_vulkan -qp 26

# ---- 无损 / 专业格式 ----
run ffv1_gbrp              mkv "$F_GBRP"    -c:v ffv1 -level 3
run ffv1_yuv444p10         mkv "$F_444P10"  -c:v ffv1 -level 3
run ffv1_vulkan            mkv "$F_VK_GBRP" -init_hw_device vulkan=vk:0 -filter_hw_device vk -c:v ffv1_vulkan -level 3
run prores_ks_yuv422p10    mov "$F_422P10"  -c:v prores_ks -profile:v 3
run mpeg2video_yuv420p     mpg "$F_SDR"     -c:v mpeg2video -q:v 4 -g 15

# ---- 10bit HDR 合成（PQ 基线，仅打标签）----
# NVENC 只写了 matrix，primaries/transfer 在 VUI 里缺失，用 hevc_metadata bsf 强制补齐
run hevc_nvenc_p010_hdr10  mp4 "$F_P010"   -c:v hevc_nvenc -preset p4 -cq 26 -b:v 0 -profile:v main10 -pix_fmt p010le -tag:v hvc1 \
    -color_primaries bt2020 -color_trc smpte2084 -colorspace bt2020nc -color_range tv \
    -bsf:v hevc_metadata=colour_primaries=9:transfer_characteristics=16:matrix_coefficients=9

echo "----"
echo "SUMMARY ok=$ok fail=$fail  media=$OUT"
