#!/usr/bin/env bash
# Bisect the mpv e2e crash: stage 1 = video_in passthrough, stage 2 = +GPU upload,
# stage 3 = +vdlssg resident=2. One mpv run per stage, 8 frames each.
set -u
here_dir="${BASH_SOURCE[0]%/*}"
[ -d "$here_dir" ] || here_dir="."
export PATH="/usr/bin:/clang64/bin:/e/code/dlssg-vfi/vk-interop/prefix/bin:$PATH"
cd "$here_dir"
# vdlssg 必须显式 LoadPlugin（autoload 会在 NGX 初始化 AV，见 test/_vfg_load.py）
unset VAPOURSYNTH_EXTRA_PLUGIN_PATH
export VDLSSG_PLUGIN_DIR="${VDLSSG_PLUGIN_DIR:-E:/code/dlssg-vfi/dev/mpv/vs-plugins}"
CLIP="E:/code/dlssg-vfi/测试数据/media/codec/1080p_h264_yuv420p_8bit_sdr_6s_mtx_h264_1080p.mkv"
for s in 1 2 3; do
  ./mpv-src/build-interop/mpv.exe --no-config --focus-on=never --no-audio --frames=8 \
      --vo=gpu-next --gpu-api=vulkan --hwdec=auto-safe \
      --vf="vapoursynth=test/vdl_e2e_$s.vpy" "$CLIP" \
      --log-file="results/vdl-stage$s.log" >/dev/null 2>"results/vdl-stage$s.plugin.log"
  rc=$?
  echo "stage$s rc=$rc  e2e=$(grep -ac '\[e2e\]' results/vdl-stage$s.plugin.log)  resident=$(grep -ac 'resident' results/vdl-stage$s.plugin.log)  gpu=$(grep -ac 'GPU path enabled' results/vdl-stage$s.log)  dl=$(grep -aci 'gpudownload' results/vdl-stage$s.log)"
done
