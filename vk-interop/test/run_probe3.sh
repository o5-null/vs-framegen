#!/usr/bin/env bash
# 编译并运行裸 D3D11 纹理标志测试
set -u
cd /e/code/dlssg-vfi/work/vk-interop/test
clang -O1 probe3_d3d11_raw.c -o probe3_d3d11_raw -ld3d11 -ldxgi 2>/dev/null || \
  clang -O1 probe3_d3d11_raw.c -o probe3_d3d11_raw -ld3d11 || exit 1
./probe3_d3d11_raw 2>&1
