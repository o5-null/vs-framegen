#!/usr/bin/env bash
# 编译并运行 avutil 直传自检（双后端、双向、逐字节比对）
set -u
source /e/code/dlssg-vfi/work/vk-interop/env.sh
cd /e/code/dlssg-vfi/work/vk-interop/test
clang -O1 hw_xfer_check.c -o hw_xfer_check \
  $(pkg-config --cflags --libs libavutil) -ld3d11 || exit 1
./hw_xfer_check 2>&1
