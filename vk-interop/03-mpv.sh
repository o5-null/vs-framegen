#!/usr/bin/env bash
# 构建带 PR #18300/#18301 的 mpv，链接 02 产出的 FFmpeg。
source "$(dirname "$0")/env.sh"

cd "$ROOT/mpv-src"
git log --oneline -6

log "meson setup"
meson setup build-interop \
  --prefix="$PREFIX" \
  --pkg-config-path="$PREFIX/lib/pkgconfig" \
  -Dlibmpv=true \
  -Dd3d11=enabled -Dvulkan=enabled -Dshaderc=enabled -Dvapoursynth=enabled \
  -Dbuildtype=release \
  > "$ROOT/mpv-setup.log" 2>&1 || { tail -40 "$ROOT/mpv-setup.log"; exit 1; }
grep -E "ffmpeg|vulkan|d3d11|libplacebo" "$ROOT/mpv-setup.log" | tail -15

log "ninja"
ninja -C build-interop > "$ROOT/mpv-build.log" 2>&1 || { tail -60 "$ROOT/mpv-build.log"; exit 1; }
ls -la build-interop/mpv.exe build-interop/mpv.com
