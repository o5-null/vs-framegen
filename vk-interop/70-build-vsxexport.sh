#!/usr/bin/env bash
# 构建 VS 导出插件 vsxexport.dll（clang64，链接 libvapoursynth.dll.a）
source "$(dirname "$0")/env.sh"
cd "$ROOT"

PKG="C:/msys64/clang64/lib/python3.14/site-packages/vapoursynth/include"
OUT="$ROOT/vs-plugin"
mkdir -p "$OUT"

clang -O2 -shared -std=c11 -DUNICODE -D_UNICODE \
    -I"$PKG" -I"$OUT" \
    -o "$OUT/vsxexport.dll" \
    "$OUT/vsxexport.c" \
    -lvapoursynth -lvulkan-1 \
    -Wl,--out-implib,"$OUT/libvsxexport.dll.a"

echo "built: $OUT/vsxexport.dll"
ls -l "$OUT/vsxexport.dll"
