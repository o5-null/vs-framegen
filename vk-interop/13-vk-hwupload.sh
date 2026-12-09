#!/bin/bash
# 验证「vf 产出 IMGFMT_VULKAN 帧 → VO 直接采样」是否可行（lavfi hwupload 路径）
set -x
cd /e/code/dlssg-vfi/vk-interop || exit 1
. ./env.sh
set +e
LOG=/e/code/dlssg-vfi/vk-interop/mpv-vk-hwupload.log
which timeout || echo "NO timeout"
./mpv-src/build-interop/mpv.exe "/e/code/dlssg-vfi/测试数据/阿哈角色PV 1080p.mkv" \
  --no-config --focus-on=never --vo=gpu-next --gpu-api=vulkan --hwdec=no --no-audio --frames=60 \
  --vf=lavfi=[hwupload] --gpu-hwdec-interop=all -v > "$LOG" 2>&1
echo "mpv rc=$?"
grep -cE 'HW-downloading|hwdownload' "$LOG"
grep -E '\[lavfi\]|vulkan|Error|error' "$LOG" | head -20
