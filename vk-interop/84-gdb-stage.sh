#!/usr/bin/env bash
# Run one mpv e2e stage under gdb and dump the backtrace of the crash.
# Usage: 84-gdb-stage.sh <vpy-name> [frames]
set -u
here_dir="${BASH_SOURCE[0]%/*}"
export PATH="/usr/bin:/clang64/bin:/e/code/dlssg-vfi/vk-interop/prefix/bin:$PATH"
cd "$here_dir"
# vdlssg 必须显式 LoadPlugin（autoload 会在 NGX 初始化 AV，见 test/_vfg_load.py）
unset VAPOURSYNTH_EXTRA_PLUGIN_PATH
export VDLSSG_PLUGIN_DIR="${VDLSSG_PLUGIN_DIR:-E:/code/dlssg-vfi/dev/mpv/vs-plugins}"
VPY="${1:-test/vdl_e2e_4.vpy}"
FRAMES="${2:-4}"
CLIP="E:/code/dlssg-vfi/测试数据/media/codec/1080p_h264_yuv420p_8bit_sdr_6s_mtx_h264_1080p.mkv"

gdb --batch -q \
    -ex "set pagination off" \
    -ex "run" \
    -ex "info threads" \
    -ex "bt 25" \
    -ex "thread apply all bt 8" \
    --args ./mpv-src/build-interop/mpv.exe --no-config --focus-on=never --no-audio \
        --frames="$FRAMES" --vo=gpu-next --gpu-api=vulkan --hwdec=auto-safe \
        --vf="vapoursynth=$VPY" "$CLIP" --log-file="results/gdb-stage.log" 2>&1 | tail -60
