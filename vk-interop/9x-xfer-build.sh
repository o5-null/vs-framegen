#!/usr/bin/env bash
# 9x-xfer-build.sh —— 编译 test/xfer_matrix.c（FFmpeg PR #24316 硬件帧传输矩阵）
#
# 链接 vk-interop/prefix 里的 libavformat/libavcodec/libavutil/libswscale。
# 运行环境：MSYS2 CLANG64（/c/msys64/usr/bin/bash -lc 'bash 9x-xfer-build.sh'）。
set -e

cd "$(dirname "$0")"
source ./env.sh

CC=${CC:-clang}
OUT=${OUT:-test/xfer_matrix.exe}

log "编译 $OUT"
$CC -O2 -g -Wall -Wextra -Wno-unused-parameter \
    -o "$OUT" test/xfer_matrix.c \
    $(pkg-config --cflags --libs libavformat libavcodec libavutil libswscale)

log "完成：$OUT"
