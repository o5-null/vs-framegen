#!/usr/bin/env bash
# 用 avutil 派生出的 D3D11 设备做裸纹理创建对比
set -u
source /e/code/dlssg-vfi/work/vk-interop/env.sh
cd /e/code/dlssg-vfi/work/vk-interop/test
clang -O1 probe4_d3d11_from_avutil.c -o probe4_d3d11_from_avutil \
  $(pkg-config --cflags --libs libavutil) -ld3d11 || exit 1
./probe4_d3d11_from_avutil 2>&1
