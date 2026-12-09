#!/usr/bin/env bash
# 互操作验证：avutil 直传自检 + mpv 端到端（Vulkan VO + nvdec + d3d11vpp）
source "$(dirname "$0")/env.sh"

VID="E:/code/dlssg-vfi/测试数据/阿哈角色PV 1080p.mkv"
MPV=$ROOT/mpv-src/build-interop/mpv.exe

log "avutil transfer self-check"
cd "$ROOT/test"
cc hw_xfer_check.c -o hw_xfer_check $(pkg-config --cflags --libs libavutil) || exit 1
./hw_xfer_check 2>&1 | tee hw_xfer_check.log
check_rc=${PIPESTATUS[0]}

log "mpv baseline: nvdec -> vulkan VO"
"$MPV" --no-config --focus-on=never --no-audio --frames=90 --vo=gpu-next --gpu-api=vulkan \
  --hwdec=nvdec --msg-level=all=v \
  --log-file="$ROOT/mpv-baseline.log" "$VID" > "$ROOT/mpv-baseline.stdout" 2>&1
echo "baseline rc=$?"

log "mpv interop: nvdec -> d3d11vpp -> vulkan VO"
"$MPV" --no-config --focus-on=never --no-audio --frames=90 --vo=gpu-next --gpu-api=vulkan \
  --hwdec=nvdec --vf=d3d11vpp=format=nv12 --msg-level=all=v \
  --log-file="$ROOT/mpv-d3d11vpp.log" "$VID" > "$ROOT/mpv-d3d11vpp.stdout" 2>&1
echo "d3d11vpp rc=$?"

log "evidence"
grep -E "HW-uploading|Cannot keep|d3d11vpp|vulkan|Deriving|derived|error|Error" \
  "$ROOT/mpv-d3d11vpp.log" | tail -40
echo "--- failures in baseline log ---"
grep -ciE "error|failed" "$ROOT/mpv-baseline.log" || true
exit $check_rc
