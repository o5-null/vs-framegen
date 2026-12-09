#!/usr/bin/env bash
# 30-minute discriminator: run DLSS-G in the interop mpv *without* the sm_86 pack (no proxy
# version.dll in the process), i.e. on the driver's own _nvngx/dlssg pair. The pack is what lets
# DLSS-G run on pre-Ada GPUs, so a stock run may well refuse feature creation; the point is whether
# it refuses *cleanly* or hits the proxy's .rdata fault.
#
#   plain   : video_in -> out (control: VSScript + VS script eval only)
#   dlssg   : video_in -> vdlssg.FrameGen(resident=2)  (stock engine, no proxy)
#   proxy   : video_in -> vdlssg.FrameGen(resident=2)  (pack present, for the crash signature)
#
# stderr is kept: the plugin's FG_TRACE_CRASH handler and log=1 lines go there.
set -u
script="${BASH_SOURCE[0]}"
case "$script" in */*) here_dir="${script%/*}" ;; *) here_dir="." ;; esac
export PATH="/usr/bin:/clang64/bin:$PATH"
source "$here_dir/env.sh"
cd "$ROOT"

export VAPOURSYNTH_EXTRA_PLUGIN_PATH="E:/code/dlssg-vfi/dev/mpv/vs-plugins"
MPV="$ROOT/mpv-src/build-interop/mpv.exe"
CLIP="${CLIP:-E:/code/dlssg-vfi/测试数据/media/codec/1080p_h264_yuv420p_8bit_sdr_6s_mtx_h264_1080p.mkv}"
FRAMES="${FRAMES:-16}"

run() {
  local tag="$1" vpy="$2" noproxy="$3"
  local err="results/noproxy-$tag.err" mvplog="results/noproxy-$tag.log"
  if [ "$noproxy" = 1 ]; then
    VDLSSG_NO_PROXY=1 FG_TRACE_CRASH=1 "$MPV" --no-config --focus-on=never --no-audio \
      --frames="$FRAMES" --vo=null --gpu-api=vulkan --hwdec=auto-safe \
      --vf=vapoursynth="test/$vpy" "$CLIP" --log-file="$ROOT/$mvplog" 2>"$ROOT/$err"
  else
    FG_TRACE_CRASH=1 "$MPV" --no-config --focus-on=never --no-audio \
      --frames="$FRAMES" --vo=null --gpu-api=vulkan --hwdec=auto-safe \
      --vf=vapoursynth="test/$vpy" "$CLIP" --log-file="$ROOT/$mvplog" 2>"$ROOT/$err"
  fi
  local rc=$?
  echo "== $tag rc=$rc (frames=$FRAMES, noproxy=$noproxy) =="
  grep -aE "NO_PROXY|crash|AV |stack|vdlssg|NGX|Error|Traceback|Traceback|resident frame" "$ROOT/$err" | head -20
  grep -ac "finished playback" "$ROOT/$mvplog" | sed 's/^/   finished playback lines: /'
  echo
}

for variant in ${VARIANTS:-plain dlssg proxy}; do
  case "$variant" in
    plain) run plain vdl_stock_plain.vpy 1 ;;
    dlssg) run dlssg vdlssg_gpu_e2e.vpy 1 ;;
    proxy) run proxy vdlssg_gpu_e2e.vpy 0 ;;
  esac
done
