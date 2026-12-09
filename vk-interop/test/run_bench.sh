#!/usr/bin/env bash
# 编译并运行直传耗时基准
set -u
source /e/code/dlssg-vfi/work/vk-interop/env.sh
cd /e/code/dlssg-vfi/work/vk-interop/test
clang -O2 bench_hw_xfer.c -o bench_hw_xfer \
  $(pkg-config --cflags --libs libavutil) -ld3d11 || exit 1
./bench_hw_xfer 2>&1
