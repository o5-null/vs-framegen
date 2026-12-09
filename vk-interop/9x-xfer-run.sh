#!/usr/bin/env bash
# 9x-xfer-run.sh —— 遍历 results/xfer/media 跑硬件帧传输矩阵
#
# 为什么两轮：
#   上游 PR 有一个 bug —— 从硬件解码帧直接导出到 CUDA 失败时
#   （vulkan_export_to_cuda 出错后 vulkan_free_internal 把 cu_sem 销毁但
#   AVVkFrame.internal 仍留在帧上），同一帧再访问会段错误。
#   所以：
#     第 1 轮（真实路径）：d3d11 往返 + d3dcuda 直传，CUDA 往返放最后跑；
#     第 2 轮（XFER_CUDA_ONLY=1，XFER_NO_D3DCUDA=1）：先 vk->sw->CUDA 再
#       CUDA->vk，验证 disable_multiplane=1 的 Vulkan 帧池与 CUDA 传输本身
#       可用且无损（不经过解码帧，绕开上面那个崩溃）。
#
# 输出：
#   results/xfer/matrix.raw   原始 RESULT/ERR 行
#   results/xfer/matrix.tsv   规整后的表
#   results/xfer/errors.txt   所有失败项的完整错误串
#   results/xfer/run.log      运行日志
set -e

cd "$(dirname "$0")"
source ./env.sh

OUT=results/xfer
MEDIA=$OUT/media
RAW=$OUT/matrix.raw
mkdir -p "$OUT"
: > "$RAW"
: > "$OUT/run.log"

log() { echo "[$(date +%H:%M:%S)] $*" >> "$OUT/run.log"; }

run() {
    local fmt=$1
    shift
    log "### $fmt $*"
    # 每条最多 300s；失败不终止整批
    timeout 300 ./test/xfer_matrix.exe --fmt "$fmt" --idx 5 "$@" \
        >> "$RAW" 2>> "$OUT/run.log" \
        || echo "RUN-FAIL fmt=$fmt $*" >> "$OUT/run.log"
}

run_round2() {
    local fmt=$1
    shift
    log "### (cuda-only) $fmt $*"
    XFER_CUDA_ONLY=1 XFER_NO_D3DCUDA=1 \
    timeout 300 ./test/xfer_matrix.exe --fmt "$fmt" --idx 5 "$@" \
        >> "$RAW" 2>> "$OUT/run.log" \
        || echo "RUN-FAIL(cuda-only) fmt=$fmt $*" >> "$OUT/run.log"
}

run_synth() {
    local fmt=$1
    shift
    log "### (synth) $fmt $*"
    timeout 300 ./test/xfer_matrix.exe --fmt "$fmt" --w 1280 --h 720 "$@" \
        >> "$RAW" 2>> "$OUT/run.log" \
        || echo "RUN-FAIL(synth) fmt=$fmt $*" >> "$OUT/run.log"
}

log "素材：解码（第 1 轮：真实路径）"
run nv12      --file "$MEDIA/nv12_h264_nvenc.mkv"
run nv12      --file "$MEDIA/nv12_hevc_nvenc.mkv"
run p010      --file "$MEDIA/p010_hevc_nvenc.mkv"
run yuv444p   --file "$MEDIA/yuv444p_hevc_nvenc.mkv"
run yuv444p10 --file "$MEDIA/yuv444p10_hevc_nvenc.mkv"
run yuv444p   --file "$MEDIA/yuv444p_ffv1.mkv"
run yuv444p10 --file "$MEDIA/yuv444p10_ffv1.mkv"
run gbrp      --file "$MEDIA/gbrp_h264_nvenc.mkv"
run gbrp      --file "$MEDIA/gbrp_ffvhuff.mkv"
run gbrp10    --file "$MEDIA/gbrp10_ffv1.mkv"
run bgra      --file "$MEDIA/bgra_ffv1.mkv"
run rgba      --file "$MEDIA/rgba_rawvideo.nut"

log "素材：解码（第 2 轮：CUDA 往返，经软件中转）"
run_round2 nv12      --file "$MEDIA/nv12_h264_nvenc.mkv"
run_round2 nv12      --file "$MEDIA/nv12_hevc_nvenc.mkv"
run_round2 p010      --file "$MEDIA/p010_hevc_nvenc.mkv"
run_round2 yuv444p   --file "$MEDIA/yuv444p_hevc_nvenc.mkv"
run_round2 yuv444p10 --file "$MEDIA/yuv444p10_hevc_nvenc.mkv"
run_round2 yuv444p   --file "$MEDIA/yuv444p_ffv1.mkv"
run_round2 yuv444p10 --file "$MEDIA/yuv444p10_ffv1.mkv"
run_round2 gbrp10    --file "$MEDIA/gbrp10_ffv1.mkv"
run_round2 bgra      --file "$MEDIA/bgra_ffv1.mkv"
run_round2 rgba      --file "$MEDIA/rgba_rawvideo.nut"

log "AV1 / VP9 仅解码（本机无对应编码器）"
run nv12 --file matrix/av1_1080p.webm --no-synth
run nv12 --file matrix/vp9_2160p.mkv  --no-synth

log "无保留格式素材的合成测试（自建非 multiplane 帧池）"
for f in nv12 p010 bgra rgba gbrp yuv444p yuv444p10 x2bgr10 nv24 p410; do
    run_synth "$f"
done

log "整理结果"
{
    printf "fmt\tmode\tcodec\tvkdec\tswfmt\td3d11\tcuda\td3dcuda\td3d11_diff\tcuda_diff\td3dcuda_diff\tref_diff\td3d11_ms\tcuda_ms\td3dcuda_ms\tnote\n"
    awk '
        /^RESULT\t/ {
            line = $0
            sub(/^RESULT\t/, "", line)
            n = split(line, a, "\t")
            out = ""
            for (i = 1; i <= n; i++) {
                sub(/^[^=]+=/, "", a[i])
                out = out (i > 1 ? "\t" : "") a[i]
            }
            print out
        }
    ' "$RAW"
} > "$OUT/matrix.tsv"

{
    awk '/^ERR\t|^FATAL\t/' "$RAW"
    grep 'RUN-FAIL' "$OUT/run.log" || true
} > "$OUT/errors.txt"

log "完成：$OUT/matrix.tsv"
column -t -s $'\t' "$OUT/matrix.tsv" 2>/dev/null || cat "$OUT/matrix.tsv"
