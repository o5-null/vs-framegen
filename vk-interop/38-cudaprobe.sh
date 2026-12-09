#!/usr/bin/env bash
# 探测 nvdec 帧在滤镜里的真实形态（planes/stride/hw_subfmt），只跑 3 秒。
source "$(dirname "$0")/env.sh"
cd "$ROOT"

MPV="$ROOT/mpv-src/build-main/mpv.exe"
IN="$ROOT/matrix/hevc_1080p.mkv"
LOG="$ROOT/results/cudaprobe.log"
mkdir -p "$ROOT/results"

timeout 60 "$MPV" "$IN" --no-config --focus-on=never --really-quiet=no --msg-level=all=v,vsgpu=debug \
  --vo=gpu-next --gpu-api=vulkan --hwdec=nvdec \
  --vf=vsgpu=verbose=2 --frames=3 --length=1 \
  --log-file="$LOG" > /dev/null 2>&1

grep -E "cuda 帧|计时|帧池" "$LOG" | head -10
