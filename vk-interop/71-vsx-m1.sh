#!/usr/bin/env bash
# 构建并运行 M1 验证：VS 插件导出 GPU 帧 -> 宿主 CUDA 读回校验
source "$(dirname "$0")/env.sh"
cd "$ROOT"

# 让 VapourSynth 的 python 模块、libvsscript 与本 exe 用同一套 DLL（site-packages 里的 R82）
export PATH="C:/msys64/clang64/lib/python3.14/site-packages:/clang64/bin:/usr/bin:$PATH"

PKG="C:/msys64/clang64/lib/python3.14/site-packages/vapoursynth/include"
CUDA_INC="C:/Program Files/NVIDIA GPU Computing Toolkit/CUDA/v13.2/include"

bash "$ROOT/70-build-vsxexport.sh" > /dev/null || { echo "plugin build failed"; exit 1; }

clang -O2 -std=c11 -D_WIN32_WINNT=0x0A00 -DUNICODE -D_UNICODE \
    -I"$PKG" -I"$CUDA_INC" -I"$ROOT/vs-plugin" \
    -o "$ROOT/test/vsx_consumer.exe" \
    "$ROOT/test/vsx_consumer.c" \
    -luser32 \
    || { echo "consumer build failed"; exit 1; }

cd "$ROOT"
./test/vsx_consumer.exe
