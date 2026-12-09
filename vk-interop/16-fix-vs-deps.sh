#!/usr/bin/env bash
# 把 pyd 的一级依赖复制到 site-packages，解决 Windows 扩展模块按 pyd 目录解析依赖的问题
set -e
SP=/clang64/lib/python3.14/site-packages
for d in libvapoursynth.dll libzimg-2.dll libz-1.dll libc++.dll; do
  cp -v "/clang64/bin/$d" "$SP/$d"
done
echo "copied"
