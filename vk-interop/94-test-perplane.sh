#!/usr/bin/env bash
# 对比：解码帧在默认 multiplane 与 FF_VK_DECODE_PERPLANE=1 下能否直入 CUDA / D3D11
cd /e/code/dlssg-vfi/vk-interop || exit 1
source ./env.sh >/dev/null 2>&1
X=./test/xfer_matrix.exe
run() {
  local tag="$1"; shift
  echo "===== $tag ====="
  "$@" 2>&1 | grep -E "decode|cuda|d3d11|diff|FAIL|error|Error|OK|ok" | head -12
}
run "nv12 default"            $X --fmt nv12 --file results/xfer/media/nv12_hevc_nvenc.mkv --idx 5 --no-synth
run "nv12 perplane"           env FF_VK_DECODE_PERPLANE=1 $X --fmt nv12 --file results/xfer/media/nv12_hevc_nvenc.mkv --idx 5 --no-synth
run "p010 default"            $X --fmt p010 --file results/xfer/media/p010_hevc_nvenc.mkv --idx 5 --no-synth
run "p010 perplane"           env FF_VK_DECODE_PERPLANE=1 $X --fmt p010 --file results/xfer/media/p010_hevc_nvenc.mkv --idx 5 --no-synth
