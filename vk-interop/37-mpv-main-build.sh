#!/usr/bin/env bash
# 主代理专用构建目录：build-main，避免与子代理使用的 build-interop/mpv.exe 冲突（Windows 上运行中无法覆盖）
source "$(dirname "$0")/env.sh"
cd "$ROOT/mpv-src"

if [ ! -d build-main ]; then
  log "meson setup build-main"
  meson setup build-main \
    --prefix="$PREFIX" \
    --pkg-config-path="$PREFIX/lib/pkgconfig" \
    -Dlibmpv=true \
    -Dd3d11=enabled -Dvulkan=enabled -Dshaderc=enabled -Dvapoursynth=enabled \
    -Dbuildtype=release \
    > "$ROOT/mpv-setup-main.log" 2>&1 || { tail -40 "$ROOT/mpv-setup-main.log"; exit 1; }
fi

log "ninja build-main"
ninja -C build-main > "$ROOT/mpv-build-main.log" 2>&1 || { tail -60 "$ROOT/mpv-build-main.log"; exit 1; }
ls -la build-main/mpv.exe build-main/mpv.com
