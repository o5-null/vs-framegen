#!/usr/bin/env bash
# 编译并运行 D3D11 纹理标志探测（bgra10 变体）
set -u
source /e/code/dlssg-vfi/work/vk-interop/env.sh
cd /e/code/dlssg-vfi/work/vk-interop/test
clang -O1 probe_d3d11_flags2.c -o probe_d3d11_flags2 $(pkg-config --cflags --libs libavutil) || exit 1
./probe_d3d11_flags2 2>&1
