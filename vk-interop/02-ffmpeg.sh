#!/usr/bin/env bash
# 构建带 PR #24316 的 FFmpeg（D3D11 <-> Vulkan/CUDA 直传）。
source "$(dirname "$0")/env.sh"

cd "$ROOT/ffmpeg-src"
git checkout -q pr24316
git log --oneline -1

log "configure"
./configure \
  --prefix="$PREFIX" \
  --cc=clang --cxx=clang++ --ld=clang \
  --enable-shared --disable-static \
  --enable-vulkan --enable-ffnvcodec \
  --enable-nvenc --enable-nvdec \
  --enable-d3d11va --enable-dxva2 \
  --disable-doc --disable-debug \
  --extra-cflags="-I$PREFIX/include" \
  --extra-ldflags="-L$PREFIX/lib" \
  "$@" > "$ROOT/ffmpeg-configure.log" 2>&1 || { tail -40 "$ROOT/ffmpeg-configure.log"; exit 1; }
grep -E "vulkan|ffnvcodec|d3d11va|dxva2" "$ROOT/ffmpeg-configure.log" | tail -8

log "make -j$JOBS"
make -j"$JOBS" > "$ROOT/ffmpeg-make.log" 2>&1
make install > "$ROOT/ffmpeg-install.log" 2>&1
ls "$PREFIX/lib/pkgconfig/libavcodec.pc" "$PREFIX/bin/avcodec-63.dll"
