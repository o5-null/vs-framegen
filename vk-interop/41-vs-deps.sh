#!/usr/bin/env bash
set -u
SRC=/e/code/dlssg-vfi/vk-interop/vs-src
echo "== python-requirements.txt"; cat "$SRC/python-requirements.txt"
echo "== meson_options.txt"; cat "$SRC/meson_options.txt"
echo "== glslang refs in meson"; grep -n 'glslang\|shader' "$SRC/meson.build" | head -20
echo "== available cython packages"
pacman -Ss cython 2>/dev/null | head -10
