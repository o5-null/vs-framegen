#!/usr/bin/env bash
# 环境体检 + 下载 VapourSynth R82 源码，供后续构建
set -u
D=/e/code/dlssg-vfi/vk-interop
SRC=$D/vs-src
mkdir -p "$SRC"
if [ ! -f "$SRC/meson.build" ]; then
  curl -sL "https://github.com/vapoursynth/vapoursynth/archive/refs/tags/R82.tar.gz" -o "$SRC/R82.tar.gz"
  tar -xzf "$SRC/R82.tar.gz" -C "$SRC" --strip-components=1
fi
echo "== source head"
ls "$SRC" | head -20
echo "== versions"
meson --version
ninja --version
/clang64/bin/python.exe -V
/clang64/bin/python.exe -c "import Cython, sys; print('cython', Cython.__version__)" 2>&1 | tail -1
echo "== pkg-config deps"
for p in zimg libzimg vulkan glslang libplacebo python3-embed; do
  printf '%-14s ' "$p"; pkg-config --modversion "$p" 2>/dev/null || echo "(missing)"
done
echo "== meson deps declared"
grep -nE "dependency\(" "$SRC/meson.build" | head -20
