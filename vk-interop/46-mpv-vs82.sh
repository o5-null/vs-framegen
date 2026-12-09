#!/usr/bin/env bash
# Phase 2: 让 mpv 用上 R82 的 VSScript，验证 GPU 驻留脚本在 mpv 里被自动 GPUDownload
set -eu
ROOT=/e/code/dlssg-vfi/vk-interop
PREFIX=$ROOT/prefix-vs82
SP=$PREFIX/lib/python3.14/site-packages

export MSYSTEM=CLANG64
# R82 的 VSScript 被 mpv 按名字 VSScript.dll 加载；放在 prefix-vs82/bin 并前置 PATH
cp -f "$PREFIX/bin/libvapoursynth-script-0.dll" "$PREFIX/bin/VSScript.dll"
cp -f "$PREFIX/bin/libvapoursynth.dll" "$SP/" 2>/dev/null || true

export PATH="$PREFIX/bin:/clang64/bin:/usr/bin:$PATH"
export PYTHONPATH="$SP"

cd "$ROOT/test"
"$ROOT/mpv-src/build-interop/mpv.exe" --no-config --focus-on=never --no-audio --frames=24 \
  --vo=gpu-next --gpu-api=vulkan --hwdec=nvdec \
  --vf=vapoursynth=gpu_resident.vpy \
  --msg-level=all=v --log-file="$ROOT/mpv-vs82-gpuresident.log" \
  "/e/code/dlssg-vfi/测试数据/阿哈角色PV 1080p.mkv" > "$ROOT/mpv-vs82-gpuresident.out" 2>&1 || true

grep -nE "GPUDownload|GPU resident|vapoursynth|HW-downloading|VO: \[" "$ROOT/mpv-vs82-gpuresident.log" | head -20
