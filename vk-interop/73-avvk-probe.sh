#!/usr/bin/env bash
# 探针：VS GPU 平面 -> ffmpeg AVVkFrame（VO 用的那套结构）-> CPU 读回校验
source "$(dirname "$0")/env.sh"
cd "$ROOT"

export PATH="$PREFIX/bin:/clang64/bin:/usr/bin:$PATH"

PKG="C:/msys64/clang64/lib/python3.14/site-packages/vapoursynth/include"
FF="$ROOT/prefix"
VK="C:/msys64/clang64/include"

bash "$ROOT/70-build-vsxexport.sh" > /dev/null || { echo "plugin build failed"; exit 1; }

clang -O2 -std=c11 -D_WIN32_WINNT=0x0A00 -DVS_USE_LATEST_API \
    -I"$PKG" -I"$FF/include" -I"$VK" -I"$ROOT/vs-plugin" \
    -o "$ROOT/test/avvk_from_vs.exe" \
    "$ROOT/test/avvk_from_vs.c" \
    -L"$FF/lib" -lavutil -lvulkan-1 -luser32 \
    || { echo "build failed"; exit 1; }

cd "$ROOT"
timeout 90 ./test/avvk_from_vs.exe
