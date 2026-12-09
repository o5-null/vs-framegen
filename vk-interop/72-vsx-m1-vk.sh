#!/usr/bin/env bash
# M1（Vulkan 版）：VS 插件导出 GPU 帧 -> 独立 VkDevice 导入 -> 拷到 staging 校验 -> done 时间线
source "$(dirname "$0")/env.sh"
cd "$ROOT"

export PATH="/clang64/bin:/usr/bin:$PATH"

PKG="C:/msys64/clang64/lib/python3.14/site-packages/vapoursynth/include"
VK="C:/msys64/clang64/include"

bash "$ROOT/70-build-vsxexport.sh" > /dev/null || { echo "plugin build failed"; exit 1; }

clang -O2 -std=c11 -D_WIN32_WINNT=0x0A00 -DVS_USE_LATEST_API \
    -I"$PKG" -I"$VK" -I"$ROOT/vs-plugin" \
    -o "$ROOT/test/vsx_consumer_vk.exe" \
    "$ROOT/test/vsx_consumer_vk.c" \
    -lvulkan-1 -luser32 \
    || { echo "consumer build failed"; exit 1; }

cd "$ROOT"
timeout 60 ./test/vsx_consumer_vk.exe
