#!/usr/bin/env bash
# 计算 vapoursynth pyd 的 DLL 依赖闭包（MSYS2 侧），供复制到 site-packages
set -u
export PATH=/clang64/bin:/usr/bin:$PATH
pyd=/clang64/lib/python3.14/site-packages/vapoursynth.cp314-mingw_x86_64_ucrt_llvm.pyd
zpyd=/clang64/lib/python3.14/lib-dynload/zlib.cp314-mingw_x86_64_ucrt_llvm.pyd
echo "== vapoursynth pyd deps"
ldd "$pyd" | sed 's/^\s*//' | awk '{print $1, $2}' | head -30
echo "== zlib pyd deps"
ldd "$zpyd" | sed 's/^\s*//' | awk '{print $1, $2}' | head -10
