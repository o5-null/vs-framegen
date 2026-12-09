#!/usr/bin/env bash
# 让 mpv 的 dlopen("VSScript.dll") 拿到 R82 的脚本库（而不是 prefix 里旧 R65 的副本）。
set -eu
SP=/clang64/lib/python3.14/site-packages/vapoursynth
DEST=/e/code/dlssg-vfi/vk-interop/prefix/bin
cp -v "$SP/libvsscript.dll" "$DEST/VSScript.dll"
cp -v "$SP/libvapoursynth.dll" "$DEST/libvapoursynth.dll"
for d in libzimg-2.dll libc++.dll libz-1.dll libssl-3-x64.dll libcrypto-3-x64.dll; do
  [ -f "$SP/$d" ] && cp -v "$SP/$d" "$DEST/$d" || true
done
ls -l "$DEST/VSScript.dll"
